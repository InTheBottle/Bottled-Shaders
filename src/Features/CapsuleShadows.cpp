// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "CapsuleShadows.h"

#include "Deferred.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/Game.h"
#include "Utils/UI.h"

#include <Render/LatchBlock.h>

#define I18N_KEY_PREFIX "feature.capsule_shadows."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CapsuleShadows::Settings,
	Enabled,
	AmbientStrength,
	ShadowStrength,
	MaxDistance)

namespace
{
	constexpr float kMinDistance = 512.0f;
	constexpr float kMaxDistance = 4096.0f;
	constexpr float kShadowReach = 160.0f;
	constexpr float kReferenceHeight = 128.0f;
	constexpr float kMinBoundRadius = 8.0f;
	constexpr float kMaxBoundRadius = 200.0f;
	constexpr float kMinLightWeight = 0.02f;
	constexpr float kLightSmoothing = 0.25f;
	constexpr uint32_t kForgetFrames = 120;
	constexpr float kLightClearanceStart = 8.0f;
	constexpr float kLightClearanceEnd = 24.0f;

	constexpr const char* kClientId = "cs.capsule-shadows";

	// CAPSULE_SHADOWS_RESOURCES order
	struct PushBlock
	{
		SharedConstants::Handles shared;
		ShaderBindings::Handle depth, normalRoughness, occlusion, frame;
	};

	struct BoneSegment
	{
		const char* start;
		const char* end;
		float radius;
		float extrude;
	};

	constexpr std::array<BoneSegment, 11> kHumanoidSegments{ {
		{ "NPC Pelvis [Pelv]", "NPC Spine2 [Spn2]", 12.0f, 0.0f },
		{ "NPC Spine2 [Spn2]", "NPC Neck [Neck]", 13.0f, 0.0f },
		{ "NPC Head [Head]", "NPC Neck [Neck]", 9.0f, 8.0f },
		{ "NPC L UpperArm [LUar]", "NPC L Forearm [LLar]", 4.5f, 0.0f },
		{ "NPC L Forearm [LLar]", "NPC L Hand [LHnd]", 3.5f, 0.0f },
		{ "NPC R UpperArm [RUar]", "NPC R Forearm [RLar]", 4.5f, 0.0f },
		{ "NPC R Forearm [RLar]", "NPC R Hand [RHnd]", 3.5f, 0.0f },
		{ "NPC L Thigh [LThg]", "NPC L Calf [LClf]", 6.5f, 0.0f },
		{ "NPC L Calf [LClf]", "NPC L Foot [Lft ]", 4.5f, 0.0f },
		{ "NPC R Thigh [RThg]", "NPC R Calf [RClf]", 6.5f, 0.0f },
		{ "NPC R Calf [RClf]", "NPC R Foot [Rft ]", 4.5f, 0.0f },
	} };
	static_assert(kHumanoidSegments.size() * 2 == CapsuleShadows::kSkeletonNodes);

	float3 ToFloat3(const RE::NiPoint3& a_point)
	{
		return { a_point.x, a_point.y, a_point.z };
	}

	RE::NiPoint3 ToNiPoint3(const float3& a_point)
	{
		return { a_point.x, a_point.y, a_point.z };
	}

	float DistanceToBody(const RE::NiPoint3& a_point, std::span<const CapsuleShadows::Capsule> a_body)
	{
		float best = std::numeric_limits<float>::max();
		for (const auto& capsule : a_body) {
			const RE::NiPoint3 start = ToNiPoint3(capsule.A);
			const RE::NiPoint3 axis = ToNiPoint3(capsule.B) - start;
			const float lengthSq = axis.SqrLength();
			const float t = lengthSq > 1e-4f ? std::clamp((a_point - start).Dot(axis) / lengthSq, 0.0f, 1.0f) : 0.0f;
			best = std::min(best, (a_point - (start + axis * t)).Length() - capsule.Radius);
		}
		return best;
	}

	bool IsAttachedTo(const RE::NiAVObject* a_node, const RE::NiAVObject* a_root)
	{
		for (auto* parent = a_node ? a_node->parent : nullptr; parent; parent = parent->parent) {
			if (parent == a_root)
				return true;
		}
		return false;
	}
}

void CapsuleShadows::PostPostLoad()
{
	Snapshot::RegisterCapture(&CapsuleShadows::Capture);
	Snapshot::Holders::Register({ .name = "CapsuleShadows.Bones", .bound = Snapshot::Holders::Bound::World, .side = Snapshot::Holders::Side::Game,
		.count = [] { return Snapshot::Holders::Count{ .items = globals::features::capsuleShadows.actorStates.size() }; },
		.holds = "a nearby character's root and the skeleton nodes its capsules follow",
		.end = [] { globals::features::capsuleShadows.actorStates.clear(); } });
}

void CapsuleShadows::SetupResources()
{
	using namespace RenderGraph::Frame;
	const auto halfSize = [](const Inputs& a_in) {
		const auto render = a_in.Get(Vars::RenderSize());
		return D3D11_TEXTURE2D_DESC{ .Width = std::max((render.width + 1) / 2, 1u), .Height = std::max((render.height + 1) / 2, 1u), .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R8G8_UNORM, .SampleDesc = { .Count = 1 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
	};
	occlusion = DeclareTexture2D(std::string(kOcclusionId), SizedDesc2D{ DependsOn(Vars::RenderSize()), halfSize },
		GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .birth = Birth::Zero() });
	PublishedResources::Publish(*occlusion);

	const auto program = RenderGraph::Programs::Queue("CapsuleShadows",
		ComputeProgram::Desc{ .source = "CapsuleShadows/CapsuleShadowsCS.hlsl", .constantWords = ShaderBindings::Words<PushBlock>() });
	const auto latch = RenderGraph::MakeLatch("cs.capsule-shadows.latch", sizeof(FrameData));
	const auto gate = RenderGraph::RunGate::Create("cs.capsule-shadows.dispatch", 1);
	client = DeclareClient<Vars::Extent2D>(
		kClientId, DependsOn(Vars::RenderSize()),
		[](const Inputs& a_in) -> std::optional<Vars::Extent2D> { return a_in.Get(Vars::RenderSize()); },
		[this, program, latch, gate](const Vars::Extent2D& a_size, FrameAnchors::ClientDesc& a_client) {
			using namespace RenderGraph::AnchorPasses;
			Builder builder(FrameAnchors::Anchor::DeferredPasses, kClientId, 300, latch, gate);
			builder.Add(Dispatch{ .name = "draw",
				.program = program.Get(),
				.bindings = { Bind::Shared(), Bind::Srv(FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY))),
					Bind::Srv(FrameAnchors::EngineTexture(FrameAnchors::Colour(NORMALROUGHNESS))), Bind::Uav(*occlusion), Bind::Constants(0) },
				.gate = 0,
				.mayNotWrite = true });
			a_client.id = kClientId;
			a_client.passes = builder.TakeOrFatal("Capsule Shadows");
			a_client.sharedConstants = true;
			a_client.gates = { gate };
			a_client.registerResources = [occlusion = occlusion](org::RenderGraph& a_graph) { occlusion->Register(a_graph); };
			a_client.commit = [latch, gate, a_size, drawn = std::make_shared<bool>(false)](const FrameAnchors::Point&) {
				const auto* block = globals::features::capsuleShadows.loaded ? Snapshot::CurrentBlock<Block>() : nullptr;
				const bool any = block && block->frame.ActorCount > 0;
				// one more run with no actors clears the last ones
				if (!std::exchange(*drawn, any) && !any) {
					return;
				}
				latch->WriteValue(RenderGraph::RunGate::Current(), 0, any ? block->frame : FrameData{});
				gate->OpenDispatch(0, (a_size.width + 15) / 16, (a_size.height + 15) / 16, 1);
			};
			return true;
		});
}

void CapsuleShadows::CollectLights()
{
	lights.clear();
	sunLuminance = 0.0f;

	auto sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky);
	if (sky && !Util::IsInterior()) {
		const auto& sun = sky->skyColor[RE::TESWeather::ColorTypes::kSunlight];
		sunLuminance = (sun.red + sun.green + sun.blue) / 3.0f;
	}

	auto smState = CS_ENGINE_READ(ShadowLights, CapturePoint, globals::game::smState);
	auto sceneNode = smState ? smState->shadowSceneNode[0] : nullptr;
	if (!sceneNode)
		return;

	for (const auto& entry : sceneNode->GetRuntimeData().activeLights) {
		auto* bsLight = entry.get();
		if (!bsLight || bsLight->IsShadowLight())
			continue;
		auto* niLight = bsLight->light.get();
		if (!niLight || niLight->GetFlags().any(RE::NiAVObject::Flag::kHidden))
			continue;
		const auto& data = niLight->GetLightRuntimeData();
		const float luminance = (data.diffuse.red + data.diffuse.green + data.diffuse.blue) / 3.0f * data.fade * bsLight->lodDimmer;
		if (luminance > 0.0f && data.radius.x > 1.0f)
			lights.push_back({ niLight, niLight->world.translate, data.radius.x, luminance });
	}
}

bool CapsuleShadows::FindDominantLight(const RE::NiPoint3& a_position, const RE::NiAVObject* a_root, std::span<const Capsule> a_body, RE::NiPoint3& a_light, float& a_dominance) const
{
	float best = 0.0f;
	float total = sunLuminance;
	for (const auto& light : lights) {
		const float distanceSq = a_position.GetSquaredDistance(light.position);
		const float radiusSq = light.radius * light.radius;
		if (distanceSq >= radiusSq)
			continue;
		const float falloff = 1.0f - distanceSq / radiusSq;
		const float weight = light.luminance * falloff * falloff;
		total += weight;
		if (weight > best && !IsAttachedTo(light.node, a_root) && DistanceToBody(light.position, a_body) > kLightClearanceStart) {
			best = weight;
			a_light = light.position;
		}
	}
	a_dominance = total > 0.0f ? best / total : 0.0f;
	return best > kMinLightWeight;
}

void CapsuleShadows::RefreshBones(ActorState& a_state, RE::NiAVObject* a_root)
{
	if (a_state.root.get() == a_root)
		return;

	static const auto names = [] {
		std::array<RE::BSFixedString, kSkeletonNodes> result;
		for (size_t i = 0; i < kHumanoidSegments.size(); ++i) {
			result[i * 2] = kHumanoidSegments[i].start;
			result[i * 2 + 1] = kHumanoidSegments[i].end;
		}
		return result;
	}();

	a_state.root = RE::NiPointer<RE::NiAVObject>(a_root);
	for (size_t i = 0; i < kSkeletonNodes; ++i)
		a_state.bones[i] = RE::NiPointer<RE::NiAVObject>(a_root->GetObjectByName(names[i]));
}

uint32_t CapsuleShadows::AddSkeletonCapsules(const ActorState& a_state, float a_scale)
{
	uint32_t added = 0;
	for (size_t i = 0; i < kHumanoidSegments.size() && added < kMaxCapsulesPerActor && capsuleCount < kMaxCapsules; ++i) {
		const auto* start = a_state.bones[i * 2].get();
		const auto* end = a_state.bones[i * 2 + 1].get();
		if (!start || (!end && kHumanoidSegments[i].extrude <= 0.0f))
			continue;

		const RE::NiPoint3 startPoint = start->world.translate;
		RE::NiPoint3 endPoint;
		if (kHumanoidSegments[i].extrude > 0.0f) {
			RE::NiPoint3 direction = end ? startPoint - end->world.translate : RE::NiPoint3{ 0.0f, 0.0f, 1.0f };
			const float length = direction.Length();
			direction = length > 1e-3f ? direction * (1.0f / length) : RE::NiPoint3{ 0.0f, 0.0f, 1.0f };
			endPoint = startPoint + direction * (kHumanoidSegments[i].extrude * a_scale);
		} else {
			endPoint = end->world.translate;
		}

		auto& capsule = frame.Capsules[capsuleCount++];
		capsule.A = ToFloat3(startPoint);
		capsule.B = ToFloat3(endPoint);
		capsule.Radius = kHumanoidSegments[i].radius * a_scale;
		++added;
	}
	return added;
}

void CapsuleShadows::AddBoundCapsule(RE::Actor* a_actor, RE::NiAVObject* a_root)
{
	if (capsuleCount >= kMaxCapsules)
		return;
	const float radius = a_root->worldBound.radius;
	if (radius < kMinBoundRadius)
		return;

	const float clamped = std::min(radius, kMaxBoundRadius);
	const float heading = a_actor->GetAngleZ();
	const RE::NiPoint3 forward{ std::sin(heading), std::cos(heading), 0.0f };
	const RE::NiPoint3& center = a_root->worldBound.center;

	auto& capsule = frame.Capsules[capsuleCount++];
	capsule.A = ToFloat3(center - forward * (clamped * 0.55f));
	capsule.B = ToFloat3(center + forward * (clamped * 0.55f));
	capsule.Radius = clamped * 0.4f;
}

void CapsuleShadows::AddActor(RE::Actor* a_actor, float a_deltaTime)
{
	if (actorCount >= kMaxActors)
		return;
	auto* root = a_actor->Get3D(false);
	if (!root)
		return;

	const float height = a_actor->GetHeight();
	const float scale = std::clamp(std::isfinite(height) && height > 0.0f ? height / kReferenceHeight : 1.0f, 0.35f, 4.0f);

	auto& state = actorStates[a_actor->GetFormID()];
	const bool fresh = state.frame == 0;
	state.frame = captureCount;
	RefreshBones(state, root);

	const uint32_t firstCapsule = capsuleCount;
	if (AddSkeletonCapsules(state, scale) == 0)
		AddBoundCapsule(a_actor, root);
	if (capsuleCount == firstCapsule)
		return;

	const RE::NiPoint3 center = a_actor->GetPosition() + RE::NiPoint3{ 0.0f, 0.0f, kReferenceHeight * 0.5f * scale };

	RE::NiPoint3 lightPosition = center;
	float dominance = 0.0f;
	const std::span<const Capsule> body(frame.Capsules.data() + firstCapsule, capsuleCount - firstCapsule);
	const bool lit = FindDominantLight(center, root, body, lightPosition, dominance);

	const float blend = 1.0f - std::exp(-a_deltaTime / kLightSmoothing);
	if (fresh || state.strength <= 0.0f)
		state.position = lightPosition;
	else if (lit)
		state.position += (lightPosition - state.position) * blend;
	state.strength += ((lit ? dominance : 0.0f) - state.strength) * blend;

	const float shadowLength = kShadowReach * scale;
	float extent = kReferenceHeight * 0.75f * scale;
	for (const auto& capsule : body)
		extent = std::max(extent, std::max(center.GetDistance(ToNiPoint3(capsule.A)), center.GetDistance(ToNiPoint3(capsule.B))) + capsule.Radius);

	auto& actor = frame.Actors[actorCount++];
	actor.Center = ToFloat3(center);
	actor.BoundRadius = shadowLength + extent;
	actor.ShadowLength = shadowLength;
	actor.LightPosition = ToFloat3(state.position);
	const float clearance = std::clamp((DistanceToBody(state.position, body) - kLightClearanceStart) / (kLightClearanceEnd - kLightClearanceStart), 0.0f, 1.0f);
	actor.LightStrength = state.strength * clearance * clearance * (3.0f - 2.0f * clearance);
	actor.FirstCapsule = firstCapsule;
	actor.CapsuleCount = capsuleCount - firstCapsule;
}

void CapsuleShadows::Capture(Snapshot::Builder& a_builder)
{
	auto& self = globals::features::capsuleShadows;
	if (!self.loaded) {
		return;
	}
	const std::scoped_lock lock(self.settingsLock);
	self.frame = {};
	self.actorCount = 0;
	self.capsuleCount = 0;
	const auto& settings = self.settings;
	if (settings.Enabled && (settings.AmbientStrength > 0.0f || settings.ShadowStrength > 0.0f) && !a_builder.Built().menus.loading) {
		self.Collect(a_builder.GameCamera().position);
	} else {
		self.actorStates.clear();
	}
	self.frame.ActorCount = self.actorCount;
	self.frame.AmbientStrength = settings.AmbientStrength;
	self.frame.ShadowStrength = settings.ShadowStrength;
	a_builder.Set(Block{ self.frame });
}

void CapsuleShadows::Collect(const RE::NiPoint3& eye)
{
	const float maxDistanceSq = settings.MaxDistance * settings.MaxDistance;

	++captureCount;
	candidates.clear();
	auto consider = [&](RE::ActorPtr a_actor) {
		if (!a_actor || !a_actor->Is3DLoaded() || a_actor->IsDisabled())
			return;
		const float distanceSq = eye.GetSquaredDistance(a_actor->GetPosition());
		if (distanceSq <= maxDistanceSq)
			candidates.emplace_back(distanceSq, std::move(a_actor));
	};

	auto camera = CS_ENGINE_READ(Camera, CapturePoint, RE::PlayerCamera::GetSingleton());
	if (auto player = CS_ENGINE_READ(Player, CapturePoint, globals::game::player); player && !(camera && camera->IsInFirstPerson()))
		consider(RE::ActorPtr(player));
	if (auto lists = CS_ENGINE_READ(Data, CapturePoint, RE::ProcessLists::GetSingleton())) {
		for (auto& handle : lists->highActorHandles)
			consider(handle.get());
	}

	if (candidates.empty()) {
		actorStates.clear();
		return;
	}

	const size_t count = std::min<size_t>(candidates.size(), kMaxActors);
	std::partial_sort(candidates.begin(), candidates.begin() + count, candidates.end(), [](const auto& a_lhs, const auto& a_rhs) { return a_lhs.first < a_rhs.first; });

	const float deltaTime = std::clamp(CS_ENGINE_READ(Timer, CapturePoint, RE::GetSecondsSinceLastFrame()), 1e-4f, 0.1f);
	CollectLights();
	for (size_t i = 0; i < count; ++i)
		AddActor(candidates[i].second.get(), deltaTime);
	candidates.clear();

	const uint32_t now = captureCount;
	for (auto it = actorStates.begin(); it != actorStates.end();) {
		if (it->second.frame + kForgetFrames < now) {
			it = actorStates.erase(it);
		} else {
			++it;
		}
	}
}

void CapsuleShadows::DrawSettings()
{
	const std::scoped_lock lock(settingsLock);
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);

	ImGui::SliderFloat(T(TKEY("ambient_strength"), "Contact Strength"), &settings.AmbientStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("ambient_strength_tooltip"), "How much characters darken the ambient light around them. This is what grounds them where nothing casts a real shadow."));

	ImGui::SliderFloat(T(TKEY("shadow_strength"), "Shadow Strength"), &settings.ShadowStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("shadow_strength_tooltip"), "Strength of the soft shadow cast away from the strongest nearby light that has no shadows of its own."));

	ImGui::SliderFloat(T(TKEY("max_distance"), "Max Distance"), &settings.MaxDistance, kMinDistance, kMaxDistance, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("max_distance_tooltip"), "Characters further than this from the camera (in game units) get no capsule shadows. Only the nearest eight are ever shadowed."));
}

void CapsuleShadows::LoadSettings(json& o_json)
{
	const std::scoped_lock lock(settingsLock);
	settings = o_json;
	const Settings defaults{};
	auto sanitize = [](float& a_value, float a_default, float a_min, float a_max) {
		a_value = std::clamp(std::isfinite(a_value) ? a_value : a_default, a_min, a_max);
	};
	sanitize(settings.AmbientStrength, defaults.AmbientStrength, 0.0f, 1.0f);
	sanitize(settings.ShadowStrength, defaults.ShadowStrength, 0.0f, 1.0f);
	sanitize(settings.MaxDistance, defaults.MaxDistance, kMinDistance, kMaxDistance);
}

void CapsuleShadows::SaveSettings(json& o_json)
{
	o_json = settings;
}

void CapsuleShadows::RestoreDefaultSettings()
{
	const std::scoped_lock lock(settingsLock);
	settings = {};
}

#undef I18N_KEY_PREFIX
