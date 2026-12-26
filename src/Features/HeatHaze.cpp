// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "HeatHaze.h"

#include "EnginePorts/Targets/EngineTargetSet.h"
#include "Features/WorldOverlays.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "Utils/Game.h"
#include "Utils/UI.h"

#include <Render/LatchBlock.h>

#define I18N_KEY_PREFIX "feature.heat_haze."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	HeatHaze::Settings,
	Enabled,
	Strength,
	MaxDistance)

namespace
{
	constexpr float kScanInterval = 0.5f;
	constexpr uint32_t kMaxClassificationsPerScan = 64;
	constexpr float kMinRadius = 8.0f;
	constexpr float kMaxRadius = 64.0f;
	constexpr float kMaxSampleOffset = 128.0f;
	constexpr float kPlumeHeightScale = 7.0f;
	constexpr float kDistanceFadeShare = 0.35f;
	constexpr float kScreenMargin = 0.3f;
	constexpr float kMinDistance = 512.0f;
	constexpr float kMaxDistance = 6000.0f;
	constexpr float kMaxStrength = 3.0f;

	constexpr const char* kClientId = "cs.heat-haze";

	// HEAT_HAZE_RESOURCES order
	struct PushBlock
	{
		SharedConstants::Handles shared;
		ShaderBindings::Handle sceneColour, sceneDepth, linearSampler, frame;
	};

	enum GateEntry : std::uint32_t
	{
		kCopyEntry,
		kDrawEntry,
		kGateEntries
	};

	bool IsWorldFireSource(RE::TESBoundObject* a_base)
	{
		if (!a_base)
			return false;
		switch (a_base->GetFormType()) {
		case RE::FormType::Static:
		case RE::FormType::MovableStatic:
		case RE::FormType::Light:
		case RE::FormType::Activator:
		case RE::FormType::TalkingActivator:
		case RE::FormType::Furniture:
			return true;
		default:
			return false;
		}
	}

	bool IsFireGeometry(RE::BSGeometry* a_geometry)
	{
		auto& data = a_geometry->GetGeometryRuntimeData();
		auto* property = data.shaderProperty.get();
		auto* alpha = data.alphaProperty.get();
		if (!property || !alpha || property->GetRTTI() != globals::rtti::BSEffectShaderPropertyRTTI.get())
			return false;
		if ((alpha->alphaFlags & 0x1E0) != 0)
			return false;
		auto* material = static_cast<RE::BSEffectShaderMaterial*>(property->material);
		if (!material)
			return false;

		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (property->flags.any(Flag::kSoftEffect))
			return !material->greyscaleTexturePath.empty() && property->flags.all(Flag::kGrayscaleToPaletteColor, Flag::kGrayscaleToPaletteAlpha);

		static REL::Relocation<const RE::NiRTTI*> stripParticlesRTTI{ RE::NiRTTI_BSStripParticleSystem };
		auto* particles = a_geometry->AsParticlesGeom();
		if (!particles || a_geometry->GetRTTI() == stripParticlesRTTI.get() || material->sourceTexturePath.empty())
			return false;
		auto* particleData = particles->GetParticlesRuntimeData().particleData.get();
		return particleData && particleData->GetParticlesRuntimeData().subTextureOffsetsCount != 0;
	}

	void CollectFireGeometry(RE::NiAVObject* a_object, bool a_hidden, bool& a_hasFire, std::vector<RE::NiBound>& a_samples)
	{
		if (!a_object)
			return;
		const bool hidden = a_hidden || a_object->GetAppCulled();
		if (auto* geometry = a_object->AsGeometry()) {
			if (!IsFireGeometry(geometry))
				return;
			a_hasFire = true;
			if (!hidden && geometry->worldBound.radius > 0.0f)
				a_samples.push_back(geometry->worldBound);
			return;
		}
		if (auto* node = a_object->AsNode()) {
			for (auto& child : node->GetChildren())
				CollectFireGeometry(child.get(), hidden, a_hasFire, a_samples);
		}
	}

	bool IsNearScreen(RE::NiCamera* a_camera, const RE::NiPoint3& a_point)
	{
		float x = 0.0f;
		float y = 0.0f;
		float z = 0.0f;
		return a_camera->WorldPtToScreenPt3(a_point, x, y, z, 1e-5f) && z > 0.0f &&
		       x > -kScreenMargin && x < 1.0f + kScreenMargin && y > -kScreenMargin && y < 1.0f + kScreenMargin;
	}
}

void HeatHaze::PostPostLoad()
{
	Snapshot::RegisterCapture(&HeatHaze::Capture);
}

void HeatHaze::SetupResources()
{
	using namespace RenderGraph::Frame;
	namespace Targets = RenderGraph::Engine::Targets;
	sceneCopy = DeclareTexture2D("HeatHaze::SceneCopy",
		SizedDesc2D{ DependsOn(Vars::RenderSize(), Vars::DisplaySize()),
			[](const Inputs& a_in) {
				const auto size = Vars::WorldSize(a_in);
				return D3D11_TEXTURE2D_DESC{ .Width = size.width, .Height = size.height, .MipLevels = 1, .ArraySize = 1, .Format = Targets::Desc(FrameAnchors::Colour(RE::RENDER_TARGETS::kMAIN)).Format, .SampleDesc = { .Count = 1 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE };
			} },
		GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient });

	program = WorldOverlays::DeclareRaster("HeatHaze", [] {
		return RasterProgram::Desc{ .pixelSource = "HeatHaze/HeatHazePS.hlsl",
			.vertexSource = "HeatHaze/HeatHazeVS.hlsl",
			.constantWords = ShaderBindings::Words<PushBlock>(),
			.targets = { { .format = WorldOverlays::MainFormat(),
				.blend = { .enable = true,
					.srcColor = rhi::BlendFactor::SrcAlpha,
					.dstColor = rhi::BlendFactor::InvSrcAlpha,
					.srcAlpha = rhi::BlendFactor::Zero,
					.dstAlpha = rhi::BlendFactor::One } } } };
	});

	const auto sampler = std::make_shared<org::OwnedDescriptorBinding>(ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp));
	const auto latch = RenderGraph::MakeLatch("cs.heat-haze.latch", sizeof(FrameData));
	const auto gate = RenderGraph::RunGate::Create("cs.heat-haze.gate", kGateEntries);
	client = DeclareClient<std::shared_ptr<const RasterProgram>>(
		kClientId, DependsOn(Vars::RenderSize()),
		[this](const Inputs& a_in) -> std::optional<std::shared_ptr<const RasterProgram>> { return program.For(a_in); },
		[this, sampler, latch, gate](const std::shared_ptr<const RasterProgram>& a_program, FrameAnchors::ClientDesc& a_client) {
			using namespace RenderGraph::AnchorPasses;
			const auto main = WorldOverlays::MainColour();
			Builder builder(FrameAnchors::Anchor::EngineDraws, kClientId, WorldOverlays::kHeatHaze, latch, gate);
			builder.Add(Copy{ .name = "scene-copy", .source = main, .target = TextureOf(*sceneCopy), .gate = kCopyEntry });
			builder.Add(Draw{ .name = "draw",
				.program = a_program,
				.bindings = { Bind::Shared(), Bind::Srv(*sceneCopy), Bind::Srv(WorldOverlays::MainDepth()), Bind::Handle(sampler->Index()), Bind::Constants(0) },
				.target = main,
				.gate = kDrawEntry });
			a_client.id = kClientId;
			a_client.sharedConstants = true;
			a_client.passes = builder.TakeOrFatal("Heat Haze");
			a_client.gates = { gate };
			a_client.registerResources = [copy = sceneCopy](org::RenderGraph& a_graph) { copy->Register(a_graph); };
			a_client.active = [] {
				const auto* block = WorldOverlays::Running() ? Snapshot::CurrentBlock<Block>() : nullptr;
				return block && block->plumeCount > 0;
			};
			a_client.commit = [latch, gate](const FrameAnchors::Point&) {
				const auto* block = Snapshot::CurrentBlock<Block>();
				if (!block)
					return;
				latch->WriteValue(RenderGraph::RunGate::Current(), 0, block->frame);
				gate->OpenDispatch(kCopyEntry, 1);
				gate->OpenDraw(kDrawEntry, 6, block->plumeCount);
			};
			return true;
		});
}

void HeatHaze::ScanFires()
{
	fires.clear();

	auto* tes = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton());
	auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton());
	if (!tes || !player)
		return;

	uint32_t classified = 0;
	tes->ForEachReferenceInRange(player, settings.MaxDistance, [&](RE::TESObjectREFR* a_ref) {
		if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted())
			return RE::BSContainer::ForEachResult::kContinue;
		auto* base = a_ref->GetBaseObject();
		if (!IsWorldFireSource(base))
			return RE::BSContainer::ForEachResult::kContinue;
		const auto cached = fireBaseCache.find(base->GetFormID());
		const bool known = cached != fireBaseCache.end();
		if ((known && !cached->second) || (!known && classified >= kMaxClassificationsPerScan))
			return RE::BSContainer::ForEachResult::kContinue;
		auto* root = a_ref->Get3D();
		if (!root)
			return RE::BSContainer::ForEachResult::kContinue;

		bool hasFire = false;
		fireSamples.clear();
		CollectFireGeometry(root, false, hasFire, fireSamples);
		if (!known) {
			fireBaseCache.emplace(base->GetFormID(), hasFire);
			++classified;
		}

		const auto refPosition = a_ref->GetPosition();
		constexpr float kUnbounded = std::numeric_limits<float>::max();
		RE::NiPoint3 boundsMin{ kUnbounded, kUnbounded, kUnbounded };
		RE::NiPoint3 boundsMax{ -kUnbounded, -kUnbounded, -kUnbounded };
		for (const auto& sample : fireSamples) {
			if (sample.center.GetSquaredDistance(refPosition) > kMaxSampleOffset * kMaxSampleOffset)
				continue;
			boundsMin.x = std::min(boundsMin.x, sample.center.x - sample.radius);
			boundsMin.y = std::min(boundsMin.y, sample.center.y - sample.radius);
			boundsMin.z = std::min(boundsMin.z, sample.center.z);
			boundsMax.x = std::max(boundsMax.x, sample.center.x + sample.radius);
			boundsMax.y = std::max(boundsMax.y, sample.center.y + sample.radius);
			boundsMax.z = std::max(boundsMax.z, sample.center.z);
		}
		if (boundsMin.x > boundsMax.x)
			return RE::BSContainer::ForEachResult::kContinue;

		Fire fire;
		fire.center = { (boundsMin.x + boundsMax.x) * 0.5f, (boundsMin.y + boundsMax.y) * 0.5f, boundsMax.z };
		fire.radius = std::clamp(0.5f * std::max(boundsMax.x - boundsMin.x, boundsMax.y - boundsMin.y), kMinRadius, kMaxRadius);
		const uint32_t formID = a_ref->GetFormID();
		fire.seed = static_cast<float>((formID * 2654435761u) >> 20) / 4096.0f;
		fires.push_back(fire);
		return RE::BSContainer::ForEachResult::kContinue;
	});
}

void HeatHaze::SelectPlumes(const RE::NiPoint3& eye)
{
	auto* camera = CS_ENGINE_READ(Camera, CapturePoint, RE::Main::WorldRootCamera());
	if (!camera)
		return;

	for (const auto& fire : fires)
		block.nearestFire = std::min(block.nearestFire, std::max(eye.GetDistance(fire.center) - fire.radius, 0.0f));

	const float maxDistance = settings.MaxDistance;

	fireOrder.clear();
	for (uint32_t i = 0; i < fires.size(); ++i) {
		const auto& fire = fires[i];
		const float distance = eye.GetDistance(fire.center);
		if (distance >= maxDistance)
			continue;
		const RE::NiPoint3 top = fire.center + RE::NiPoint3{ 0.0f, 0.0f, fire.radius * kPlumeHeightScale };
		if (distance < fire.radius * 4.0f || IsNearScreen(camera, fire.center) || IsNearScreen(camera, top))
			fireOrder.emplace_back(distance, i);
	}

	const size_t count = std::min<size_t>(fireOrder.size(), kMaxPlumes);
	std::partial_sort(fireOrder.begin(), fireOrder.begin() + count, fireOrder.end());

	for (size_t i = 0; i < count; ++i) {
		const auto [distance, index] = fireOrder[i];
		const auto& fire = fires[index];
		block.frame.Plumes[i] = float4{ fire.center.x, fire.center.y, fire.center.z, fire.radius };
		const float fade = std::clamp((maxDistance - distance) / (maxDistance * kDistanceFadeShare), 0.0f, 1.0f);
		block.frame.PlumeParams[i] = float4{ fade, fire.seed, 0.0f, 0.0f };
	}
	block.plumeCount = static_cast<uint32_t>(count);
}

float HeatHaze::GetNearestFireDistance() const
{
	const auto* current = loaded ? Snapshot::CurrentBlock<Block>() : nullptr;
	return current ? current->nearestFire : std::numeric_limits<float>::max();
}

void HeatHaze::Capture(Snapshot::Builder& a_builder)
{
	auto& self = globals::features::heatHaze;
	if (!self.loaded)
		return;
	const std::scoped_lock lock(self.settingsLock);
	self.block = {};
	self.Update(a_builder.GameCamera().position, a_builder.Built().menus);
	a_builder.Set(self.block);
}

void HeatHaze::Update(const RE::NiPoint3& a_eye, const Snapshot::MenuStates& a_menus)
{
	if (!settings.Enabled || settings.Strength <= 0.0f || a_menus.loading) {
		fires.clear();
		scanTimer = kScanInterval;
		return;
	}

	const float frameTime = std::clamp(CS_ENGINE_READ(Timer, CapturePoint, RE::GetSecondsSinceLastFrame()), 0.0f, 0.1f);
	if (!a_menus.paused)
		// The shimmer scrolls at Time * 1.1 (and 2.3x that for the fine octave) through value noise that repeats every
		// 256 cells. Wrap where both octaves have moved a whole number of periods (10 and 23), or every plume's
		// pattern snaps to an unrelated one on the wrap frame.
		time = std::fmod(time + frameTime, 2560.0f / 1.1f);

	scanTimer += frameTime;
	if (scanTimer >= kScanInterval) {
		scanTimer = 0.0f;
		ScanFires();
	}

	block.frame.Time = time;
	block.frame.Strength = settings.Strength;
	if (!fires.empty())
		SelectPlumes(a_eye);
}

void HeatHaze::DrawSettings()
{
	const std::scoped_lock lock(settingsLock);
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);

	ImGui::SliderFloat(T(TKEY("strength"), "Strength"), &settings.Strength, 0.0f, kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("strength_tooltip"), "How far the hot air bends what is behind it."));

	ImGui::SliderFloat(T(TKEY("max_distance"), "Max Distance"), &settings.MaxDistance, kMinDistance, kMaxDistance, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("max_distance_tooltip"), "Fires further than this from the player (in game units) have no haze."));
}

void HeatHaze::LoadSettings(json& o_json)
{
	const std::scoped_lock lock(settingsLock);
	settings = o_json;
	const Settings defaults{};
	auto sanitize = [](float& a_value, float a_default, float a_min, float a_max) {
		a_value = std::clamp(std::isfinite(a_value) ? a_value : a_default, a_min, a_max);
	};
	sanitize(settings.Strength, defaults.Strength, 0.0f, kMaxStrength);
	sanitize(settings.MaxDistance, defaults.MaxDistance, kMinDistance, kMaxDistance);
}

void HeatHaze::SaveSettings(json& o_json)
{
	o_json = settings;
}

void HeatHaze::RestoreDefaultSettings()
{
	const std::scoped_lock lock(settingsLock);
	settings = {};
}

#undef I18N_KEY_PREFIX
