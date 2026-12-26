#include "InteriorScene.h"

#include "Features/InteriorSun.h"
#include "Features/LinearLighting.h"
#include "Features/RadianceCascades.h"
#include "Globals.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Holders.h"
#include "TruePBR.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"

namespace
{
	using PropertyFlag = RE::BSShaderProperty::EShaderPropertyFlag;
	using InteriorVoxel::Vector;

	constexpr std::uint32_t kDoorStillFrames = 2;  // a door is built again once it has not moved for this many
	constexpr std::uint32_t kAlphaRefShift = 8;
	constexpr float kKeptReach = InteriorVoxel::kBlockSize * BrickWindow::kMaxCellBlocks / 4;  // of the part made of a cell too long for all of it

	InteriorVoxel::Working WorkingSpace()
	{
		const auto& linearLighting = globals::features::linearLighting;
		if (!linearLighting.IsLinearLightingActive())
			return InteriorVoxel::Working::kGamma;
		return linearLighting.IsACEScgActive() ? InteriorVoxel::Working::kLinearACEScg : InteriorVoxel::Working::kLinear;
	}

	bool IsVoxelSource(const RE::TESObjectREFR& a_ref)
	{
		if (a_ref.IsDisabled() || a_ref.IsDeleted())
			return false;
		const auto* base = a_ref.GetBaseObject();
		if (!base)
			return false;
		switch (base->GetFormType()) {
		case RE::FormType::Static:
		case RE::FormType::MovableStatic:
		case RE::FormType::Furniture:
		case RE::FormType::Door:
		case RE::FormType::Container:
		case RE::FormType::Activator:
		case RE::FormType::TalkingActivator:
		case RE::FormType::Light:
		case RE::FormType::Tree:
		case RE::FormType::Flora:
			return true;
		default:
			return false;
		}
	}

	// markers and switched-off parts are culled somewhere between the shape and the reference's root
	bool IsHidden(const RE::NiAVObject* a_object, const RE::NiAVObject* a_root)
	{
		for (const auto* object = a_object; object; object = object->parent) {
			if (object->GetAppCulled())
				return true;
			if (object == a_root)
				break;
		}
		return false;
	}

	const RE::NiSourceTexture* DiffuseOf(const RE::BSShaderProperty& a_property)
	{
		const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(a_property.material);
		return material ? material->diffuseTexture.get() : nullptr;
	}

	// the engine gives a material its placeholder until the queued texture loads, then swaps the pointer in (BSLightingShaderMaterialBase::OnLoadTextureSet se 0x12cf480 / ae 0x14b7920 / 1.7.104 0x1523d20)
	bool TextureReady(const RE::NiSourceTexture* a_texture)
	{
		static REL::Relocation<RE::NiTexture**> placeholder{ RELOCATION_ID(525021, 411503) };  // diffuse placeholder
		return a_texture && a_texture != *placeholder && a_texture->rendererTexture && a_texture->rendererTexture->resourceView;
	}
}

void InteriorScene::RegisterHolders()
{
	using namespace Snapshot::Holders;
	Register({ .name = "RadianceCascades.InteriorSurfaces",
		.bound = Bound::World,
		.side = Side::Game,
		.count = [] {
			const auto& self = globals::features::radianceCascades.GetInteriorScene();
			return Count{ .items = self.pending.size() + self.emitters.size() }; },
		.holds = "the shader property of an interior mesh whose texture is loading or whose glow can change",
		.end = [] { globals::features::radianceCascades.GetInteriorScene().Clear(); } });
}

void InteriorScene::RegisterEvents()
{
	if (auto* events = RE::ScriptEventSourceHolder::GetSingleton()) {
		events->AddEventSink<RE::TESOpenCloseEvent>(this);
		events->AddEventSink<RE::TESCellFullyLoadedEvent>(this);
	}
}

RE::BSEventNotifyControl InteriorScene::ProcessEvent(const RE::TESOpenCloseEvent* a_event, RE::BSTEventSource<RE::TESOpenCloseEvent>*)
{
	auto* ref = a_event ? a_event->ref.get() : nullptr;
	if (ref && watchingDoors) {
		const std::scoped_lock guard(eventLock);
		doorEvents.push_back(ref->GetHandle());
	}
	return RE::BSEventNotifyControl::kContinue;
}

RE::BSEventNotifyControl InteriorScene::ProcessEvent(const RE::TESCellFullyLoadedEvent* a_event, RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*)
{
	if (a_event)
		loadedCell = a_event->cell;
	return RE::BSEventNotifyControl::kContinue;
}

std::shared_ptr<const InteriorVoxel::Cell> InteriorScene::Voxels() const
{
	const std::scoped_lock guard(jobLock);
	return voxels;
}

void InteriorScene::Clear()
{
	cell = nullptr;
	collected = false;
	instances = {};
	owners = {};
	meshes = {};
	doorBounds.clear();
	watchingDoors = false;
	watched.clear();
	textureIndex.clear();
	rows.clear();
	textures.clear();
	emits.clear();
	pending.clear();
	emitters.clear();
	block = {};
	{
		const std::scoped_lock guard(eventLock);
		doorEvents.clear();
	}
	const std::scoped_lock guard(jobLock);
	jobs.clear();
	voxels = nullptr;
}

void InteriorScene::Capture(Snapshot::Builder& a_builder, bool a_active)
{
	RunJobs();
	auto* tes = CS_ENGINE_READ(TES, CapturePoint, globals::game::tes);
	auto* current = a_active && tes ? tes->interiorCell : nullptr;
	const auto space = WorkingSpace();
	// the same cell loaded once more, as from a save, has its references placed anew
	const bool loadedAgain = current && loadedCell.exchange(nullptr) == current;
	if (current != cell || loadedAgain || (collected && space != working))
		Clear();
	if (!current)
		return;
	const auto& eye = a_builder.GameCamera().position;
	const Vector camera{ eye.x, eye.y, eye.z };
	cell = current;
	if (!collected) {
		// the engine sends TESCellFullyLoadedEvent as it sets this, once every reference's 3D is in
		const auto* data = CS_ENGINE_READ(Scene, CapturePoint, current->GetRuntimeData().loadedData);
		if (!data || !data->refsFullyLoaded)
			return;
		working = space;
		Start(current, camera);
	} else {
		CheckPendingTextures();
		RefreshEmission();
		WatchDoors();
		const auto made = Voxels();
		const float away = std::hypot(camera[0] - around[0], camera[1] - around[1], camera[2] - around[2]);
		if (made && made->serial == serial && !made->whole && away > kKeptReach) {
			around = camera;
			Send({ .serial = serial, .instances = std::make_shared<const Instances>(instances), .around = camera, .working = working });
		}
	}

	block.serial = serial;
	block.pendingTextures = static_cast<std::uint32_t>(pending.size());
	if (std::exchange(texturesChanged, false))
		block.textures = std::make_shared<const std::vector<std::uint32_t>>(textures);
	if (std::exchange(emitsChanged, false))
		block.emits = std::make_shared<const std::vector<Emit>>(emits);
	{
		const std::scoped_lock guard(jobLock);
		block.failed = failedSerial == serial;
	}
	a_builder.Set(block);
}

void InteriorScene::Start(RE::TESObjectCELL* a_cell, const Vector& a_around)
{
	++serial;
	collected = true;
	around = a_around;
	texturesChanged = emitsChanged = true;
	watchingDoors = true;
	a_cell->ForEachReference([this](RE::TESObjectREFR* a_ref) {
		CollectReference(a_ref);
		return RE::BSContainer::ForEachResult::kContinue;
	});
	meshes = {};
	Send({ .serial = serial, .instances = std::make_shared<const Instances>(instances), .around = a_around, .working = working });
}

void InteriorScene::CollectReference(RE::TESObjectREFR* a_ref)
{
	auto* root = a_ref && IsVoxelSource(*a_ref) ? a_ref->Get3D() : nullptr;
	if (!root)
		return;
	const auto owner = a_ref->GetHandle().native_handle();
	RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* a_geometry) {
		CollectGeometry(a_geometry, root, owner);
		return RE::BSVisit::BSVisitControl::kContinue;
	});
	// the forms that send open and close events: where each is now, so a rebuild clears where it was
	const auto type = a_ref->GetBaseObject()->GetFormType();
	if (type == RE::FormType::Door || type == RE::FormType::Container)
		doorBounds[owner] = root->worldBound;
}

// the engine's own rule for its static index lists (se 0x12de880 / ae 0x14c7fb0 / 1.7.104 0x15343e0) plus skinning
RE::BSLightingShaderProperty* InteriorScene::SolidProperty(RE::BSGeometry* a_geometry, const RE::NiAVObject* a_root)
{
	const auto type = a_geometry->GetType().get();
	if (type != RE::BSGeometry::Type::kTriShape && type != RE::BSGeometry::Type::kMultiIndexTriShape)
		return nullptr;
	const auto& data = a_geometry->GetGeometryRuntimeData();
	auto* property = data.skinInstance ? nullptr : netimmerse_cast<RE::BSLightingShaderProperty*>(data.shaderProperty.get());
	if (!property || !property->material)
		return nullptr;
	// alpha tested counts as solid, as in the engine's own shadow maps; only blended is skipped
	const auto* alpha = data.alphaProperty.get();
	return (alpha && alpha->GetAlphaBlending()) || IsHidden(a_geometry, a_root) ? nullptr : property;
}

InteriorVoxel::Instance InteriorScene::Place(const RE::BSGeometry& a_geometry, const RE::BSLightingShaderProperty& a_property, std::shared_ptr<const InteriorVoxel::Mesh> a_mesh)
{
	InteriorVoxel::Instance instance;
	const auto& world = a_geometry.world;
	const auto& bound = a_geometry.worldBound;
	for (int r = 0; r < 3; ++r) {
		for (int c = 0; c < 3; ++c)
			instance.rows[r][c] = world.rotate.entry[r][c] * world.scale;
		instance.rows[r][3] = world.translate[r];
		instance.lo[r] = bound.center[r] - bound.radius;
		instance.hi[r] = bound.center[r] + bound.radius;
	}
	instance.mesh = std::move(a_mesh);
	instance.twoSided = a_property.flags.any(PropertyFlag::kTwoSided);
	return instance;
}

void InteriorScene::CollectGeometry(RE::BSGeometry* a_geometry, RE::NiAVObject* a_root, Handle a_owner)
{
	auto* property = SolidProperty(a_geometry, a_root);
	if (!property)
		return;
	auto mesh = MeshOf(a_geometry);
	if (!mesh)
		return;

	const auto* alpha = a_geometry->GetGeometryRuntimeData().alphaProperty.get();
	Surface surface;
	surface.property.reset(property);
	// an alpha tested mesh lets light through where its texture is cut away
	surface.alphaRef = alpha && alpha->GetAlphaTesting() ? alpha->alphaThreshold : 0u;
	surface.pbr = IsMaterialOfType<BSLightingShaderMaterialPBR>(property->material);
	surface.window = globals::features::interiorSun.IsGlowingWindow(*property, a_geometry);

	auto instance = Place(*a_geometry, *property, std::move(mesh));
	// true pbr keeps its base colour in the diffuse slot and ignores vertex colour (Lighting.hlsl, vertexColor)
	instance.tinted = !surface.pbr && property->flags.any(PropertyFlag::kVertexColors);
	instance.surface = RowOf(surface);
	instances.push_back(std::move(instance));
	owners.push_back(a_owner);
}

// kit pieces share their renderer data, so each distinct mesh is read once
std::shared_ptr<const InteriorVoxel::Mesh> InteriorScene::MeshOf(RE::BSGeometry* a_geometry)
{
	const auto [entry, added] = meshes.try_emplace(a_geometry->GetGeometryRuntimeData().rendererData);
	if (added)
		entry->second = ReadMesh(*a_geometry);
	return entry->second;
}

std::shared_ptr<const InteriorVoxel::Mesh> InteriorScene::ReadMesh(const RE::BSGeometry& a_geometry, bool a_shading)
{
	using Vertex = RE::BSGraphics::Vertex;
	const auto* data = a_geometry.GetGeometryRuntimeData().rendererData;
	const auto* shape = const_cast<RE::BSGeometry&>(a_geometry).AsTriShape();
	if (!data || !data->rawVertexData || !data->rawIndexData || !shape)
		return nullptr;
	// the engine reads the stride from the desc's low nibble; clib's GetSize counts every position as full precision
	auto desc = data->vertexDesc;
	const auto stride = static_cast<std::size_t>((std::bit_cast<std::uint64_t>(desc) & 0xF) * 4);
	const auto& counts = shape->GetTrishapeRuntimeData();
	if (stride < sizeof(Vector) || counts.vertexCount == 0 || counts.triangleCount == 0)
		return nullptr;
	auto mesh = std::make_shared<InteriorVoxel::Mesh>();
	const auto* vertices = reinterpret_cast<const std::byte*>(data->rawVertexData);
	const auto read = [&]<class T>(std::vector<T>& a_out, std::size_t a_offset) {
		a_out.resize(counts.vertexCount);
		for (std::size_t i = 0; i < a_out.size(); ++i)
			std::memcpy(&a_out[i], vertices + i * stride + a_offset, sizeof(T));
	};
	// skyrim se positions are always float3 + bitangent x; the full precision flag is fallout 4's
	read(mesh->positions, 0);
	if (a_shading && desc.HasFlag(Vertex::VF_NORMAL))
		read(mesh->normals, desc.GetAttributeOffset(Vertex::VA_NORMAL));
	if (a_shading && desc.HasFlag(Vertex::VF_COLORS))
		read(mesh->colors, desc.GetAttributeOffset(Vertex::VA_COLOR));
	const auto* indices = reinterpret_cast<const std::uint16_t*>(data->rawIndexData);
	mesh->indices.assign(indices, indices + static_cast<std::size_t>(counts.triangleCount) * 3);
	return mesh;
}

// gives a mesh its row in the tables the cells name it by; one still on the placeholder is watched until its texture lands
std::uint32_t InteriorScene::RowOf(const Surface& a_surface)
{
	const auto& property = static_cast<const RE::BSLightingShaderProperty&>(*a_surface.property);
	const auto* diffuse = DiffuseOf(property);
	const auto texture = TextureIndex(diffuse, a_surface.pbr, false, a_surface.alphaRef);
	const auto next = static_cast<std::uint32_t>(textures.size());
	auto& row = rows.try_emplace(&property, next).first->second;
	// another texture: a new mesh where the engine freed the last one's property
	if (row != next && textures[row] != texture)
		row = next;
	if (row != next)
		return row;
	if (next == kMaxRows)
		return row = kMaxRows - 1;
	textures.push_back(texture);
	texturesChanged = emitsChanged = true;
	if (!TextureReady(diffuse))
		pending.push_back({ a_surface, diffuse, row });
	emits.push_back(EmissionOf(a_surface));
	const auto* color = property.emissiveColor;
	const bool glows = color && property.emissiveMult > 0.0f && std::max({ color->red, color->green, color->blue }) > 0.0f;
	if (glows || property.flags.any(PropertyFlag::kExternalEmittance) || property.GetControllers())
		emitters.push_back({ a_surface, row });
	return row;
}

// a texture's place among those averaged, once from its smallest mip; the placeholder counts too, it is what the game draws
std::uint32_t InteriorScene::TextureIndex(const RE::NiSourceTexture* a_texture, bool a_pbr, bool a_glow, std::uint32_t a_alphaRef)
{
	if (!a_texture || !a_texture->rendererTexture || !a_texture->rendererTexture->resourceView)
		return kNoTexture;
	const std::uint32_t flags = (a_pbr ? 1u : 0u) | (a_glow ? 2u : 0u);
	const auto key = reinterpret_cast<std::uintptr_t>(a_texture) | flags | (static_cast<std::uintptr_t>(a_alphaRef) << 56);
	if (const auto found = textureIndex.find(key); found != textureIndex.end())
		return found->second;
	auto* view = REX::W32::AsReal(a_texture->rendererTexture->resourceView);
	D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
	view->GetDesc(&desc);
	if (textureIndex.size() >= kMaxTextures || desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
		return kNoTexture;
	const auto index = static_cast<std::uint32_t>(textureIndex.size());
	textureIndex.emplace(key, index);
	const std::uint64_t cookie = (serial << 32) | (static_cast<std::uint64_t>(index) << 16) | flags | (a_alphaRef << kAlphaRefShift);
	DCLF::GpuTextures::Get().Request(view, DCLF::GpuTextures::Tag(DCLF::GpuTextures::Source::Feature), replies, cookie);
	return index;
}

// a mesh's emission as Lighting.hlsl has it now (emitColor); nothing while its glow map is not there
InteriorScene::Emit InteriorScene::EmissionOf(const Surface& a_surface)
{
	const auto& property = static_cast<const RE::BSLightingShaderProperty&>(*a_surface.property);
	const auto* material = property.material;
	Emit emit{};
	if (!property.emissiveColor || !material)
		return emit;
	if (a_surface.pbr || material->GetFeature() == RE::BSShaderMaterial::Feature::kGlowMap) {
		const RE::NiSourceTexture* map = a_surface.pbr ? static_cast<const BSLightingShaderMaterialPBR*>(material)->emissiveTexture.get() : static_cast<const RE::BSLightingShaderMaterialGlowmap*>(material)->glowTexture.get();
		if (a_surface.pbr && map == CS_ENGINE_READ(GraphicsState, CapturePoint, globals::game::graphicsState)->GetRuntimeData().defaultTextureBlack.get())
			return emit;
		emit.glow = TextureIndex(map, a_surface.pbr, true, 0);
		if (emit.glow == kNoTexture)
			return emit;
		emit.glow |= a_surface.pbr ? kUntintedGlow : 0u;
	}
	const auto& linearLighting = globals::features::linearLighting;
	auto color = linearLighting.IsLinearLightingActive() ? linearLighting.EmissiveToWorking(property) : *property.emissiveColor * property.emissiveMult;
	color *= a_surface.window ? globals::features::interiorSun.settings.WindowGlowMultiplier : 1.0f;
	emit.color = { color.red, color.green, color.blue };
	return emit;
}

// windows follow the weather and the hour, animated glows their controllers
void InteriorScene::RefreshEmission()
{
	for (const auto& emitter : emitters) {
		const Emit now = EmissionOf(emitter.surface);
		if (now == emits[emitter.row])
			continue;
		emits[emitter.row] = now;
		emitsChanged = true;
	}
}

void InteriorScene::CheckPendingTextures()
{
	std::erase_if(pending, [this](PendingTexture& a_pending) {
		const auto& surface = a_pending.surface;
		const auto* diffuse = DiffuseOf(*surface.property);
		const bool ready = TextureReady(diffuse);
		if (ready || diffuse != a_pending.current) {
			a_pending.current = diffuse;
			textures[a_pending.row] = TextureIndex(diffuse, surface.pbr, false, surface.alphaRef);
			texturesChanged = true;
		}
		return ready;
	});
}

// nothing to do while no door has sent an event; a watched door costs a bound compare a frame until it settles
void InteriorScene::WatchDoors()
{
	{
		const std::scoped_lock guard(eventLock);
		for (const auto& handle : doorEvents) {
			if (std::ranges::none_of(watched, [&handle](const DoorWatch& a_watch) { return a_watch.handle == handle; }))
				watched.push_back({ handle });
		}
		doorEvents.clear();
	}
	std::erase_if(watched, [this](DoorWatch& a_watch) { return SettleDoor(a_watch); });
}

// true once the door is gone or built again: its bound unchanged for kDoorStillFrames and the engine no longer opening or closing it (BGSOpenCloseForm::GetOpenState se 14180 / ae 14288)
bool InteriorScene::SettleDoor(DoorWatch& a_watch)
{
	const auto ref = a_watch.handle.get();
	auto* root = ref && ref->GetParentCell() == cell ? ref->Get3D() : nullptr;
	if (!root)
		return true;
	const auto& bound = root->worldBound;
	const bool moved = !(bound.center == a_watch.last.center) || bound.radius != a_watch.last.radius;
	a_watch.last = bound;
	a_watch.still = moved ? 0 : a_watch.still + 1;
	const auto state = RE::BGSOpenCloseForm::GetOpenState(ref.get());
	if (a_watch.still < kDoorStillFrames || state == RE::BGSOpenCloseForm::OPEN_STATE::kOpening || state == RE::BGSOpenCloseForm::OPEN_STATE::kClosing)
		return false;
	Job job{ .serial = serial, .working = working, .whole = false };
	const auto owner = a_watch.handle.native_handle();
	const auto last = doorBounds.find(owner);
	const auto& before = last != doorBounds.end() ? last->second : bound;
	for (int a = 0; a < 3; ++a) {
		job.lo[a] = std::min(bound.center[a] - bound.radius, before.center[a] - before.radius);
		job.hi[a] = std::max(bound.center[a] + bound.radius, before.center[a] + before.radius);
	}
	std::size_t kept = 0;
	for (std::size_t i = 0; i < instances.size(); ++i) {
		if (owners[i] == owner)
			continue;
		if (kept != i) {
			instances[kept] = std::move(instances[i]);
			owners[kept] = owners[i];
		}
		++kept;
	}
	instances.resize(kept);
	owners.resize(kept);
	CollectReference(ref.get());
	meshes = {};
	job.instances = std::make_shared<const Instances>(instances);
	Send(std::move(job));
	return true;
}

void InteriorScene::Send(Job a_job)
{
	{
		const std::scoped_lock guard(jobLock);
		jobs.push_back(std::move(a_job));
	}
	RunJobs();
}

// one thread at a time takes the jobs in order, and ends once there are none
void InteriorScene::RunJobs()
{
	if (busy)
		return;
	if (worker.joinable())
		worker.join();
	{
		const std::scoped_lock guard(jobLock);
		if (jobs.empty())
			return;
	}
	busy = true;
	worker = std::jthread([this] {
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
		for (;;) {
			Job job;
			std::shared_ptr<const InteriorVoxel::Cell> last;
			{
				const std::scoped_lock guard(jobLock);
				if (jobs.empty())
					break;
				job = std::move(jobs.front());
				jobs.erase(jobs.begin());
				last = voxels;
			}
			std::shared_ptr<const InteriorVoxel::Cell> made;
			if (job.whole)
				made = InteriorVoxel::Build(*job.instances, job.around, job.working, job.serial);
			else if (last && last->serial == job.serial)
				made = InteriorVoxel::Rebuild(*last, *job.instances, job.lo, job.hi, job.working);
			const std::scoped_lock guard(jobLock);
			if (made)
				voxels = std::move(made);
			else if (job.whole)
				failedSerial = job.serial;
		}
		busy = false;
	});
}
