#include "Features/RadianceCascades/VoxelScene.h"

#include "Features/LightLimitFix.h"
#include "Features/PhysicalSky.h"
#include "Globals.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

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
	constexpr uint kDebugWidth = 640;
	constexpr uint kDebugHeight = 360;
	constexpr uint8_t kCellAttached = 7;
	constexpr int kLightSlabDepth = 32;
	constexpr uint kLightSlabs = VoxelScene::kDim / kLightSlabDepth;
	constexpr uint kLightSun = 1;
	constexpr uint kLightSky = 2;
	constexpr float kEmitterMinEmissive = 4.0f;  // brightest channel of a mesh's emissive colour times multiplier at which it lights as an emitter
	constexpr int kMaxDepth = 48;

	constexpr uint kItemNormals = 1u << 1;
	constexpr uint kItemColors = 1u << 2;
	constexpr uint kItemLandscape = 1u << 3;
	constexpr uint kItemFoliage = 1u << 4;
	constexpr uint kItemGlow = 1u << 5;
	constexpr uint kItemGlowTexture = 1u << 6;
	constexpr uint kItemAtlas = 1u << 7;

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

	// Six faces of radiance per voxel, stacked along x; mirrors Store in VoxelLightCS.hlsl.
	D3D11_TEXTURE3D_DESC radianceDesc = desc;
	radianceDesc.Width = kDim * 6;
	radianceDesc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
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
	filled = filled || (valid && jobs.empty());
	Light();
	Unbind();
	globals::profiler->EndPass();

	stats.meshes = meshes.size();
	stats.jobs = jobs.size();
	stats.textures = averageSlots.slots.size();
	stats.lodMeshes = static_cast<size_t>(std::ranges::count_if(meshes, [](const auto& a_entry) { return a_entry.second->lod; }));
	stats.models = models.GetModelCount();
	stats.emitters = cbData.EmitterCount;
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
	}
	for (const auto& [shape, mesh] : found) {
		if (mesh->model)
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
	std::vector<std::pair<float, const Mesh*>> candidates;
	for (const auto& [shape, mesh] : meshes) {
		const float peak = std::max({ mesh->emissive.x, mesh->emissive.y, mesh->emissive.z });
		if (mesh->lod || (mesh->flags & kItemGlow) || peak < kEmitterMinEmissive)
			continue;
		const RE::NiPoint3 offset{ mesh->center.x - camera.x, mesh->center.y - camera.y, mesh->center.z - camera.z };
		if (offset.Length() - mesh->radius > kPersistentRange)
			continue;
		candidates.emplace_back(peak * mesh->radius * mesh->radius, mesh.get());
	}
	const size_t count = std::min<size_t>(candidates.size(), kMaxEmitters);
	std::partial_sort(candidates.begin(), candidates.begin() + count, candidates.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
	cbData.EmitterCount = static_cast<uint>(count);
	for (size_t i = 0; i < count; ++i) {
		const Mesh& mesh = *candidates[i].second;
		cbData.EmitterSphere[i][0] = mesh.center.x;
		cbData.EmitterSphere[i][1] = mesh.center.y;
		cbData.EmitterSphere[i][2] = mesh.center.z;
		cbData.EmitterSphere[i][3] = mesh.radius;
		cbData.EmitterColor[i][0] = mesh.emissive.x;
		cbData.EmitterColor[i][1] = mesh.emissive.y;
		cbData.EmitterColor[i][2] = mesh.emissive.z;
		cbData.EmitterColor[i][3] = 0.0f;
	}
}

void VoxelScene::Visit(RE::NiAVObject* a_object, int a_depth, bool a_lod, std::unordered_map<RE::BSTriShape*, std::shared_ptr<const Mesh>>& a_found)
{
	if (!a_object || a_depth > kMaxDepth || a_object->GetFlags().any(RE::NiAVObject::Flag::kHidden))
		return;
	if (auto* ref = a_object->GetUserData(); ref && ref->As<RE::Actor>())
		return;
	if (auto* node = a_object->AsNode()) {
		for (auto& child : node->GetChildren())
			Visit(child.get(), a_depth + 1, a_lod, a_found);
		return;
	}
	auto* shape = a_object->AsTriShape();
	if (!shape || a_found.contains(shape))
		return;
	const auto known = meshes.find(shape);
	if (known != meshes.end() && known->second->world == shape->world && known->second->data.get() == shape->GetGeometryRuntimeData().rendererData) {
		a_found.emplace(shape, known->second);
		return;
	}
	if (auto mesh = MakeMesh(*shape, a_lod))
		a_found.emplace(shape, std::move(mesh));
}

std::shared_ptr<const VoxelScene::Mesh> VoxelScene::MakeMesh(RE::BSTriShape& a_shape, bool a_lod) const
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
		if (alpha && alpha->GetAlphaTesting())
			mesh->flags |= kItemFoliage;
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
		if (lighting->flags.any(Flag::kOwnEmit, Flag::kGlowMap) && lighting->emissiveColor) {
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
		if (!material)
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
	mesh->world = a_shape.world;
	mesh->center = a_shape.worldBound.center;
	mesh->radius = a_shape.worldBound.radius;
	return mesh;
}

bool VoxelScene::Qualifies(const Mesh& a_mesh, uint a_level) const
{
	return a_mesh.radius >= kMinRadius * VoxelSize(a_level) && (!a_mesh.lod || a_level >= kFirstLODLevel);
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

void VoxelScene::AddJob(uint a_level, const Box& a_lo, const Box& a_hi, bool a_front)
{
	for (auto& job : jobs) {
		if (job.started || job.level != a_level)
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
	if (a_front)
		jobs.push_front(std::move(job));
	else
		jobs.push_back(std::move(job));
}

void VoxelScene::Scroll(const RE::NiPoint3& a_camera)
{
	const float position[3] = { a_camera.x, a_camera.y, a_camera.z };
	if (!valid) {
		const float zero[4] = {};
		globals::d3d::context->ClearUnorderedAccessViewFloat(radiance->uav.get(), zero);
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

VoxelScene::Emit VoxelScene::EmitMesh(const Mesh& a_mesh, uint a_level, const Box& a_lo, const Box& a_hi, Batch& a_batch)
{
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
		if (vertexBytes > kScratchVertexBytes || indexBytes > kScratchIndexBytes)
			return Emit::Skipped;
		if (known == a_batch.staged.end() && (a_batch.vertexCursor + vertexBytes > kScratchVertexBytes || a_batch.indexCursor + indexBytes > kScratchIndexBytes))
			return Emit::Stalled;
	}
	uint slots[6];
	bool texturesReady = true;
	for (size_t i = 0; i < 6; ++i) {
		slots[i] = kSlotGrey;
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
			job.started = true;
			for (const auto& [shape, mesh] : meshes) {
				Box meshLo, meshHi;
				if (Qualifies(*mesh, job.level) && BoundsBox(*mesh, job.level, meshLo, meshHi) && Overlaps(meshLo, meshHi, lo, hi))
					job.meshes.push_back(mesh);
			}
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
	cbData.LightLevel = lightStep / kLightSlabs;
	cbData.LightSlice = lightStep % kLightSlabs;
	cbData.LightCount = lights ? llf.lightCount : 0;
	cbData.LightFlags = (globals::game::tes && !globals::game::tes->interiorCell ? kLightSun : 0u) | (Util::IsInterior() ? 0u : kLightSky);
	lightStep = (lightStep + 1) % (kLevels * kLightSlabs);
	BindClipmap(false);
	cb->Update(cbData);
	ID3D11Buffer* shared[2] = { globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
	context->CSSetConstantBuffers(5, 2, shared);
	context->CSSetShaderResources(3, 1, &lights);
	auto& physicalSky = globals::features::physicalSky;
	ID3D11ShaderResourceView* transmittance = physicalSky.loaded && physicalSky.texTrLut ? physicalSky.texTrLut->srv.get() : nullptr;
	ID3D11SamplerState* sampler = linearSampler.get();
	context->CSSetShaderResources(61, 1, &transmittance);
	context->CSSetSamplers(0, 1, &sampler);
	ID3D11UnorderedAccessView* output = radiance->uav.get();
	context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
	context->CSSetShader(lightCS.get(), nullptr, 0);
	context->Dispatch(kDim / 4, kDim / 4, kLightSlabDepth / 4);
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
