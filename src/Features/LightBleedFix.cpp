#include "LightBleedFix.h"

#include "Features/LightBleedFix/OccluderCube.h"
#include "Features/RadianceCascades/InteriorScene.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/TextureUploads.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.light_bleed_fix."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	LightBleedFix::Settings,
	Softness)

namespace
{
	using LightFlags = LightLimitFix::LightFlags;

	constexpr const char* kClientId = "cs.light-bleed-fix";
	constexpr std::int32_t kPassOrder = 0;
	constexpr float kDrift = 48.0f;        // a light this far from its cube gets a new one
	constexpr float kShownDrift = 64.0f;   // and past this one does without until it is there
	constexpr float kRadiusRoom = 1.15f;   // for a light that pulses
	constexpr float kKeepBonus = 256.0f;   // how much nearer another light must be to take a cube away
	constexpr float kMinOccluder = 96.0f;  // smaller things are fittings and clutter
	constexpr float kMaxSoftness = 32.0f;
	constexpr std::uint32_t kInteriorScan = 16;  // captures from one look at the references to the next
	constexpr std::uint32_t kExteriorScan = 64;

	bool InReach(const RE::NiBound& a_bound, const RE::NiPoint3& a_position, float a_radius)
	{
		const float reach = a_bound.radius + a_radius;
		return a_bound.center.GetSquaredDistance(a_position) < reach * reach;
	}

	/** @brief The root of a wall, floor or door, null for anything else. */
	RE::NiAVObject* OccluderRoot(RE::TESObjectREFR* a_ref)
	{
		if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted())
			return nullptr;
		const auto* base = a_ref->GetBaseObject();
		if (!base || !(base->Is(RE::FormType::Static) || base->Is(RE::FormType::Door) || base->Is(RE::FormType::Activator)))
			return nullptr;
		auto* root = a_ref->Get3D();
		return root && root->worldBound.radius >= kMinOccluder ? root : nullptr;
	}

	void Mix(std::size_t& a_hash, const void* a_data, std::size_t a_bytes)
	{
		a_hash ^= std::hash<std::string_view>{}({ static_cast<const char*>(a_data), a_bytes }) + 0x9E3779B97F4A7C15ull + (a_hash << 6) + (a_hash >> 2);
	}
}

void LightBleedFix::PostPostLoad()
{
	// Every SKSE plugin has loaded by now and the shader disk cache has not been validated yet.
	if (GetModuleHandleW(L"LightBleedFix.dll") == nullptr) {
		if (loaded) {
			loaded = false;
			failedLoadedMessage = T(TKEY("companion_missing"), "LightBleedFix.dll was not detected. Install and enable the Light Bleed Fix SKSE plugin, then restart the game.");
		}
		logger::info("[Light Bleed Fix] Light Bleed Fix plugin not detected, compatibility disabled");
		return;
	}
	logger::info("[Light Bleed Fix] Light Bleed Fix plugin detected, compatibility enabled");
	if (loaded)
		Snapshot::RegisterCapture([](Snapshot::Builder&) { globals::features::lightBleedFix.Capture(); });
}

void LightBleedFix::SetupResources()
{
	const D3D11_TEXTURE2D_DESC desc{ .Width = OccluderCube::kSize, .Height = OccluderCube::kSize, .MipLevels = 1, .ArraySize = kMaxLights * OccluderCube::kFaces, .Format = DXGI_FORMAT_R16_UNORM, .SampleDesc = { .Count = 1 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE };
	depth = std::make_unique<GraphResources::Texture2D>(desc, std::string(kDepthId), GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .array = true });
	depth->UploadZeros();
	PublishedResources::Publish(*depth);
	uploads = RenderGraph::TextureUploads::Create("Light Bleed Fix", { depth->Graph() });
	client = RenderGraph::Frame::DeclareClient<bool>(
		kClientId, {}, [](const RenderGraph::Frame::Inputs&) -> std::optional<bool> { return true; },
		[this](const bool&, FrameAnchors::ClientDesc& a_client) {
			a_client.id = kClientId;
			a_client.passes.push_back(uploads->Pass("cs.light-bleed-fix.upload", FrameAnchors::Anchor::EarlyPrepass, kPassOrder));
			a_client.registerResources = [this](org::RenderGraph& a_graph) { depth->Register(a_graph); };
			a_client.commit = [held = uploads](const FrameAnchors::Point&) { held->Commit(); };
			a_client.executed = [held = uploads](const FrameAnchors::Point&) { held->Executed(); };
			a_client.active = [held = uploads] { return held->Pending(); };
			return true;
		});
}

void LightBleedFix::TakeLights(const std::vector<LightLimitFix::CapturedLight>& a_lights, const RE::NiPoint3& a_eye)
{
	if (!uploads)
		return;
	{
		const std::scoped_lock guard(lock);
		std::erase_if(made, [this](const Made& a_made) {
			if (!uploads->Done(a_made.write))
				return false;
			const auto& request = a_made.request;
			if (auto& slot = slots[request.slot]; slot.light && request.stamp >= slot.first) {
				slot.shownPosition = request.position;
				slot.shownRadius = request.radius;
			}
			return true;
		});
	}

	static std::vector<std::pair<float, const LightLimitFix::CapturedLight*>> marked;
	marked.clear();
	for (const auto& light : a_lights) {
		const auto& flags = light.data.lightFlags;
		if (flags.none(LightFlags::LightBleed) || flags.any(LightFlags::Disabled) || !(light.data.radius > 0.0f))
			continue;
		const bool kept = std::ranges::contains(slots, light.light, &Slot::light);
		marked.emplace_back(light.position.GetDistance(a_eye) - light.data.radius - (kept ? kKeepBonus : 0.0f), &light);
	}
	std::ranges::sort(marked);
	marked.resize(std::min<std::size_t>(marked.size(), kMaxLights));

	for (auto& slot : slots) {
		if (slot.light && !std::ranges::contains(marked, slot.light, [](const auto& a_entry) { return a_entry.second->light; }))
			slot = {};
	}
	std::vector<Request> wanted;
	for (const auto& [order, light] : marked) {
		auto slot = std::ranges::find(slots, light->light, &Slot::light);
		const bool fresh = slot == slots.end();
		if (fresh)
			slot = std::ranges::find(slots, nullptr, &Slot::light);
		if (fresh || slot->position.GetSquaredDistance(light->position) > kDrift * kDrift || light->data.radius > slot->radius) {
			slot->light = light->light;
			slot->position = light->position;
			slot->radius = light->data.radius * kRadiusRoom;
			slot->stamp = ++stamps;
			if (fresh)
				slot->first = slot->stamp;
		}
		wanted.push_back({ static_cast<std::uint32_t>(slot - slots.begin()), slot->stamp, slot->position, slot->radius });
	}
	for (std::size_t i = 0; i < slots.size(); ++i) {
		const auto& at = slots[i].shownPosition;
		table[i] = { { at.x, at.y, at.z }, slots[i].shownRadius, settings.Softness, {} };
	}
	const std::scoped_lock guard(lock);
	requests = std::move(wanted);
}

std::uint32_t LightBleedFix::CubeBits(const RE::BSLight* a_light, const RE::NiPoint3& a_position) const
{
	const auto slot = std::ranges::find(slots, a_light, &Slot::light);
	if (slot == slots.end() || !(slot->shownRadius > 0.0f) || slot->shownPosition.GetSquaredDistance(a_position) > kShownDrift * kShownDrift)
		return 0;
	return static_cast<std::uint32_t>(slot - slots.begin() + 1) << LightLimitFix::kLightBleedShift;
}

void LightBleedFix::Capture()
{
	std::vector<Request> now;
	{
		const std::scoped_lock guard(lock);
		now = requests;
	}
	if (now.empty()) {
		drawn = {};
		return;
	}
	auto* tes = CS_ENGINE_READ(TES, CapturePoint, globals::game::tes);
	if (!tes)
		return;
	const bool asked = std::ranges::any_of(now, [this](const Request& a_request) { return drawn[a_request.slot].stamp != a_request.stamp; });
	if (++captures >= (tes->interiorCell ? kInteriorScan : kExteriorScan) || asked) {
		captures = 0;
		Scan(*tes, now);
	}
	if (busy)
		return;
	if (const auto next = std::ranges::find_if(now, [this](const Request& a_request) { return drawn[a_request.slot].due; }); next != now.end()) {
		drawn[next->slot].due = false;
		Start(*tes, *next);
	}
}

// a cube is drawn again once a reference in its reach came, went, moved or opened
void LightBleedFix::Scan(RE::TES& a_tes, const std::vector<Request>& a_requests)
{
	std::array<std::size_t, kMaxLights> scenes{};
	a_tes.ForEachReference([&](RE::TESObjectREFR* a_ref) {
		if (const auto* root = OccluderRoot(a_ref)) {
			for (const auto& request : a_requests) {
				if (!InReach(root->worldBound, request.position, request.radius))
					continue;
				auto& scene = scenes[request.slot];
				Mix(scene, &root, sizeof(root));
				Mix(scene, &root->world, sizeof(root->world));
				Mix(scene, &root->worldBound, sizeof(root->worldBound));
			}
		}
		return RE::BSContainer::ForEachResult::kContinue;
	});
	for (const auto& request : a_requests) {
		auto& last = drawn[request.slot];
		last.due |= last.stamp != request.stamp || last.scene != scenes[request.slot];
		last.stamp = request.stamp;
		last.scene = scenes[request.slot];
	}
}

void LightBleedFix::Start(RE::TES& a_tes, const Request& a_request)
{
	std::vector<InteriorVoxel::Instance> instances;
	std::unordered_map<const void*, std::shared_ptr<const InteriorVoxel::Mesh>> meshes;
	a_tes.ForEachReference([&](RE::TESObjectREFR* a_ref) {
		auto* root = OccluderRoot(a_ref);
		if (!root || !InReach(root->worldBound, a_request.position, a_request.radius))
			return RE::BSContainer::ForEachResult::kContinue;
		RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* a_geometry) {
			const auto* property = InteriorScene::SolidProperty(a_geometry, root);
			// light passes where a texture is cut away
			const auto* alpha = property ? a_geometry->GetGeometryRuntimeData().alphaProperty.get() : nullptr;
			if (!property || (alpha && alpha->GetAlphaTesting()) || !InReach(a_geometry->worldBound, a_request.position, a_request.radius))
				return RE::BSVisit::BSVisitControl::kContinue;
			const auto [mesh, added] = meshes.try_emplace(a_geometry->GetGeometryRuntimeData().rendererData);
			if (added)
				mesh->second = InteriorScene::ReadMesh(*a_geometry, false);
			if (mesh->second)
				instances.push_back(InteriorScene::Place(*a_geometry, *property, mesh->second));
			return RE::BSVisit::BSVisitControl::kContinue;
		});
		return RE::BSContainer::ForEachResult::kContinue;
	});

	if (worker.joinable())
		worker.join();
	busy = true;
	worker = std::jthread([this, request = a_request, instances = std::move(instances)] {
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
		const auto texels = OccluderCube::Draw(instances, { request.position.x, request.position.y, request.position.z }, request.radius);
		std::uint64_t write = 0;
		for (std::uint32_t face = 0; face < OccluderCube::kFaces; ++face)
			write = uploads->Queue({ .slice = request.slot * OccluderCube::kFaces + face, .width = OccluderCube::kSize, .height = OccluderCube::kSize },
				texels.data() + static_cast<std::size_t>(face) * OccluderCube::kSize * OccluderCube::kSize, OccluderCube::kSize * sizeof(std::uint16_t), sizeof(std::uint16_t));
		{
			const std::scoped_lock guard(lock);
			made.push_back({ request, write });
		}
		busy = false;
	});
}

void LightBleedFix::DrawSettings()
{
	ImGui::SliderFloat(T(TKEY("softness"), "Softness"), &settings.Softness, 0.0f, kMaxSoftness, "%.1f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("softness_tooltip"), "How wide the edge between lit and blocked is, in game units. 0 gives a hard edge."));
}

void LightBleedFix::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.Softness = std::isfinite(settings.Softness) ? std::clamp(settings.Softness, 0.0f, kMaxSoftness) : Settings{}.Softness;
}

void LightBleedFix::SaveSettings(json& o_json) { o_json = settings; }

void LightBleedFix::RestoreDefaultSettings() { settings = {}; }

#undef I18N_KEY_PREFIX
