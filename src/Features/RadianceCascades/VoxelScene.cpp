#include "Features/RadianceCascades/VoxelScene.h"

#include "Features/LightLimitFix.h"
#include "Features/PhysicalSky.h"
#include "Globals.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

#include <DirectXPackedVector.h>
#include <numbers>
#include <unordered_set>

namespace
{
	constexpr uint32_t kGatherInterval = 30;
	constexpr size_t kTriangleBudget = 200'000;
	constexpr size_t kEntryBudget = 500'000;
	constexpr float kPersistentRange = 16384.0f;
	constexpr uint kTextureBudget = 64;
	constexpr uint kTextureSlots = 4096;
	constexpr uint kSlotGrey = 0;
	constexpr uint kSlotWhite = 1;
	constexpr uint kThumbSlots = 256;
	constexpr uint kThumbSize = 64;
	constexpr uint kThumbNone = 0xFFFF;
	constexpr uint kMaxItems = 4096;
	constexpr uint kScratchVertexBytes = 16u << 20;
	constexpr uint kScratchIndexBytes = 4u << 20;
	constexpr int kScrollStep = 8;
	constexpr float kMinRadius = 0.25f;
	constexpr float kMinSubVoxelRadius = 0.1f;
	constexpr uint kDebugWidth = 640;
	constexpr uint kDebugHeight = 360;
	constexpr uint8_t kCellAttached = 7;
	constexpr uint kLightPeriod = 12;
	constexpr uint kLightFreshPeriod = 4;  // divides kLightPeriod: VoxelLightCS skips threads off the fresh period before reading the voxel
	static_assert(kLightPeriod % kLightFreshPeriod == 0);
	constexpr uint kLightSun = 1;
	constexpr uint kLightSky = 2;
	constexpr uint kLightSunShadow = 4;
	constexpr float kEmitterMinEmissive = 2.0f;  // brightest channel of a mesh's emissive colour times multiplier at which it lights as an emitter
	constexpr float kEmitterMaxGlowMapRadius = 128.0f;
	constexpr float kEmitterNear = 256.0f;
	constexpr float kEmitterKeep = 1.5f;  // hysteresis for emitters already chosen
	constexpr float kEmitterFadeFrames = 30.0f;
	constexpr float kLightBlend = 0.5f;
	constexpr int kMaxDepth = 48;

	constexpr uint kItemNormals = 1u << 1;
	constexpr uint kItemColors = 1u << 2;
	constexpr uint kItemLandscape = 1u << 3;
	constexpr uint kItemFoliage = 1u << 4;
	constexpr uint kItemGlow = 1u << 5;
	constexpr uint kItemGlowTexture = 1u << 6;
	constexpr uint kItemAtlas = 1u << 7;
	constexpr uint kItemSubVoxel = 1u << 8;
	constexpr uint kItemTwoSided = 1u << 9;
	constexpr uint kItemAlphaCoverage = 1u << 10;
	constexpr uint kAllFaces = 0x3Fu;
	constexpr float kCellUnits = 4096.0f;
	constexpr float kTreeFill = 0.5f;         // share of a billboard tree's quad its leaves cover
	constexpr float kMinTreeShare = 0.0625f;  // forest share below which a cell stays open

	// A terrain node layer is loaded and shown while its state bits read 3 or 4, as SetVisibleRecurse (140511b40) tests.
	bool LayerLive(uint32_t a_flags)
	{
		const uint32_t state = a_flags & 0x70000000u;
		return state == 0x30000000u || state == 0x40000000u;
	}

	uint PackUV(float a_u, float a_v)
	{
		auto quantize = [](float a_value) {
			const float wrapped = std::isfinite(a_value) ? a_value - std::floor(a_value) : 0.0f;
			return std::min(static_cast<uint>(wrapped * 4096.0f), 4095u);
		};
		return quantize(a_u) | (quantize(a_v) << 12);
	}

	using Box = std::array<int, 3>;

	float VoxelSize(uint a_level)
	{
		return VoxelScene::kVoxelSize0 * static_cast<float>(1u << a_level);
	}

	uint Align16(uint a_bytes)
	{
		return (a_bytes + 15u) & ~15u;
	}

	int64_t Volume(const Box& a_lo, const Box& a_hi)
	{
		int64_t volume = 1;
		for (int k = 0; k < 3; ++k)
			volume *= std::max(0, a_hi[k] - a_lo[k]);
		return volume;
	}

	bool Overlaps(const Box& a_lo, const Box& a_hi, const Box& b_lo, const Box& b_hi)
	{
		for (int k = 0; k < 3; ++k) {
			if (a_hi[k] <= b_lo[k] || b_hi[k] <= a_lo[k])
				return false;
		}
		return true;
	}

	winrt::com_ptr<ID3D11ComputeShader> Compile(const wchar_t* a_path, const std::vector<std::pair<const char*, const char*>>& a_defines = {})
	{
		winrt::com_ptr<ID3D11ComputeShader> shader;
		if (auto raw = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(a_path, a_defines, "cs_5_0")))
			shader.attach(raw);
		return shader;
	}

	eastl::unique_ptr<Buffer> MakeBuffer(uint a_bytes, uint a_stride, bool a_dynamic, bool a_uav, const D3D11_SUBRESOURCE_DATA* a_init, const char* a_name)
	{
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = a_bytes;
		desc.Usage = a_dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | (a_uav ? D3D11_BIND_UNORDERED_ACCESS : 0u);
		desc.CPUAccessFlags = a_dynamic ? D3D11_CPU_ACCESS_WRITE : 0u;
		desc.MiscFlags = a_stride ? D3D11_RESOURCE_MISC_BUFFER_STRUCTURED : D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
		desc.StructureByteStride = a_stride;
		auto buffer = eastl::make_unique<Buffer>(desc, const_cast<D3D11_SUBRESOURCE_DATA*>(a_init), a_name);

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
		srvDesc.Format = a_stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
		srvDesc.BufferEx.NumElements = a_bytes / (a_stride ? a_stride : 4u);
		srvDesc.BufferEx.Flags = a_stride ? 0u : D3D11_BUFFEREX_SRV_FLAG_RAW;
		buffer->CreateSRV(srvDesc);
		if (a_uav) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uavDesc.Format = DXGI_FORMAT_UNKNOWN;
			uavDesc.Buffer.NumElements = a_bytes / a_stride;
			buffer->CreateUAV(uavDesc);
		}
		return buffer;
	}
}

void VoxelScene::SetupResources()
{
	cb = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<VoxelCB>(), "RadianceCascades::VoxelCB");
	cbData.AmbientScale = 1.0f;

	D3D11_SAMPLER_DESC samplerDesc{};
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
	linearSampler = nullptr;
	DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&samplerDesc, linearSampler.put()));
	Util::SetResourceName(linearSampler.get(), "RadianceCascades::VoxelLinearSampler");

	D3D11_TEXTURE3D_DESC desc = {
		.Width = kDim,
		.Height = kDim,
		.Depth = kDim * kLevels,
		.MipLevels = 1,
		.Format = DXGI_FORMAT_R32_UINT,
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
	};
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
		.Format = desc.Format,
		.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D,
		.Texture3D = { .MostDetailedMip = 0, .MipLevels = 1 }
	};
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
		.Format = desc.Format,
		.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D,
		.Texture3D = { .MipSlice = 0, .FirstWSlice = 0, .WSize = desc.Depth }
	};
	auto make = [&](const char* a_name) {
		auto texture = eastl::make_unique<Texture3D>(desc, a_name);
		texture->CreateSRV(srvDesc);
		texture->CreateUAV(uavDesc);
		return texture;
	};
	geometry = make("RadianceCascades::VoxelGeometry");
	albedo = make("RadianceCascades::VoxelAlbedo");
	emissive = make("RadianceCascades::VoxelEmissive");

	// Six faces of packed radiance per voxel, stacked along x; mirrors Store in VoxelLightCS.hlsl.
	D3D11_TEXTURE3D_DESC radianceDesc = desc;
	radianceDesc.Width = kDim * 6;
	radianceDesc.Format = DXGI_FORMAT_R32_UINT;
	srvDesc.Format = radianceDesc.Format;
	uavDesc.Format = radianceDesc.Format;
	radiance = eastl::make_unique<Texture3D>(radianceDesc, "RadianceCascades::VoxelRadiance");
	radiance->CreateSRV(srvDesc);
	radiance->CreateUAV(uavDesc);

	std::vector<uint> initial(kTextureSlots, 0xFF808080u);
	initial[kSlotWhite] = 0xFFFFFFFFu;
	const D3D11_SUBRESOURCE_DATA init{ initial.data(), 0, 0 };
	averages = MakeBuffer(kTextureSlots * sizeof(uint), sizeof(uint), false, true, &init, "RadianceCascades::VoxelTextureAverages");
	thumbs = MakeBuffer(kThumbSlots * kThumbSize * kThumbSize * sizeof(uint), sizeof(uint), false, true, nullptr, "RadianceCascades::VoxelTextureThumbs");
	items = MakeBuffer(kMaxItems * sizeof(Item), sizeof(Item), true, false, nullptr, "RadianceCascades::VoxelItems");
	stampItems = MakeBuffer(kMaxItems * sizeof(StampItem), sizeof(StampItem), true, false, nullptr, "RadianceCascades::VoxelStampItems");
	models.SetupResources();
	scratchVertices = MakeBuffer(kScratchVertexBytes, 0, false, false, nullptr, "RadianceCascades::VoxelScratchVertices");
	scratchIndices = MakeBuffer(kScratchIndexBytes, 0, false, false, nullptr, "RadianceCascades::VoxelScratchIndices");

	D3D11_TEXTURE2D_DESC debugDesc = {
		.Width = kDebugWidth,
		.Height = kDebugHeight,
		.MipLevels = 1,
		.ArraySize = 1,
		.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
		.SampleDesc = { 1, 0 },
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
	};
	debugTexture = eastl::make_unique<Texture2D>(debugDesc, "RadianceCascades::VoxelDebug");
	debugTexture->CreateSRV({ .Format = debugDesc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 } });
	debugTexture->CreateUAV({ .Format = debugDesc.Format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D, .Texture2D = { .MipSlice = 0 } });
	Reset();
}

void VoxelScene::CompileShaders()
{
	clearCS = Compile(L"Data\\Shaders\\RadianceCascades\\Voxel\\VoxelClearCS.hlsl");
	averageCS = Compile(L"Data\\Shaders\\RadianceCascades\\Voxel\\VoxelTextureAverageCS.hlsl");
	thumbCS = Compile(L"Data\\Shaders\\RadianceCascades\\Voxel\\VoxelTextureThumbCS.hlsl");
	voxelizeCS = Compile(L"Data\\Shaders\\RadianceCascades\\Voxel\\VoxelizeCS.hlsl");
	stampCS = Compile(L"Data\\Shaders\\RadianceCascades\\Voxel\\VoxelStampCS.hlsl");
	std::vector<std::pair<const char*, const char*>> lightDefines;
	if (globals::features::physicalSky.loaded)
		lightDefines.push_back({ "PHYSICAL_SKY", "" });
	lightCS = Compile(L"Data\\Shaders\\RadianceCascades\\Voxel\\VoxelLightCS.hlsl", lightDefines);
	debugCS = Compile(L"Data\\Shaders\\RadianceCascades\\Voxel\\VoxelDebugCS.hlsl");
	if (!Ready())
		logger::warn("[RadianceCascades] A voxel scene shader failed to compile; the voxel scene stays empty.");
	Reset();
}

bool VoxelScene::Ready() const
{
	return clearCS && averageCS && thumbCS && voxelizeCS && stampCS && lightCS && debugCS && geometry && radiance && averages && thumbs && models.GetSRV();
}

void VoxelScene::Reset()
{
	if (!valid && !owner && meshes.empty() && jobs.empty() && !averageSlots.free.empty() && models.GetModelCount() == 0)
		return;
	meshes.clear();
	treeBlocks.clear();
	models.Reset();
	jobs.clear();
	additions.clear();
	averageSlots = {};
	for (uint slot = kTextureSlots - 1; slot > kSlotWhite; --slot)
		averageSlots.free.push_back(static_cast<uint16_t>(slot));
	thumbSlots = {};
	for (uint slot = kThumbSlots; slot-- > 0;)
		thumbSlots.free.push_back(static_cast<uint16_t>(slot));
	valid = false;
	filled = false;
	emitters.clear();
	wantedEmitters.clear();
	cbData.EmitterCount = 0;
	owner = nullptr;
	lastGather = 0;
	stats = {};
}

void VoxelScene::Update()
{
	stats.items = 0;
	stats.triangles = 0;
	stats.stamps = 0;
	stats.entries = 0;
	auto tes = globals::game::tes;
	if (!Ready() || !tes)
		return;
	const void* current = tes->interiorCell ? static_cast<const void*>(tes->interiorCell) : static_cast<const void*>(tes->GetRuntimeData2().worldSpace);
	if (current != owner) {
		Reset();
		owner = current;
	}
	if (!owner)
		return;

	globals::profiler->BeginPass("RadianceCascades::VoxelScene");
	const uint32_t frame = globals::state->frameCount;
	if (!valid || frame - lastGather >= kGatherInterval) {
		Gather();
		lastGather = frame;
	}
	changedModels.clear();
	models.Integrate(changedModels);
	if (valid && !changedModels.empty()) {
		for (const auto& [shape, mesh] : meshes) {
			if (mesh->model && changedModels.contains(mesh->model))
				additions.push_back({ mesh, 0 });
		}
	}
	const auto& camera = globals::game::frameBufferCached.GetCameraPosAdjust();
	Scroll({ camera.x, camera.y, camera.z });
	Voxelize();
	filled = filled || (valid && jobs.empty() && additions.empty() && models.GetPendingCount() == 0);
	Light();
	Unbind();
	globals::profiler->EndPass();

	stats.meshes = meshes.size();
	stats.jobs = jobs.size();
	stats.textures = averageSlots.slots.size();
	stats.lodMeshes = static_cast<size_t>(std::ranges::count_if(meshes, [](const auto& a_entry) { return a_entry.second->lod; }));
	stats.models = models.GetModelCount();
	stats.emitters = emitters.size();
	stats.treeBlocks = treeBlocks.size();
	stats.lodTrees = 0;
	for (const auto& [block, tree] : treeBlocks)
		stats.lodTrees += tree.trees;
	stats.modelsPending = models.GetPendingCount();
	stats.poolEntries = models.GetUsedEntries();
}

void VoxelScene::Gather()
{
	std::unordered_map<RE::BSTriShape*, std::shared_ptr<const Mesh>> found;
	found.reserve(meshes.size() + 256);
	auto tes = globals::game::tes;
	auto visitCell = [&](RE::TESObjectCELL* a_cell) {
		if (!a_cell || a_cell->cellState.underlying() != kCellAttached)
			return;
		const auto& data = a_cell->GetRuntimeData();
		if (data.loadedData && data.loadedData->cell3D)
			Visit(data.loadedData->cell3D.get(), 0, false, found);
		if (data.cellLand && data.cellLand->loadedData) {
			for (auto* node : data.cellLand->loadedData->mesh)
				Visit(node, 0, false, found);
		}
	};
	if (tes->interiorCell) {
		visitCell(tes->interiorCell);
	} else if (auto grid = tes->gridCells) {
		for (uint32_t x = 0; x < grid->length; ++x) {
			for (uint32_t y = 0; y < grid->length; ++y)
				visitCell(grid->GetCell(x, y));
		}
		// Large references near the player are promoted into the worldspace's persistent cell (14028cde0 -> 14030aca0), outside every grid cell.
		auto* worldSpace = tes->GetRuntimeData2().worldSpace;
		if (auto* persistent = worldSpace ? worldSpace->persistentCell : nullptr) {
			const auto& camera = globals::game::frameBufferCached.GetCameraPosAdjust();
			persistent->ForEachReferenceInRange({ camera.x, camera.y, camera.z }, kPersistentRange, [&](RE::TESObjectREFR* a_ref) {
				if (!a_ref->IsDisabled() && !a_ref->As<RE::Actor>()) {
					if (auto* root = a_ref->Get3D())
						Visit(root, 0, false, found);
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
		}
		// The terrain manager (14050dc50) attaches the terrain LOD node, with children per LOD level, and the object LOD node under this root.
		Visit(tes->lodLandRoot, 0, true, found);
		GatherTreeLOD(found);
	}
	for (const auto& [shape, mesh] : found) {
		if (mesh->model && !mesh->prebuilt)
			models.Request(*mesh->shape, mesh->lod ? kFirstLODLevel : 0, (mesh->flags & kItemAtlas) != 0);
	}
	models.Prune();

	// A scroll after the first gather rebuilds every level, so only later gathers mark what changed.
	if (valid) {
		for (const auto& [shape, mesh] : found) {
			const auto known = meshes.find(shape);
			if (known != meshes.end() && known->second == mesh)
				continue;
			if (known != meshes.end())
				MarkDirty(*known->second);
			MarkDirty(*mesh);
		}
		for (const auto& [shape, mesh] : meshes) {
			if (!found.contains(shape))
				MarkDirty(*mesh);
		}
	}
	meshes = std::move(found);
	SelectEmitters();
	std::erase_if(additions, [&](const Addition& a_addition) {
		const auto current = meshes.find(a_addition.mesh->shape.get());
		return current == meshes.end() || current->second != a_addition.mesh;
	});
	PruneTextures();
}

void VoxelScene::SelectEmitters()
{
	const auto& camera = globals::game::frameBufferCached.GetCameraPosAdjust();
	std::vector<std::pair<float, std::shared_ptr<const Mesh>>> candidates;
	for (const auto& [shape, mesh] : meshes) {
		const float peak = std::max({ mesh->emissive.x, mesh->emissive.y, mesh->emissive.z });
		if (mesh->lod || (mesh->flags & kItemGlow) || peak < kEmitterMinEmissive || ((mesh->flags & kItemGlowTexture) && mesh->radius > kEmitterMaxGlowMapRadius))
			continue;
		const RE::NiPoint3 offset{ mesh->center.x - camera.x, mesh->center.y - camera.y, mesh->center.z - camera.z };
		const float distance = std::max(offset.Length() - mesh->radius, 0.0f);
		if (distance > kPersistentRange)
			continue;
		const float reach = std::max({ distance, 2.0f * mesh->radius, kEmitterNear });
		float score = peak * mesh->radius * mesh->radius / (reach * reach);
		if (std::ranges::any_of(emitters, [&](const Emitter& a_emitter) { return a_emitter.wanted && a_emitter.mesh->shape == mesh->shape; }))
			score *= kEmitterKeep;
		candidates.emplace_back(score, mesh);
	}
	const size_t count = std::min<size_t>(candidates.size(), kMaxEmitters);
	std::partial_sort(candidates.begin(), candidates.begin() + count, candidates.end(), [](const auto& a, const auto& b) {
		return a.first != b.first ? a.first > b.first : a.second->shape.get() < b.second->shape.get();
	});
	wantedEmitters.clear();
	for (size_t i = 0; i < count; ++i)
		wantedEmitters.push_back(std::move(candidates[i].second));
	for (auto& emitter : emitters) {
		const auto current = std::ranges::find_if(wantedEmitters, [&](const auto& a_mesh) { return a_mesh->shape == emitter.mesh->shape; });
		emitter.wanted = current != wantedEmitters.end();
		if (emitter.wanted)
			emitter.mesh = *current;
	}
}

void VoxelScene::WriteEmitters()
{
	// Live emissive over the stamped one: the stamp keeps a snapshot until it changes past 2x, while a controller (the Blackreach sun's pulse) moves it every frame.
	auto emissiveGain = [](const Mesh& a_mesh) {
		const float kept = a_mesh.emissive.x + a_mesh.emissive.y + a_mesh.emissive.z;
		auto* lighting = a_mesh.shape ? netimmerse_cast<RE::BSLightingShaderProperty*>(a_mesh.shape->GetGeometryRuntimeData().shaderProperty.get()) : nullptr;
		if (!lighting || !lighting->emissiveColor || kept <= 1e-4f)
			return 1.0f;
		const auto& colour = *lighting->emissiveColor;
		const float now = (std::max(colour.red, 0.0f) + std::max(colour.green, 0.0f) + std::max(colour.blue, 0.0f)) * std::max(lighting->emissiveMult, 0.0f);
		return std::clamp(now / kept, 0.0f, 4.0f);
	};
	for (auto& emitter : emitters)
		emitter.weight = std::clamp(emitter.weight + (emitter.wanted ? 1.0f : -1.0f) / kEmitterFadeFrames, 0.0f, 1.0f);
	std::erase_if(emitters, [](const Emitter& a_emitter) { return !a_emitter.wanted && a_emitter.weight <= 0.0f; });
	for (const auto& mesh : wantedEmitters) {
		if (emitters.size() >= kMaxEmitters)
			break;
		if (std::ranges::none_of(emitters, [&](const Emitter& a_emitter) { return a_emitter.mesh->shape == mesh->shape; }))
			emitters.push_back({ mesh, 0.0f, true });
	}

	auto slotOf = [&](const RE::NiPointer<RE::NiSourceTexture>& a_texture, uint a_fallback) {
		const auto known = a_texture ? averageSlots.slots.find(a_texture.get()) : averageSlots.slots.end();
		return known != averageSlots.slots.end() ? static_cast<uint>(known->second) : a_fallback;
	};
	cbData.EmitterCount = static_cast<uint>(emitters.size());
	for (size_t i = 0; i < emitters.size(); ++i) {
		const Mesh& mesh = *emitters[i].mesh;
		cbData.EmitterWeight[i] = emitters[i].weight;
		cbData.EmitterGain[i] = emissiveGain(mesh);
		const uint glowSlot = (mesh.flags & kItemGlowTexture) ? slotOf(mesh.textures[1], kSlotGrey) : kSlotWhite;
		cbData.EmitterSphere[i][0] = mesh.center.x;
		cbData.EmitterSphere[i][1] = mesh.center.y;
		cbData.EmitterSphere[i][2] = mesh.center.z;
		cbData.EmitterSphere[i][3] = mesh.radius;
		cbData.EmitterColor[i][0] = mesh.emissive.x;
		cbData.EmitterColor[i][1] = mesh.emissive.y;
		cbData.EmitterColor[i][2] = mesh.emissive.z;
		cbData.EmitterColor[i][3] = std::bit_cast<float>(slotOf(mesh.textures[0], kSlotGrey) | (glowSlot << 16));
	}
}

void VoxelScene::GatherTreeLOD(std::unordered_map<RE::BSTriShape*, std::shared_ptr<const Mesh>>& a_found)
{
	for (auto& [block, tree] : treeBlocks)
		tree.seen = false;
	auto* manager = RE::BGSTerrainManager::GetActiveManager();
	const auto& treeRoot = RE::BGSTerrainManager::GetTreeNode();
	if (manager && manager->rootNode && treeRoot && !treeRoot->GetFlags().any(RE::NiAVObject::Flag::kHidden) && !RE::BGSDistantTreeBlock::GetTreeTypes().empty()) {
		// Children are four contiguous nodes, walked while the node is above the manager's finest level (140511b40).
		auto walk = [&](auto&& a_self, RE::BGSTerrainNode* a_node, int a_depth) -> void {
			if (!a_node || a_depth > 16)
				return;
			if (auto* layer = a_node->trees; layer && layer->block && LayerLive(layer->flags))
				AddTreeBlock(*layer->block, a_found);
			if (a_node->children && manager->minLevel < a_node->GetLODLevel()) {
				auto* children = reinterpret_cast<RE::BGSTerrainNode*>(a_node->children);
				for (int i = 0; i < 4; ++i)
					a_self(a_self, children + i, a_depth + 1);
			}
		};
		walk(walk, manager->rootNode, 0);
	}
	for (auto it = treeBlocks.begin(); it != treeBlocks.end();) {
		if (it->second.seen) {
			++it;
			continue;
		}
		models.Remove(it->second.key.get());
		it = treeBlocks.erase(it);
	}
}

// Instances hold half floats, x and y from the block's base cell (Load 1405039f0); bit 0 of +0x10 hides a tree whose own reference is drawn (140503ff0); each type is two crossed quads width wide from z to z + height (140504780).
void VoxelScene::AddTreeBlock(RE::BGSDistantTreeBlock& a_block, std::unordered_map<RE::BSTriShape*, std::shared_ptr<const Mesh>>& a_found)
{
	using DirectX::PackedVector::XMConvertHalfToFloat;
	if (!a_block.doneLoading || !a_block.attached || !a_block.node)
		return;
	auto hidden = [&](const RE::BGSDistantTreeBlock::InstanceData& a_instance) {
		return !a_block.allVisible && (reinterpret_cast<const uint8_t&>(a_instance.hidden) & 1);
	};
	RE::BSTriShape* anchor = nullptr;
	uint64_t signature = 1469598103934665603ull;
	auto mix = [&](uint64_t a_value) { signature = (signature ^ a_value) * 1099511628211ull; };
	for (auto* group : a_block.treeGroups) {
		if (!group || !group->geometry)
			continue;
		// SetHidden (1405042c0) hides the whole block through its group geometries.
		if (group->geometry->GetFlags().any(RE::NiAVObject::Flag::kHidden))
			return;
		if (!anchor)
			anchor = group->geometry.get();
		mix(reinterpret_cast<uintptr_t>(group->geometry.get()));
		for (const auto& instance : group->instances)
			mix(hidden(instance) ? 1 : 2);
	}
	if (!anchor || a_found.contains(anchor))
		return;
	auto& tree = treeBlocks[&a_block];
	tree.seen = true;
	if (tree.mesh && tree.signature == signature && tree.mesh->shape.get() == anchor) {
		a_found.emplace(anchor, tree.mesh);
		return;
	}
	tree.signature = signature;
	if (!tree.key)
		tree.key = std::make_unique<char>();

	struct Tree
	{
		float x, y, z, width, height;
		uint uv;
	};
	std::vector<Tree> trees;
	const auto& types = RE::BGSDistantTreeBlock::GetTreeTypes();
	float lo[3] = { FLT_MAX, FLT_MAX, FLT_MAX };
	float hi[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
	for (auto* group : a_block.treeGroups) {
		if (!group || !group->geometry || group->treeType >= types.size())
			continue;
		const auto& type = types[group->treeType];
		if (!(type.width > 0.0f) || !(type.height > 0.0f))
			continue;
		const uint uv = PackUV(0.5f * (type.uvMinX + type.uvMaxX), 0.5f * (type.uvMinY + type.uvMaxY));
		for (const auto& instance : group->instances) {
			const float scale = XMConvertHalfToFloat(instance.scale);
			if (hidden(instance) || !(scale > 0.0f))
				continue;
			const Tree item{ XMConvertHalfToFloat(instance.x), XMConvertHalfToFloat(instance.y), XMConvertHalfToFloat(instance.z), type.width * scale, type.height * scale, uv };
			if (!std::isfinite(item.x) || !std::isfinite(item.y) || !std::isfinite(item.z) || !std::isfinite(item.height))
				continue;
			trees.push_back(item);
			const float bottom[3] = { item.x, item.y, item.z };
			const float top[3] = { item.x, item.y, item.z + item.height };
			for (int k = 0; k < 3; ++k) {
				lo[k] = std::min(lo[k], bottom[k]);
				hi[k] = std::max(hi[k], top[k]);
			}
		}
	}
	tree.trees = trees.size();
	if (trees.empty()) {
		models.Remove(tree.key.get());
		tree.mesh.reset();
		return;
	}

	// Cells align with every LOD level's grid: x and y from the base cell, z from a multiple of the coarsest voxel.
	const float coarsest = VoxelSize(kLevels - 1);
	const float zOrigin = std::floor(lo[2] / coarsest) * coarsest;
	struct Cell
	{
		float share = 0.0f;
		float biggest = 0.0f;
		uint uv = 0;
	};
	std::array<std::vector<VoxelModels::Entry>, kLevels> entries;
	std::unordered_map<uint, Cell> cells;
	for (uint level = kFirstLODLevel; level < kLevels; ++level) {
		const float size = VoxelSize(level);
		cells.clear();
		for (const auto& item : trees) {
			const int x = static_cast<int>(std::floor(item.x / size));
			const int y = static_cast<int>(std::floor(item.y / size));
			const int z0 = static_cast<int>(std::floor((item.z - zOrigin) / size));
			const int z1 = static_cast<int>(std::floor((item.z + item.height - zOrigin) / size));
			if (x < 0 || y < 0 || z0 < 0 || x > 1023 || y > 1023 || z1 > 1023)
				continue;
			for (int z = z0; z <= z1; ++z) {
				const float overlap = std::min(item.z + item.height, zOrigin + (z + 1) * size) - std::max(item.z, zOrigin + z * size);
				if (overlap <= 0.0f)
					continue;
				auto& cell = cells[static_cast<uint>(x) | (static_cast<uint>(y) << 10) | (static_cast<uint>(z) << 20)];
				const float area = overlap * item.width;
				cell.share += area * kTreeFill / (size * size);
				if (area > cell.biggest) {
					cell.biggest = area;
					cell.uv = item.uv;
				}
			}
		}
		for (const auto& [key, cell] : cells) {
			if (cell.share >= kMinTreeShare)
				entries[level].push_back({ key, kAllFaces | VoxelModels::OpacityStep(cell.share) | (cell.uv << 8) });
		}
	}

	auto mesh = std::make_shared<Mesh>();
	mesh->shape = RE::NiPointer<RE::BSTriShape>(anchor);
	const float baseX = a_block.node->baseCellX * kCellUnits;
	const float baseY = a_block.node->baseCellY * kCellUnits;
	mesh->world.translate = { baseX, baseY, zOrigin };
	mesh->center = { baseX + 0.5f * (lo[0] + hi[0]), baseY + 0.5f * (lo[1] + hi[1]), 0.5f * (lo[2] + hi[2]) };
	mesh->radius = 0.5f * std::sqrt((hi[0] - lo[0]) * (hi[0] - lo[0]) + (hi[1] - lo[1]) * (hi[1] - lo[1]) + (hi[2] - lo[2]) * (hi[2] - lo[2])) + coarsest;
	mesh->model = tree.key.get();
	mesh->prebuilt = true;
	mesh->lod = true;
	if (auto* atlas = netimmerse_cast<RE::NiSourceTexture*>(RE::BGSDistantTreeBlock::GetAtlasTexture().get())) {
		mesh->textures[0] = RE::NiPointer<RE::NiSourceTexture>(atlas);
		mesh->flags |= kItemAtlas;
	}
	models.Submit(tree.key.get(), entries);
	tree.mesh = mesh;
	a_found.emplace(anchor, std::move(mesh));
}

// Lighting meshes read their emissive colour through a pointer each draw (1414dd040), which external emittance retargets (windows lit at night) and controllers animate; only a change past 2x restamps, so a pulsing glow does not re-voxelize its box every gather.
static bool EmissiveCurrent(const std::array<float, 3>& a_kept, RE::BSTriShape& a_shape)
{
	auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(a_shape.GetGeometryRuntimeData().shaderProperty.get());
	if (!lighting || !lighting->emissiveColor)
		return true;
	const auto& colour = *lighting->emissiveColor;
	const float mult = lighting->emissiveMult;
	const float now[3] = { colour.red * mult, colour.green * mult, colour.blue * mult };
	for (int k = 0; k < 3; ++k) {
		const float lo = std::min(std::max(now[k], 0.0f), std::max(a_kept[k], 0.0f));
		const float hi = std::max(std::max(now[k], 0.0f), std::max(a_kept[k], 0.0f));
		if (hi > 0.05f && hi > 2.0f * lo)
			return false;
	}
	return true;
}

void VoxelScene::Visit(RE::NiAVObject* a_object, int a_depth, bool a_lod, std::unordered_map<RE::BSTriShape*, std::shared_ptr<const Mesh>>& a_found, const RE::NiTransform* a_parentWorld)
{
	if (!a_object || a_depth > kMaxDepth || a_object->GetFlags().any(RE::NiAVObject::Flag::kHidden))
		return;
	if (auto* ref = a_object->GetUserData(); ref && ref->As<RE::Actor>())
		return;
	// Below an undrawn switch child the engine leaves world transforms stale, so they are rebuilt from the switch's own.
	const RE::NiTransform world = a_parentWorld ? *a_parentWorld * a_object->local : a_object->world;
	const RE::NiTransform* placed = a_parentWorld ? &world : nullptr;
	if (auto* node = a_object->AsNode()) {
		auto& children = node->GetChildren();
		// NiSwitchNode::OnVisible (140d29700) culls and draws only children[index], and UpdateDownwardPass (140d29240) may update only that one.
		if (auto* switchNode = netimmerse_cast<RE::NiSwitchNode*>(node)) {
			const int active = switchNode->GetSwitchRuntimeData().index;
			if (active < 0 || static_cast<size_t>(active) >= children.size())
				return;
			const size_t found = a_found.size();
			const uint32_t skinned = skinnedSeen;
			Visit(children[static_cast<uint16_t>(active)].get(), a_depth + 1, a_lod, a_found, placed);
			// A tree draws its skinned copy, which the voxelizer cannot read; its static sibling stands in, placed from the switch.
			if (a_found.size() == found && skinnedSeen != skinned) {
				for (uint16_t i = 0; i < children.size() && a_found.size() == found; ++i) {
					if (i != active)
						Visit(children[i].get(), a_depth + 1, a_lod, a_found, &world);
				}
			}
			return;
		}
		for (auto& child : children)
			Visit(child.get(), a_depth + 1, a_lod, a_found, placed);
		return;
	}
	auto* shape = a_object->AsTriShape();
	if (!shape || a_found.contains(shape))
		return;
	if (shape->GetGeometryRuntimeData().skinInstance)
		++skinnedSeen;
	const auto known = meshes.find(shape);
	if (known != meshes.end() && !known->second->prebuilt && known->second->world == world && known->second->data.get() == shape->GetGeometryRuntimeData().rendererData && EmissiveCurrent({ known->second->emissive.x, known->second->emissive.y, known->second->emissive.z }, *shape)) {
		a_found.emplace(shape, known->second);
		return;
	}
	if (auto mesh = MakeMesh(*shape, a_lod, placed))
		a_found.emplace(shape, std::move(mesh));
}

std::shared_ptr<const VoxelScene::Mesh> VoxelScene::MakeMesh(RE::BSTriShape& a_shape, bool a_lod, const RE::NiTransform* a_world) const
{
	using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
	using Feature = RE::BSShaderMaterial::Feature;
	using RE::BSGraphics::Vertex;

	if (a_shape.AsDynamicTriShape())
		return nullptr;
	const auto& geometryData = a_shape.GetGeometryRuntimeData();
	const auto* data = geometryData.rendererData;
	if (!data || !data->vertexBuffer || !data->indexBuffer || geometryData.skinInstance)
		return nullptr;
	const auto desc = data->vertexDesc;
	if (!desc.HasFlag(Vertex::VF_VERTEX) || desc.HasFlag(Vertex::VF_SKINNED) || desc.HasFlag(Vertex::VF_INSTANCEDATA))
		return nullptr;
	auto* property = geometryData.shaderProperty.get();
	if (!property)
		return nullptr;

	auto mesh = std::make_shared<Mesh>();
	const auto* alpha = geometryData.alphaProperty.get();
	if (auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(property)) {
		if (!a_lod && lighting->flags.any(Flag::kLODLandscape, Flag::kLODObjects, Flag::kHDLODObjects))
			return nullptr;
		if (alpha && alpha->GetAlphaBlending() && !alpha->GetAlphaTesting())
			return nullptr;
		auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(lighting->material);
		if (!material)
			return nullptr;
		// BGSDistantObjectBlock::Prepare (1404fdcf0) alpha-tests every object LOD shape, rock or leaf, so LOD coverage comes from the texture's alpha instead.
		if (alpha && alpha->GetAlphaTesting())
			mesh->flags |= a_lod ? kItemAlphaCoverage : kItemFoliage;
		if (lighting->flags.any(Flag::kTwoSided))
			mesh->flags |= kItemTwoSided;
		const auto feature = material->GetFeature();
		mesh->textures[0] = material->diffuseTexture;
		if ((feature == Feature::kMultiTexLand || feature == Feature::kMultiTexLandLODBlend) && desc.HasFlag(Vertex::VF_LANDDATA)) {
			auto* landscape = static_cast<RE::BSLightingShaderMaterialLandscape*>(material);
			const uint32_t count = std::min<uint32_t>(landscape->numLandscapeTextures, 5);
			for (uint32_t i = 0; i < count; ++i)
				mesh->textures[i + 1] = landscape->landscapeDiffuseTexture[i];
			mesh->flags |= kItemLandscape;
			mesh->landOffset = desc.GetAttributeOffset(Vertex::VA_LANDDATA);
		}
		// LOD meshes share one atlas or block texture across many surfaces, so their colour is read at each surface's UV.
		if (a_lod && !(mesh->flags & kItemLandscape) && desc.HasFlag(Vertex::VF_UV)) {
			mesh->flags |= kItemAtlas;
		} else if (lighting->flags.any(Flag::kVertexColors) && desc.HasFlag(Vertex::VF_COLORS)) {
			mesh->flags |= kItemColors;
			mesh->colorOffset = desc.GetAttributeOffset(Vertex::VA_COLOR);
		}
		// BSLightingShader::SetupGeometry (1414dd040) sets EmitColor to emissiveColor * emissiveMult for every mesh, flag or not, and Lighting.hlsl always adds it.
		if (lighting->emissiveColor) {
			const auto& colour = *lighting->emissiveColor;
			const float mult = lighting->emissiveMult;
			mesh->emissive = { colour.red * mult, colour.green * mult, colour.blue * mult };
			if (feature == Feature::kGlowMap) {
				auto& glow = static_cast<RE::BSLightingShaderMaterialGlowmap*>(material)->glowTexture;
				if (glow && !(mesh->flags & kItemLandscape)) {
					mesh->textures[1] = glow;
					mesh->flags |= kItemGlowTexture;
				}
			}
		}
	} else if (auto* effect = netimmerse_cast<RE::BSEffectShaderProperty*>(property)) {
		auto* material = effect->GetMaterial();
		if (!material || (alpha && alpha->GetAlphaBlending() && alpha->GetDestBlendMode() != RE::NiAlphaProperty::AlphaFunction::kOne) || globals::features::lightLimitFix.IsParticleLightEmitter(&a_shape))
			return nullptr;
		const auto& colour = material->baseColor;
		const float scale = material->baseColorScale * colour.alpha;
		mesh->emissive = { colour.red * scale, colour.green * scale, colour.blue * scale };
		if (std::max({ mesh->emissive.x, mesh->emissive.y, mesh->emissive.z }) <= 0.0f)
			return nullptr;
		mesh->flags |= kItemGlow;
		mesh->textures[0] = material->sourceTexture;
		if (desc.HasFlag(Vertex::VF_COLORS)) {
			mesh->flags |= kItemColors;
			mesh->colorOffset = desc.GetAttributeOffset(Vertex::VA_COLOR);
		}
	} else {
		return nullptr;
	}

	auto* vertexBuffer = reinterpret_cast<ID3D11Buffer*>(data->vertexBuffer);
	auto* indexBuffer = reinterpret_cast<ID3D11Buffer*>(data->indexBuffer);
	D3D11_BUFFER_DESC vertexDesc{};
	vertexBuffer->GetDesc(&vertexDesc);
	D3D11_BUFFER_DESC indexDesc{};
	indexBuffer->GetDesc(&indexDesc);
	const uint64_t rawDesc = std::bit_cast<uint64_t>(desc);
	mesh->stride = static_cast<uint>((4 * rawDesc) & 0x3C);
	mesh->triangleCount = std::min<uint>(a_shape.GetTrishapeRuntimeData().triangleCount, indexDesc.ByteWidth / 6);
	if (mesh->stride == 0 || mesh->triangleCount == 0)
		return nullptr;
	mesh->data = TriShapeRef(geometryData.rendererData);
	mesh->vertexBuffer = vertexBuffer;
	mesh->indexBuffer = indexBuffer;
	mesh->vertexBytes = vertexDesc.ByteWidth;
	mesh->indexBytes = mesh->triangleCount * 6;
	if (desc.HasFlag(Vertex::VF_NORMAL)) {
		mesh->flags |= kItemNormals;
		mesh->normalOffset = desc.GetAttributeOffset(Vertex::VA_NORMAL);
	}
	mesh->uvOffset = desc.GetAttributeOffset(Vertex::VA_TEXCOORD0);
	if (!(mesh->flags & kItemLandscape))
		mesh->model = data;
	mesh->lod = a_lod;
	mesh->shape = RE::NiPointer<RE::BSTriShape>(&a_shape);
	if (a_world) {
		const auto& bound = a_shape.GetModelData().modelBound;
		mesh->world = *a_world;
		mesh->center = *a_world * bound.center;
		mesh->radius = bound.radius * a_world->scale;
	} else {
		mesh->world = a_shape.world;
		mesh->center = a_shape.worldBound.center;
		mesh->radius = a_shape.worldBound.radius;
	}
	return mesh;
}

bool VoxelScene::Qualifies(const Mesh& a_mesh, uint a_level) const
{
	return (a_mesh.radius >= kMinRadius * VoxelSize(a_level) || IsSubVoxel(a_mesh, a_level)) && (!a_mesh.lod || a_level >= kFirstLODLevel);
}

bool VoxelScene::IsSubVoxel(const Mesh& a_mesh, uint a_level) const
{
	const float size = VoxelSize(a_level);
	return !a_mesh.lod && a_mesh.radius < kMinRadius * size && a_mesh.radius >= kMinSubVoxelRadius * size && std::max({ a_mesh.emissive.x, a_mesh.emissive.y, a_mesh.emissive.z }) > 0.0f;
}

bool VoxelScene::JobFits(const Job& a_job, const Batch& a_batch) const
{
	size_t entries = 0;
	size_t triangles = 0;
	for (const auto& mesh : a_job.meshes) {
		if (IsSubVoxel(*mesh, a_job.level)) {
			++entries;
			continue;
		}
		const VoxelModels::Model* model = mesh->model ? models.Find(mesh->model) : nullptr;
		if (model && model->ready)
			entries += model->ranges[a_job.level].count;
		else if (!mesh->model || (model && model->failed))
			triangles += mesh->triangleCount;
	}
	return entries <= a_batch.entryBudget && triangles <= a_batch.triangleBudget && a_job.meshes.size() + std::max(batch.size(), stamps.size()) <= kMaxItems;
}

bool VoxelScene::BoundsBox(const Mesh& a_mesh, uint a_level, Box& o_lo, Box& o_hi) const
{
	const float size = VoxelSize(a_level);
	const float centre[3] = { a_mesh.center.x, a_mesh.center.y, a_mesh.center.z };
	for (int k = 0; k < 3; ++k) {
		o_lo[k] = std::max(static_cast<int>(std::floor((centre[k] - a_mesh.radius) / size)), origin[a_level][k]);
		o_hi[k] = std::min(static_cast<int>(std::floor((centre[k] + a_mesh.radius) / size)) + 1, origin[a_level][k] + kDim);
		if (o_lo[k] >= o_hi[k])
			return false;
	}
	return true;
}

void VoxelScene::MarkDirty(const Mesh& a_mesh)
{
	for (uint level = 0; level < kLevels; ++level) {
		Box lo, hi;
		if (Qualifies(a_mesh, level) && BoundsBox(a_mesh, level, lo, hi))
			AddJob(level, lo, hi, false);
	}
}

void VoxelScene::AddJob(uint a_level, const Box& a_lo, const Box& a_hi, bool a_scroll)
{
	for (auto& job : jobs) {
		if (job.started || job.level != a_level || job.scroll != a_scroll)
			continue;
		Box lo, hi;
		for (int k = 0; k < 3; ++k) {
			lo[k] = std::min(job.lo[k], a_lo[k]);
			hi[k] = std::max(job.hi[k], a_hi[k]);
		}
		if (Volume(lo, hi) <= 2 * (Volume(job.lo, job.hi) + Volume(a_lo, a_hi))) {
			job.lo = lo;
			job.hi = hi;
			return;
		}
	}
	Job job;
	job.level = a_level;
	job.lo = a_lo;
	job.hi = a_hi;
	job.scroll = a_scroll;
	if (a_scroll)
		jobs.push_front(std::move(job));
	else
		jobs.push_back(std::move(job));
}

void VoxelScene::Scroll(const RE::NiPoint3& a_camera)
{
	const float position[3] = { a_camera.x, a_camera.y, a_camera.z };
	for (int k = 0; k < 3; ++k)
		cbData.TraceCamera[k] = position[k];
	if (!valid) {
		const UINT zero[4] = {};
		globals::d3d::context->ClearUnorderedAccessViewUint(radiance->uav.get(), zero);
	}
	for (uint level = 0; level < kLevels; ++level) {
		const float size = VoxelSize(level);
		Box desired;
		for (int k = 0; k < 3; ++k) {
			const float voxel = std::floor(position[k] / size);
			desired[k] = static_cast<int>(std::floor((voxel + kScrollStep / 2) / kScrollStep)) * kScrollStep - kDim / 2;
		}
		const Box previous = origin[level];
		if (valid && desired == previous)
			continue;
		origin[level] = desired;
		const Box top{ desired[0] + kDim, desired[1] + kDim, desired[2] + kDim };
		bool whole = !valid;
		for (int k = 0; k < 3; ++k)
			whole = whole || std::abs(desired[k] - previous[k]) >= kDim;
		if (whole) {
			// A jump past the window empties the level for frames: traces would see open sky and unshadowed emitters until it is refilled.
			filled = false;
			Clear(level, desired, top, true);
			AddJob(level, desired, top, true);
			continue;
		}
		for (int k = 0; k < 3; ++k) {
			const int shift = desired[k] - previous[k];
			if (shift == 0)
				continue;
			Box lo = desired;
			Box hi = top;
			if (shift > 0)
				lo[k] = previous[k] + kDim;
			else
				hi[k] = previous[k];
			Clear(level, lo, hi, true);
			AddJob(level, lo, hi, true);
		}
	}
	valid = true;
}

void VoxelScene::Clear(uint a_level, const Box& a_lo, const Box& a_hi, bool a_radiance)
{
	auto context = globals::d3d::context;
	for (int k = 0; k < 3; ++k) {
		cbData.ClearMin[k] = a_lo[k];
		cbData.ClearMax[k] = a_hi[k];
	}
	cbData.ClearMin[3] = static_cast<int>(a_level);
	cbData.ClearMax[3] = a_radiance ? 1 : 0;
	cb->Update(cbData);
	BindClipmap(true);
	ID3D11UnorderedAccessView* light[1] = { a_radiance ? radiance->uav.get() : nullptr };
	context->CSSetUnorderedAccessViews(3, 1, light, nullptr);
	context->CSSetShader(clearCS.get(), nullptr, 0);
	context->Dispatch((a_hi[0] - a_lo[0] + 3) / 4, (a_hi[1] - a_lo[1] + 3) / 4, (a_hi[2] - a_lo[2] + 3) / 4);
	light[0] = nullptr;
	context->CSSetUnorderedAccessViews(3, 1, light, nullptr);
}

bool VoxelScene::TextureSlot(RE::NiSourceTexture* a_texture, SlotTable& a_table, ID3D11ComputeShader* a_shader, Buffer& a_output, uint a_groups, uint& o_slot, uint& a_budget)
{
	if (!a_texture)
		return true;
	if (const auto known = a_table.slots.find(a_texture); known != a_table.slots.end()) {
		o_slot = known->second;
		return true;
	}
	auto* rendererTexture = a_texture->rendererTexture;
	auto* view = rendererTexture ? reinterpret_cast<ID3D11ShaderResourceView*>(rendererTexture->resourceView) : nullptr;
	if (!view || a_table.free.empty())
		return true;
	D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
	view->GetDesc(&viewDesc);
	if (viewDesc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
		return true;
	if (a_budget == 0)
		return false;
	--a_budget;
	const uint16_t slot = a_table.free.back();
	a_table.free.pop_back();
	a_table.slots.emplace(a_texture, slot);

	auto context = globals::d3d::context;
	cbData.TextureSlot = slot;
	cb->Update(cbData);
	ID3D11Buffer* buffer = cb->CB();
	ID3D11UnorderedAccessView* nullUAVs[3] = {};
	context->CSSetUnorderedAccessViews(0, 3, nullUAVs, nullptr);
	ID3D11UnorderedAccessView* uav = a_output.uav.get();
	context->CSSetConstantBuffers(0, 1, &buffer);
	context->CSSetShaderResources(0, 1, &view);
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->CSSetShader(a_shader, nullptr, 0);
	context->Dispatch(a_groups, a_groups, 1);
	ID3D11ShaderResourceView* nullSRV = nullptr;
	context->CSSetShaderResources(0, 1, &nullSRV);
	context->CSSetUnorderedAccessViews(0, 1, nullUAVs, nullptr);
	o_slot = slot;
	return true;
}

void VoxelScene::PruneTextures()
{
	std::unordered_set<RE::NiSourceTexture*> used;
	auto collect = [&](const Mesh& a_mesh) {
		for (const auto& texture : a_mesh.textures) {
			if (texture)
				used.insert(texture.get());
		}
	};
	for (const auto& [shape, mesh] : meshes)
		collect(*mesh);
	for (const auto& job : jobs) {
		for (const auto& mesh : job.meshes)
			collect(*mesh);
	}
	for (const auto& addition : additions)
		collect(*addition.mesh);
	for (auto* table : { &averageSlots, &thumbSlots }) {
		for (auto it = table->slots.begin(); it != table->slots.end();) {
			if (used.contains(it->first)) {
				++it;
				continue;
			}
			table->free.push_back(it->second);
			it = table->slots.erase(it);
		}
	}
}

VoxelScene::Emit VoxelScene::EmitSubVoxel(const Mesh& a_mesh, uint a_level, const Box& a_lo, const Box& a_hi, Batch& a_batch)
{
	if (stamps.size() >= kMaxItems || (!stamps.empty() && a_batch.entryBudget == 0))
		return Emit::Stalled;
	uint diffuseSlot = (a_mesh.flags & kItemGlow) ? kSlotWhite : kSlotGrey;
	uint glowSlot = kSlotWhite;
	bool texturesReady = TextureSlot(a_mesh.textures[0].get(), averageSlots, averageCS.get(), *averages, 1, diffuseSlot, a_batch.textureBudget);
	if (a_mesh.flags & kItemGlowTexture)
		texturesReady = TextureSlot(a_mesh.textures[1].get(), averageSlots, averageCS.get(), *averages, 1, glowSlot, a_batch.textureBudget) && texturesReady;
	if (!texturesReady)
		return Emit::Stalled;
	const float size = VoxelSize(a_level);
	const float coverage = std::min(1.0f, std::numbers::pi_v<float> * a_mesh.radius * a_mesh.radius / (size * size));
	StampItem item{};
	for (int i = 0; i < 3; ++i) {
		item.boxMin[i] = a_lo[i];
		item.boxMax[i] = a_hi[i];
	}
	item.boxMin[3] = static_cast<int>(a_level);
	item.origin[0] = a_mesh.center.x;
	item.origin[1] = a_mesh.center.y;
	item.origin[2] = a_mesh.center.z;
	item.entryStart = a_batch.entryStart;
	item.entryCount = 1;
	item.flags = (a_mesh.flags & (kItemGlow | kItemGlowTexture)) | kItemSubVoxel;
	item.diffuseSlot = diffuseSlot;
	item.glowSlot = glowSlot;
	item.thumbSlot = kThumbNone;
	item.emissive[0] = a_mesh.emissive.x * coverage;
	item.emissive[1] = a_mesh.emissive.y * coverage;
	item.emissive[2] = a_mesh.emissive.z * coverage;
	stamps.push_back(item);
	a_batch.entryStart += 1;
	a_batch.entryBudget -= std::min<size_t>(a_batch.entryBudget, 1);
	return Emit::Emitted;
}

VoxelScene::Emit VoxelScene::EmitMesh(const Mesh& a_mesh, uint a_level, const Box& a_lo, const Box& a_hi, Batch& a_batch)
{
	if (IsSubVoxel(a_mesh, a_level))
		return EmitSubVoxel(a_mesh, a_level, a_lo, a_hi, a_batch);
	const VoxelModels::Model* model = a_mesh.model ? models.Find(a_mesh.model) : nullptr;
	if (a_mesh.model && (!model || (!model->ready && !model->failed)))
		return Emit::Skipped;
	const bool stamp = model && model->ready;
	const uint entryCount = stamp ? model->ranges[a_level].count : 0;
	if (stamp && entryCount == 0)
		return Emit::Skipped;
	if (batch.size() >= kMaxItems || stamps.size() >= kMaxItems)
		return Emit::Stalled;
	if (stamp ? (!stamps.empty() && entryCount > a_batch.entryBudget) : (!batch.empty() && a_mesh.triangleCount > a_batch.triangleBudget))
		return Emit::Stalled;
	const uint vertexBytes = Align16(a_mesh.vertexBytes);
	const uint indexBytes = Align16(a_mesh.indexBytes);
	auto known = a_batch.staged.find(a_mesh.shape.get());
	if (!stamp) {
		if (!a_mesh.vertexBuffer || vertexBytes > kScratchVertexBytes || indexBytes > kScratchIndexBytes)
			return Emit::Skipped;
		if (known == a_batch.staged.end() && (a_batch.vertexCursor + vertexBytes > kScratchVertexBytes || a_batch.indexCursor + indexBytes > kScratchIndexBytes))
			return Emit::Stalled;
	}
	uint slots[6];
	bool texturesReady = true;
	for (size_t i = 0; i < 6; ++i) {
		slots[i] = i == 0 && (a_mesh.flags & kItemGlow) ? kSlotWhite : kSlotGrey;
		texturesReady = TextureSlot(a_mesh.textures[i].get(), averageSlots, averageCS.get(), *averages, 1, slots[i], a_batch.textureBudget) && texturesReady;
	}
	uint thumbSlot = kThumbNone;
	if (a_mesh.flags & kItemAtlas)
		texturesReady = TextureSlot(a_mesh.textures[0].get(), thumbSlots, thumbCS.get(), *thumbs, kThumbSize / 8, thumbSlot, a_batch.textureBudget) && texturesReady;
	if (!texturesReady)
		return Emit::Stalled;
	const uint flags = thumbSlot == kThumbNone ? a_mesh.flags & ~kItemAtlas : a_mesh.flags;

	float transform[3][4];
	const auto& world = a_mesh.world;
	const float translate[3] = { world.translate.x, world.translate.y, world.translate.z };
	for (int i = 0; i < 3; ++i) {
		for (int j = 0; j < 3; ++j)
			transform[i][j] = world.rotate.entry[i][j] * world.scale;
		transform[i][3] = translate[i];
	}

	if (stamp) {
		const auto& range = model->ranges[a_level];
		StampItem item{};
		std::memcpy(item.transform, transform, sizeof(transform));
		for (int i = 0; i < 3; ++i) {
			item.boxMin[i] = a_lo[i];
			item.boxMax[i] = a_hi[i];
		}
		item.boxMin[3] = static_cast<int>(a_level);
		item.origin[0] = model->origin.x;
		item.origin[1] = model->origin.y;
		item.origin[2] = model->origin.z;
		item.origin[3] = VoxelSize(a_level);
		item.entryOffset = range.offset;
		item.entryStart = a_batch.entryStart;
		item.entryCount = range.count;
		item.flags = flags;
		item.diffuseSlot = slots[0];
		item.glowSlot = slots[1];
		item.thumbSlot = thumbSlot;
		item.emissive[0] = a_mesh.emissive.x;
		item.emissive[1] = a_mesh.emissive.y;
		item.emissive[2] = a_mesh.emissive.z;
		stamps.push_back(item);
		a_batch.entryStart += range.count;
		a_batch.entryBudget -= std::min<size_t>(a_batch.entryBudget, range.count);
		return Emit::Emitted;
	}

	if (known == a_batch.staged.end()) {
		auto context = globals::d3d::context;
		const D3D11_BOX vertexBox{ 0, 0, 0, a_mesh.vertexBytes, 1, 1 };
		context->CopySubresourceRegion(scratchVertices->resource.get(), 0, a_batch.vertexCursor, 0, 0, a_mesh.vertexBuffer, 0, &vertexBox);
		const D3D11_BOX indexBox{ 0, 0, 0, a_mesh.indexBytes, 1, 1 };
		context->CopySubresourceRegion(scratchIndices->resource.get(), 0, a_batch.indexCursor, 0, 0, a_mesh.indexBuffer, 0, &indexBox);
		known = a_batch.staged.emplace(a_mesh.shape.get(), std::make_pair(a_batch.vertexCursor, a_batch.indexCursor)).first;
		a_batch.vertexCursor += vertexBytes;
		a_batch.indexCursor += indexBytes;
	}
	Item item{};
	std::memcpy(item.transform, transform, sizeof(transform));
	for (int i = 0; i < 3; ++i) {
		item.boxMin[i] = a_lo[i];
		item.boxMax[i] = a_hi[i];
	}
	item.boxMin[3] = static_cast<int>(a_level);
	item.vertexOffset = known->second.first;
	item.indexOffset = known->second.second;
	item.stride = a_mesh.stride;
	item.flags = flags;
	item.uvOffset = a_mesh.uvOffset;
	item.colorOffset = a_mesh.colorOffset;
	item.landOffset = a_mesh.landOffset;
	item.normalOffset = a_mesh.normalOffset;
	item.thumbSlot = thumbSlot;
	item.triangleStart = a_batch.triangleStart;
	item.triangleCount = a_mesh.triangleCount;
	item.textureSlots[0] = slots[0] | (slots[1] << 16);
	item.textureSlots[1] = slots[2] | (slots[3] << 16);
	item.textureSlots[2] = slots[4] | (slots[5] << 16);
	item.emissive[0] = a_mesh.emissive.x;
	item.emissive[1] = a_mesh.emissive.y;
	item.emissive[2] = a_mesh.emissive.z;
	batch.push_back(item);
	a_batch.triangleStart += a_mesh.triangleCount;
	a_batch.triangleBudget -= std::min<size_t>(a_batch.triangleBudget, a_mesh.triangleCount);
	return Emit::Emitted;
}

void VoxelScene::Voxelize()
{
	batch.clear();
	stamps.clear();
	Batch state;
	state.triangleBudget = kTriangleBudget;
	state.entryBudget = kEntryBudget;
	state.textureBudget = kTextureBudget;

	// A model that just became usable has nothing in the clipmap yet, so its instances are stamped on top without clearing their boxes.
	bool stalled = false;
	while (!additions.empty() && !stalled) {
		auto& addition = additions.front();
		for (; addition.level < kLevels; ++addition.level) {
			Box lo, hi;
			if (!Qualifies(*addition.mesh, addition.level) || !BoundsBox(*addition.mesh, addition.level, lo, hi))
				continue;
			if (EmitMesh(*addition.mesh, addition.level, lo, hi, state) == Emit::Stalled) {
				stalled = true;
				break;
			}
		}
		if (!stalled)
			additions.pop_front();
	}

	while (!jobs.empty() && !stalled) {
		Job& job = jobs.front();
		Box lo, hi;
		bool empty = false;
		for (int k = 0; k < 3; ++k) {
			lo[k] = std::max(job.lo[k], origin[job.level][k]);
			hi[k] = std::min(job.hi[k], origin[job.level][k] + kDim);
			empty = empty || lo[k] >= hi[k];
		}
		if (empty) {
			jobs.pop_front();
			continue;
		}
		if (!job.started) {
			job.meshes.clear();
			for (const auto& [shape, mesh] : meshes) {
				Box meshLo, meshHi;
				if (Qualifies(*mesh, job.level) && BoundsBox(*mesh, job.level, meshLo, meshHi) && Overlaps(meshLo, meshHi, lo, hi))
					job.meshes.push_back(mesh);
			}
			if (!job.scroll && (!batch.empty() || !stamps.empty()) && !JobFits(job, state)) {
				job.meshes.clear();
				break;
			}
			job.started = true;
			Clear(job.level, lo, hi, false);
		}
		for (; job.next < job.meshes.size(); ++job.next) {
			if (EmitMesh(*job.meshes[job.next], job.level, lo, hi, state) == Emit::Stalled) {
				stalled = true;
				break;
			}
		}
		if (!stalled)
			jobs.pop_front();
	}

	stats.items = batch.size();
	stats.triangles = state.triangleStart;
	stats.stamps = stamps.size();
	stats.entries = state.entryStart;
	Dispatch(state.triangleStart, state.entryStart);
}

void VoxelScene::Dispatch(uint a_triangles, uint a_entries)
{
	auto context = globals::d3d::context;
	auto upload = [&](Buffer& a_buffer, const void* a_data, size_t a_bytes) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		DX::ThrowIfFailed(context->Map(a_buffer.resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
		std::memcpy(mapped.pData, a_data, a_bytes);
		context->Unmap(a_buffer.resource.get(), 0);
	};
	if (!batch.empty()) {
		upload(*items, batch.data(), batch.size() * sizeof(Item));
		cbData.ItemCount = static_cast<uint>(batch.size());
		cbData.WorkCount = a_triangles;
		cb->Update(cbData);
		BindClipmap(true);
		ID3D11ShaderResourceView* views[5] = { items->srv.get(), scratchVertices->srv.get(), scratchIndices->srv.get(), averages->srv.get(), thumbs->srv.get() };
		context->CSSetShaderResources(0, 5, views);
		context->CSSetShader(voxelizeCS.get(), nullptr, 0);
		context->Dispatch((a_triangles + 63) / 64, 1, 1);
	}
	if (!stamps.empty()) {
		upload(*stampItems, stamps.data(), stamps.size() * sizeof(StampItem));
		cbData.ItemCount = static_cast<uint>(stamps.size());
		cbData.WorkCount = a_entries;
		cb->Update(cbData);
		BindClipmap(true);
		ID3D11ShaderResourceView* views[5] = { stampItems->srv.get(), models.GetSRV(), nullptr, averages->srv.get(), thumbs->srv.get() };
		context->CSSetShaderResources(0, 5, views);
		context->CSSetShader(stampCS.get(), nullptr, 0);
		context->Dispatch((a_entries + 63) / 64, 1, 1);
	}
}

void VoxelScene::Light()
{
	auto context = globals::d3d::context;
	const auto& llf = globals::features::lightLimitFix;
	ID3D11ShaderResourceView* lights = llf.loaded && llf.lights ? llf.lights->srv.get() : nullptr;
	cbData.LightPeriod = kLightPeriod;
	cbData.LightFreshPeriod = kLightFreshPeriod;
	cbData.LightCount = lights ? llf.lightCount : 0;
	// Sky::Update (14040ab40) gives an interior cell's directional colour to the sun light (14040ba70 -> 1402b62c0 reads INTERIOR_DATA +4), which Lighting.hlsl draws without a directional shadow.
	const bool interiorCell = globals::game::tes && globals::game::tes->interiorCell;
	cbData.LightFlags = kLightSun | (interiorCell ? 0u : kLightSunShadow) | (Util::IsInterior() ? 0u : kLightSky);
	cbData.LightFrame = ++lightFrame;
	cbData.LightBlend = kLightBlend;
	WriteEmitters();
	BindClipmap(false);
	ID3D11ShaderResourceView* nullGeometry = nullptr;
	context->CSSetShaderResources(0, 1, &nullGeometry);
	cb->Update(cbData);
	ID3D11Buffer* shared[2] = { globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
	context->CSSetConstantBuffers(5, 2, shared);
	ID3D11ShaderResourceView* lightViews[2] = { lights, averages->srv.get() };
	context->CSSetShaderResources(3, 2, lightViews);
	auto& physicalSky = globals::features::physicalSky;
	ID3D11ShaderResourceView* transmittance = physicalSky.loaded && physicalSky.texTrLut ? physicalSky.texTrLut->srv.get() : nullptr;
	ID3D11SamplerState* sampler = linearSampler.get();
	context->CSSetShaderResources(61, 1, &transmittance);
	context->CSSetSamplers(0, 1, &sampler);
	ID3D11UnorderedAccessView* outputs[2] = { radiance->uav.get(), geometry->uav.get() };
	context->CSSetUnorderedAccessViews(0, 2, outputs, nullptr);
	context->CSSetShader(lightCS.get(), nullptr, 0);
	context->Dispatch(kDim / 4, kDim / 4, kDim * kLevels / 4);
	ID3D11ShaderResourceView* nullSRV = nullptr;
	context->CSSetShaderResources(61, 1, &nullSRV);
}

void VoxelScene::BindClipmap(bool a_writable)
{
	auto context = globals::d3d::context;
	for (uint level = 0; level < kLevels; ++level) {
		for (int k = 0; k < 3; ++k)
			cbData.LevelOrigin[level][k] = origin[level][k];
	}
	ID3D11Buffer* buffer = cb->CB();
	context->CSSetConstantBuffers(0, 1, &buffer);
	if (a_writable) {
		ID3D11ShaderResourceView* nullSRVs[5] = {};
		context->CSSetShaderResources(0, 5, nullSRVs);
		ID3D11UnorderedAccessView* uavs[3] = { geometry->uav.get(), albedo->uav.get(), emissive->uav.get() };
		context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
	} else {
		ID3D11UnorderedAccessView* nullUAVs[3] = {};
		context->CSSetUnorderedAccessViews(0, 3, nullUAVs, nullptr);
		ID3D11ShaderResourceView* views[3] = { geometry->srv.get(), albedo->srv.get(), emissive->srv.get() };
		context->CSSetShaderResources(0, 3, views);
	}
}

void VoxelScene::Unbind()
{
	auto context = globals::d3d::context;
	ID3D11ShaderResourceView* nullSRVs[5] = {};
	ID3D11UnorderedAccessView* nullUAVs[3] = {};
	ID3D11Buffer* nullCB = nullptr;
	context->CSSetShaderResources(0, 5, nullSRVs);
	context->CSSetUnorderedAccessViews(0, 3, nullUAVs, nullptr);
	context->CSSetConstantBuffers(0, 1, &nullCB);
	context->CSSetShader(nullptr, nullptr, 0);
}

void VoxelScene::DrawDebugView(uint a_mode, bool a_behind)
{
	if (!Ready() || !valid)
		return;
	const auto& proj = globals::game::frameBufferCached.GetCameraProj();
	cbData.DebugNDCToViewMul[0] = 2.0f / proj(0, 0);
	cbData.DebugNDCToViewMul[1] = -2.0f / proj(1, 1);
	cbData.DebugNDCToViewAdd[0] = -1.0f / proj(0, 0);
	cbData.DebugNDCToViewAdd[1] = 1.0f / proj(1, 1);
	cbData.DebugSize[0] = kDebugWidth;
	cbData.DebugSize[1] = kDebugHeight;
	cbData.DebugMode = a_mode;
	cbData.DebugBehind = a_behind ? 1u : 0u;
	BindClipmap(false);
	cb->Update(cbData);

	auto context = globals::d3d::context;
	ID3D11ShaderResourceView* lit = radiance->srv.get();
	context->CSSetShaderResources(3, 1, &lit);
	ID3D11UnorderedAccessView* output = debugTexture->uav.get();
	context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
	context->CSSetShader(debugCS.get(), nullptr, 0);
	context->Dispatch((kDebugWidth + 7) / 8, (kDebugHeight + 7) / 8, 1);
	Unbind();
}
