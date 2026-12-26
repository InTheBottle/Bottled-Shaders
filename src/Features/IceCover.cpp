#include "IceCover.h"

#include "Globals.h"
#include "I18n/I18n.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/TextureUploads.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Publication.h"
#include "SnowCover.h"
#include "SnowCover/IceBake.h"
#include "State.h"
#include "Utils/GameThread.h"
#include "Utils/GameWrites.h"
#include "Utils/UI.h"

#include <DirectXTex.h>

#define I18N_KEY_PREFIX "feature.ice_cover."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	IceCover::Settings,
	Enabled,
	Rivers,
	ShoreDepth,
	RefreezeHours,
	Opacity)

namespace
{
	constexpr float FreezeSnowAmount = 0.5f;
	// border ice reaches out over water up to the shore depth by midwinter, fast reaches keep a thin rim (IceCover.hlsli)
	constexpr float MinShoreDepth = 16.0f;
	constexpr float MaxShoreDepth = 512.0f;
	constexpr float FastShelf = 0.35f;
	// placed water is traced four times finer than the land, matches WaterScale in IceCover.hlsli
	constexpr uint32_t WaterScale = 4;
	constexpr float LandSpacing = 128.0f;
	constexpr float WaterSpacing = LandSpacing / WaterScale;
	constexpr float NoLand = -1.0e6f;
	// falling sheets cover no ground
	constexpr float MinWaterArea = 1.0f;
	constexpr uint32_t QuadVertices = 16;
	constexpr uint32_t QuadRow = QuadVertices + 1;
	constexpr uint32_t QuadHeights = QuadRow * QuadRow;
	// blocks built a frame, a grid that just loaded takes a few
	constexpr uint32_t MaxCellBuilds = 32;
	constexpr const char* ClientId = "cs.ice-cover";
	constexpr std::int32_t PassOrder = 300;
	// as in IceCover.hlsli
	constexpr float OpenFraction = 0.5f;
	constexpr float ShelfJitter = 0.7f;
	constexpr float ShardBreakup = 0.25f;
	constexpr float ShoreNoiseTile = 2048.0f;
	constexpr float ShardTileSize = 256.0f;
	constexpr float MinShardThreshold = 1.0f - (1.0f - 0.15f) / 3.0f;
	constexpr float MaxShardThreshold = 1.0f - (1.0f - 0.55f) / 3.0f;

	enum Target : uint32_t
	{
		kPlacedWater,
		kLandVertices,
		kBreakMap,
		kDetail
	};
	constexpr float SeaHeightTolerance = 1.0f;
	constexpr float LakeLevelTolerance = 1.0f;
	constexpr float FlatBoundHeight = 10.0f;
	constexpr float ActorMinRadius = 48.0f;
	constexpr float ActorSurfaceReach = 8.0f;
	constexpr float FireMinRadius = 128.0f;
	constexpr float BreakReach = 4096.0f;
	constexpr float MinRefreezeHours = 1.0f;
	constexpr float MaxRefreezeHours = 48.0f;
	constexpr float MinOpacity = 0.1f;
	constexpr float CrackCellSize = 64.0f;
	constexpr float RecrackFraction = 0.5f;
	constexpr uint32_t MaxCracksPerFrame = 4;
	constexpr uint32_t LakeCrackCooldown = 3000;
	constexpr float CrackSpread = 3.0f;
	// under MinShardThreshold in IceCover.hlsli, so a walker cracks the ice and never opens a hole
	constexpr float WalkerCrack = 0.7f;
	constexpr float FireBreak = 1.0f;
	constexpr float ThinIceBreak = 1.0f;
	// actors this far over the ice still get probed, so a jump lands back on it
	constexpr float FootingReach = 256.0f;
	// a probe stands for its actor until they move this far from it, past that it is too old
	constexpr float FootingDrift = 64.0f;
	// seconds of running the drift allows for
	constexpr float MaxFootingAge = 0.25f;
	// the floor top sits on the lip IceCover.hlsli draws above the waterline (Freeboard)
	constexpr float Freeboard = 0.6f;
	constexpr float FloorHalfDepth = 8.0f;
	// a walker this far under the sheet steps up onto it, deeper is wading under the ice
	constexpr float FloorStep = 16.0f;
	constexpr uint8_t KeyframedMotion = 4;           // hkpMotion::MotionType
	constexpr size_t BoxShapeSize = 0x28;            // bhkBoxShape
	constexpr RE::FormID LakeCrackSound = 0x011B9A;  // AMBrIceLakeCrackingSD, Dawnguard.esm
	constexpr RE::FormID CrumbleSound = 0x03DDBC;    // AMBrDungeonIceCrumbleSD
	constexpr const char* CrackPath = "textures\\dlc01\\landscape\\icelakesnowcracks.dds";
	constexpr std::array<std::array<const char*, 3>, 3> IceTextureSets{ {
		{ "textures\\pbr\\dlc01\\landscape\\icelakesurface.dds", "textures\\pbr\\dlc01\\landscape\\icelakesurface_n.dds", "textures\\pbr\\dlc01\\landscape\\icelakesurface_rmaos.dds" },
		{ "textures\\dlc01\\landscape\\icelakesurface.dds", "textures\\dlc01\\landscape\\icelakesurface_n.dds", "textures\\dlc01\\landscape\\icelakesurface_m.dds" },
		{ "textures\\dlc01\\landscape\\icelakesurface.dds", "textures\\dlc01\\landscape\\icelakesurface_n.dds", nullptr },
	} };
	constexpr std::array IceTextureSetNames{ "PBR", "Complex Material", "vanilla" };

	bool IsFire(RE::MagicItem* a_magic)
	{
		if (!a_magic) {
			return false;
		}
		for (const auto effect : a_magic->effects) {
			const auto base = effect ? effect->baseEffect : nullptr;
			if (base && base->IsHostile() && base->data.resistVariable == RE::ActorValue::kResistFire) {
				return true;
			}
		}
		return false;
	}

	float BoundDistanceSq(float a_minX, float a_minY, float a_maxX, float a_maxY, const RE::NiPoint3& a_eye)
	{
		const float dx = std::max({ a_minX - a_eye.x, 0.0f, a_eye.x - a_maxX });
		const float dy = std::max({ a_minY - a_eye.y, 0.0f, a_eye.y - a_maxY });
		return dx * dx + dy * dy;
	}

	// every vertex is stored above a base height, LoadedLandData::unk49C0, as TES::GetLandHeight (13198/13344) reads it
	float LandBase(const RE::TESObjectLAND& a_land)
	{
		return std::bit_cast<float>(static_cast<uint32_t>(a_land.loadedData->unk49C0));
	}

	// a grid cell's land by the rule TES::GetLandHeight (13198/13344) reads heights with, built through attached, so the cells kept loaded through an interior count before they attach again
	constexpr uint8_t BuiltCellState = 3;  // TESObjectCELL::CellState::kBuilding3D

	const RE::TESObjectLAND* GetGridLand(const Util::ExteriorGrid& a_grid, uint32_t a_x, uint32_t a_y)
	{
		const RE::NiPoint3 center{ (static_cast<float>(a_grid.originX + static_cast<int32_t>(a_x)) + 0.5f) * Util::ExteriorCellSize, (static_cast<float>(a_grid.originY + static_cast<int32_t>(a_y)) + 0.5f) * Util::ExteriorCellSize, 0.0f };
		const auto* cell = CS_ENGINE_READ(TES, CapturePoint, globals::game::tes->GetCell(center));
		if (!cell || cell->cellState.underlying() < BuiltCellState || !cell->IsExteriorCell() || !cell->GetRuntimeData().worldSpace) {
			return nullptr;
		}
		const auto* land = cell->GetRuntimeData().cellLand;
		if (!land || !land->loadedData) {
			return nullptr;
		}
		return land;
	}

	std::unique_ptr<GraphResources::Texture2D> MakeTexture(uint32_t a_size, uint32_t a_slices, uint32_t a_mips, DXGI_FORMAT a_format, std::string_view a_id)
	{
		const D3D11_TEXTURE2D_DESC desc{ .Width = a_size, .Height = a_size, .MipLevels = a_mips, .ArraySize = a_slices, .Format = a_format, .SampleDesc = { .Count = 1 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE };
		auto texture = std::make_unique<GraphResources::Texture2D>(desc, std::string(a_id), GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .array = a_slices > 1 });
		texture->UploadZeros();
		PublishedResources::Publish(*texture);
		return texture;
	}

	std::vector<uint8_t> ReadFile(const char* a_path)
	{
		RE::BSResourceNiBinaryStream stream(a_path);
		if (!stream.good()) {
			return {};
		}
		std::vector<uint8_t> bytes(stream.stream->totalSize);
		if (!stream.read(bytes.data(), static_cast<uint32_t>(bytes.size()))) {
			return {};
		}
		return bytes;
	}

	constexpr int32_t FloorToInt(float a_value) { return static_cast<int32_t>(std::floor(a_value)); }

	// read the way TES::GetLandHeight does (13198/13344), four quads of 17 by 17 heights above a base, the base last
	float LandHeight(const auto& a_heights, uint32_t a_column, uint32_t a_row)
	{
		const uint32_t quadX = std::min(a_column / QuadVertices, 1u);
		const uint32_t quadY = std::min(a_row / QuadVertices, 1u);
		return a_heights.back() + a_heights[(quadX + quadY * 2) * QuadHeights + (a_row - quadY * QuadVertices) * QuadRow + a_column - quadX * QuadVertices];
	}

	// slope across a land vertex from its neighbours, one sided where the next cell is not loaded
	float Gradient(float a_before, float a_here, float a_after)
	{
		if (a_before != NoLand && a_after != NoLand) {
			return (a_after - a_before) / (2.0f * LandSpacing);
		}
		if (a_after != NoLand) {
			return (a_after - a_here) / LandSpacing;
		}
		if (a_before != NoLand) {
			return (a_here - a_before) / LandSpacing;
		}
		return 0.0f;
	}

	// bhkRigidBodyCinfo, its hkpRigidBodyCinfo starts at 0x30 and the body ctor copies the filter and shape into it
	struct alignas(16) RigidBodyCinfo
	{
		uint32_t collisionFilterInfo;   // 00
		uint32_t pad04;                 // 04
		RE::hkReferencedObject* shape;  // 08
		std::byte unk10[0x40];          // 10
		RE::hkVector4 position;         // 50
		std::byte unk60[0x9C];          // 60
		uint8_t motionType;             // FC
		std::byte unkFD[0x13];          // FD
	};
	static_assert(offsetof(RigidBodyCinfo, position) == 0x50);
	static_assert(offsetof(RigidBodyCinfo, motionType) == 0xFC);
	static_assert(sizeof(RigidBodyCinfo) == 0x110);

	RE::bhkShape* CreateBoxShape(const RE::hkVector4& a_halfExtents)
	{
		static REL::Relocation<RE::bhkShape*(RE::bhkShape*, const RE::hkVector4&)> ctor{ RELOCATION_ID(19455, 19879) };  // bhkBoxShape::bhkBoxShape
		auto* shape = static_cast<RE::bhkShape*>(RE::malloc(BoxShapeSize));
		if (!shape) {
			return nullptr;
		}
		return ctor(shape, a_halfExtents);
	}

	// keyframed, so moving it under a walker each frame stays cheap
	RE::bhkRigidBody* CreateFloorBody(RE::bhkShape& a_shape, const RE::hkVector4& a_position)
	{
		static REL::Relocation<RigidBodyCinfo*(RigidBodyCinfo*)> cinfoCtor{ RELOCATION_ID(76222, 78042) };                      // bhkRigidBodyCinfo::bhkRigidBodyCinfo
		static REL::Relocation<RE::bhkRigidBody*(RE::bhkRigidBody*, RigidBodyCinfo*)> bodyCtor{ RELOCATION_ID(19457, 19880) };  // bhkRigidBody::bhkRigidBody
		RigidBodyCinfo cinfo;
		cinfoCtor(&cinfo);
		cinfo.collisionFilterInfo = static_cast<uint32_t>(RE::COL_LAYER::kStatic);
		cinfo.shape = a_shape.referencedObject.get();
		cinfo.position = a_position;
		cinfo.motionType = KeyframedMotion;
		auto* body = static_cast<RE::bhkRigidBody*>(RE::malloc(sizeof(RE::bhkRigidBody)));
		if (!body) {
			return nullptr;
		}
		return bodyCtor(body, &cinfo);
	}

	void PlayAt(RE::BGSSoundDescriptorForm* a_descriptor, const RE::NiPoint3& a_position)
	{
		auto* audio = RE::BSAudioManager::GetSingleton();
		if (!a_descriptor || !audio) {
			return;
		}
		// clib passes NiPoint3 by pointer, the engine reads x y z from xmm1-3
		static REL::Relocation<bool(RE::BSSoundHandle*, float, float, float)> setPosition{ RELOCATION_ID(66370, 67631) };  // BSSoundHandle::SetPosition
		RE::BSSoundHandle handle;
		if (audio->GetSoundHandle(handle, a_descriptor, 0x10)) {  // game-write: runs in PlayCrack's GameThread::Write
			setPosition(&handle, a_position.x, a_position.y, a_position.z);
			handle.Play();
		}
	}

	// the whole sheet booms on a fresh break, wading on through it only crumbles
	void PlayCrack(RE::NiPoint3 a_position, bool a_lakeCrack)
	{
		if (!a_lakeCrack) {
			PlayAt(RE::TESForm::LookupByID<RE::BGSSoundDescriptorForm>(CrumbleSound), a_position);
			return;
		}
		auto* dataHandler = CS_ENGINE_READ(Data, Other, RE::TESDataHandler::GetSingleton());
		if (!dataHandler) {
			return;
		}
		PlayAt(dataHandler->LookupForm<RE::BGSSoundDescriptorForm>(LakeCrackSound, "Dawnguard.esm"), a_position);
	}
}

struct IceCover::Hooks
{
	template <class T>
	struct Projectile_AddImpact
	{
		static RE::Projectile::ImpactData* thunk(RE::Projectile* a_projectile, RE::TESObjectREFR* a_ref, const RE::NiPoint3& a_position, const RE::NiPoint3& a_velocity, RE::hkpCollidable* a_collidable, int32_t a_arg6, uint32_t a_arg7)
		{
			auto& singleton = globals::features::snowCover.ice;
			if (a_projectile && singleton.gathering.load(std::memory_order_relaxed)) {
				const auto& data = a_projectile->GetProjectileRuntimeData();
				// a blast also goes off where it lands, often the bed under deep water, so its flight is queued too
				if (IsFire(data.spell)) {
					singleton.QueueFire(a_position, a_velocity, data.explosion ? std::max(FireMinRadius, data.explosion->data.radius) : FireMinRadius);
				}
			}
			return func(a_projectile, a_ref, a_position, a_velocity, a_collidable, a_arg6, a_arg7);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct Explosion_Initialize
	{
		static void thunk(RE::Explosion* a_explosion)
		{
			func(a_explosion);
			auto& singleton = globals::features::snowCover.ice;
			if (!a_explosion || !singleton.gathering.load(std::memory_order_relaxed)) {
				return;
			}
			const auto object = a_explosion->GetBaseObject();
			const auto base = object ? object->As<RE::BGSExplosion>() : nullptr;
			if (!base) {
				return;
			}
			const auto& data = a_explosion->GetExplosionRuntimeData();
			RE::MagicItem* magic = data.magicCaster ? data.magicCaster->currentSpell : nullptr;
			if (!IsFire(magic) && !IsFire(base->formEnchanting)) {
				return;
			}
			const float radius = data.radius > 0.0f ? data.radius : base->data.radius;
			singleton.QueueFire(a_explosion->GetPosition(), RE::NiPoint3(), std::max(FireMinRadius, radius));
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	static void Install()
	{
		stl::write_vfunc<0xBD, Projectile_AddImpact<RE::MissileProjectile>>(RE::VTABLE_MissileProjectile[0]);
		stl::write_vfunc<0xBD, Projectile_AddImpact<RE::BeamProjectile>>(RE::VTABLE_BeamProjectile[0]);
		stl::write_vfunc<0xBD, Projectile_AddImpact<RE::FlameProjectile>>(RE::VTABLE_FlameProjectile[0]);
		stl::write_vfunc<0xBD, Projectile_AddImpact<RE::ConeProjectile>>(RE::VTABLE_ConeProjectile[0]);
		stl::write_vfunc<0xBD, Projectile_AddImpact<RE::GrenadeProjectile>>(RE::VTABLE_GrenadeProjectile[0]);
		stl::write_vfunc<0xA2, Explosion_Initialize>(RE::VTABLE_Explosion[0]);
		logger::info("[IceCover] Installed hooks");
	}
};

void IceCover::PostPostLoad()
{
	Hooks::Install();
	const auto end = [] { globals::features::snowCover.LeaveWorld(); };
	Snapshot::Holders::Register({ .name = "IceCover.Water", .bound = Snapshot::Holders::Bound::World, .side = Snapshot::Holders::Side::Game,
		.count = [] {
			const auto& ice = globals::features::snowCover.ice;
			return Snapshot::Holders::Count{ .items = ice.landMeshes.size() + ice.waterMeshes.size() };
		},
		.holds = "a placed water shape the land map traces",
		.end = end });
	Snapshot::Holders::Register({ .name = "IceCover.Floors", .bound = Snapshot::Holders::Bound::World, .side = Snapshot::Holders::Side::Game,
		.count = [] { return Snapshot::Holders::Count{ .items = globals::features::snowCover.ice.floors.size() }; },
		.holds = "a Havok box under an actor on the ice: its shape and body",
		.end = end });
}

void IceCover::DataLoaded()
{
	if (uploads && !bakeThread.joinable()) {
		bakeThread = std::jthread([this] { BakeDetail(); });
	}
}

void IceCover::SetupResources()
{
	static_assert(LAND_CELL_VERTICES * WaterScale == LAND_BLOCK_TEXELS && LAND_CELL_HEIGHTS == 4 * QuadHeights + 1);
	static_assert((BREAK_MAP_SIZE / BREAK_TILE_SIZE) * (BREAK_MAP_SIZE / BREAK_TILE_SIZE) == 64);
	const auto* grids = CS_ENGINE_READ(Ini, Other, RE::GetINISetting("uGridsToLoad:General"));
	maxGridWidth = std::clamp(grids ? grids->data.u : 5u, 5u, 16u);
	const uint32_t landSize = maxGridWidth * LAND_CELL_VERTICES;
	graphTextures.clear();
	graphTextures.push_back(MakeTexture(landSize * WaterScale, 1, 1, DXGI_FORMAT_R32_FLOAT, PLACED_WATER_ID));
	graphTextures.push_back(MakeTexture(landSize, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, LAND_VERTICES_ID));
	graphTextures.push_back(MakeTexture(BREAK_MAP_SIZE, 1, 1, DXGI_FORMAT_R32_UINT, BREAK_MAP_ID));
	graphTextures.push_back(MakeTexture(IceBake::SIZE, IceBake::SLICES, std::bit_width(IceBake::SIZE), IceBake::FORMAT, DETAIL_ID));

	std::vector<std::shared_ptr<org::Resource>> targets;
	for (const auto& texture : graphTextures) {
		targets.push_back(texture->Graph());
	}
	uploads = RenderGraph::TextureUploads::Create("Ice Cover", targets);
	client = RenderGraph::Frame::DeclareClient<bool>(
		ClientId, {}, [](const RenderGraph::Frame::Inputs&) -> std::optional<bool> { return true; },
		[this](const bool&, FrameAnchors::ClientDesc& a_client) {
			a_client.id = ClientId;
			a_client.passes.push_back(uploads->Pass("cs.ice-cover.upload", FrameAnchors::Anchor::EarlyPrepass, PassOrder));
			a_client.registerResources = [this](org::RenderGraph& a_graph) {
				for (const auto& texture : graphTextures) {
					texture->Register(a_graph);
				}
			};
			a_client.commit = [held = uploads](const FrameAnchors::Point&) { held->Commit(); };
			a_client.executed = [held = uploads](const FrameAnchors::Point&) { held->Executed(); };
			a_client.active = [held = uploads] { return held->Pending(); };
			return true;
		});
}

void IceCover::BakeDetail()
{
	IceBake::Source source;
	source.files[0] = ReadFile(CrackPath);
	if (source.files[0].empty()) {
		logger::error("[IceCover] Could not load {}", CrackPath);
		return;
	}
	for (uint32_t set = 0; set < IceTextureSets.size(); ++set) {
		const auto& paths = IceTextureSets[set];
		if (!std::ranges::all_of(paths, [](const char* a_path) { return !a_path || RE::BSResourceNiBinaryStream(a_path).good(); })) {
			continue;
		}
		for (size_t i = 0; i < paths.size(); ++i) {
			source.files[i + 1] = paths[i] ? ReadFile(paths[i]) : std::vector<uint8_t>();
		}
		source.material = static_cast<IceBake::Material>(set);
		DirectX::ScratchImage detail;
		auto baked = IceBake::Bake(source, detail);
		if (!baked) {
			logger::warn("[IceCover] Could not read the {} ice textures", IceTextureSetNames[set]);
			continue;
		}
		const auto& metadata = detail.GetMetadata();
		for (uint32_t slice = 0; slice < metadata.arraySize; ++slice) {
			for (uint32_t mip = 0; mip < metadata.mipLevels; ++mip) {
				const auto* image = detail.GetImage(mip, slice, 0);
				uploads->Queue({ .target = kDetail, .mip = mip, .slice = slice, .width = static_cast<uint32_t>(image->width), .height = static_cast<uint32_t>(image->height) }, image->pixels, static_cast<uint32_t>(image->rowPitch), 8);
			}
		}
		tile.store(std::move(baked));
		logger::info("[IceCover] Using {} ice textures", IceTextureSetNames[set]);
		return;
	}
	logger::error("[IceCover] Found no ice textures, water stays open");
}

void IceCover::GameLoaded()
{
	clearBreakMap = true;
	ClearFootings();
}

void IceCover::QueueFire(const RE::NiPoint3& a_position, const RE::NiPoint3& a_velocity, float a_radius)
{
	std::scoped_lock lock(fireLock);
	if (fires.size() < MAX_FIRES) {
		fires.push_back({ a_position, a_velocity, a_radius });
	}
}

void IceCover::Stop()
{
	gathering.store(false, std::memory_order_relaxed);
	DrainFires();
	ClearFootings();
}

void IceCover::ClearFootings()
{
	{
		std::unique_lock lock(heldLock);
		held.clear();
	}
	QueueFloors();
}

void IceCover::QueueFloors()
{
	if (!hasFloors.load(std::memory_order_relaxed)) {
		std::shared_lock lock(heldLock);
		if (held.empty()) {
			return;
		}
	}
	if (floorQueued.exchange(true, std::memory_order_relaxed)) {
		return;
	}
	GameThread::Write(GameWrite::kIceFloors, [this] { UpdateFloors(); });
}

// havok bodies only change on the main thread, outside the physics step
void IceCover::UpdateFloors()
{
	floorQueued.store(false, std::memory_order_relaxed);
	std::unordered_map<RE::FormID, Footing> standing;
	{
		std::shared_lock lock(heldLock);
		for (const auto& [id, footing] : held) {
			if (footing.solid) {
				standing.emplace(id, footing);
			}
		}
	}
	std::vector<RE::FormID> gone;
	for (const auto& [id, floor] : floors) {
		if (!standing.contains(id)) {
			gone.push_back(id);
		}
	}
	for (const auto id : gone) {
		RemoveFloor(id);
	}
	const float scale = RE::bhkWorld::GetWorldScale();
	for (const auto& [id, footing] : standing) {
		auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);
		auto* cell = actor ? actor->GetParentCell() : nullptr;
		auto* world = cell ? cell->GetbhkWorld() : nullptr;
		// whoever broke through stays in the water
		if (!world || !actor->Is3DLoaded() || actor->AsActorState()->IsSwimming()) {
			RemoveFloor(id);
			continue;
		}
		const auto position = actor->GetPosition();
		const float dx = position.x - footing.x;
		const float dy = position.y - footing.y;
		// a runner gets the ground it covered while the read back was on its way
		RE::NiPoint3 velocity;
		actor->GetLinearVelocity(velocity);
		const float age = std::min(static_cast<float>(RE::GetDurationOfApplicationRunTime() - footing.time) / 1000.0f, MaxFootingAge);
		const float drift = FootingDrift + std::sqrt(velocity.x * velocity.x + velocity.y * velocity.y) * age;
		if (dx * dx + dy * dy > drift * drift || position.z < footing.height - FloorStep) {
			RemoveFloor(id);
			continue;
		}
		RE::hkVector4 center(position.x * scale, position.y * scale, (footing.height + Freeboard - FloorHalfDepth) * scale, 0.0f);
		auto& floor = floors[id];
		if (!floor.body) {
			const auto boundMin = actor->GetBoundMin();
			const auto boundMax = actor->GetBoundMax();
			const float halfWidth = std::max(ActorMinRadius, std::max(boundMax.x - boundMin.x, boundMax.y - boundMin.y));
			const RE::hkVector4 halfExtents(halfWidth * scale, halfWidth * scale, FloorHalfDepth * scale, 0.0f);
			floor.shape.reset(CreateBoxShape(halfExtents));
			if (!floor.shape) {
				floors.erase(id);
				continue;
			}
			floor.shape->materialID = RE::MATERIAL_ID::kIce;
			floor.body.reset(CreateFloorBody(*floor.shape, center));
			if (!floor.body) {
				floors.erase(id);
				continue;
			}
		}
		floor.body->SetPosition(center);
		const auto* current = floor.body->GetWorld1();
		if (current == world->GetWorld1()) {
			continue;
		}
		if (current) {
			floor.body->RemoveFromCurrentWorld();
		}
		floor.body->MoveToWorld(world);
	}
	hasFloors.store(!floors.empty(), std::memory_order_relaxed);
}

void IceCover::LeaveWorld()
{
	{
		std::unique_lock lock(heldLock);
		held.clear();
	}
	UpdateFloors();
	ResetLand(nullptr);
	waterMeshes.clear();
}

void IceCover::RemoveFloor(RE::FormID a_actor)
{
	const auto it = floors.find(a_actor);
	if (it == floors.end()) {
		return;
	}
	if (it->second.body && it->second.body->GetWorld1()) {
		it->second.body->RemoveFromCurrentWorld();
	}
	floors.erase(it);
}

IceCover::PerFrame IceCover::GetCommonBufferData() const
{
	const auto* block = globals::features::snowCover.loaded ? Snapshot::CurrentBlock<SnowCover::Block>() : nullptr;
	if (!block || !block->active || globals::state->isLoadingMenuOpen) {
		return {};
	}
	return block->ice;
}

void IceCover::PruneCells(const RE::Calendar& a_calendar)
{
	const float hour = std::floor(a_calendar.GetHoursPassed());
	if (hour == lastHour) {
		return;
	}
	lastHour = hour;
	const float hours = a_calendar.GetHoursPassed();
	for (auto it = brokenCells.begin(); it != brokenCells.end();) {
		if (hours - it->second > settings.RefreezeHours) {
			it = brokenCells.erase(it);
		} else {
			++it;
		}
	}
}

const IceCover::PerFrame& IceCover::UpdateFrame()
{
	perFrame.LakeCount = 0;
	lakes.clear();
	stamps.clear();
	footings.clear();
	cracksThisFrame = 0;
	if (clearBreakMap) {
		brokenCells.clear();
	}
	// no ice indoors, the land map is built again on the way back
	if (Util::IsInterior()) {
		perFrame.FarIce = false;
		perFrame.SeaHeight = -RE::NI_INFINITY;
		perFrame.LandSize = 0;
		lastHour = -1.0f;
		landGrid = {};
		landMeshes.clear();
		Stop();
		return perFrame;
	}
	const auto* calendar = CS_ENGINE_READ(Calendar, CapturePoint, globals::game::calendar);
	auto* waterSystem = CS_ENGINE_READ(Water, CapturePoint, RE::TESWaterSystem::GetSingleton());
	auto* player = CS_ENGINE_READ(Player, CapturePoint, globals::game::player);
	const bool outside = calendar && waterSystem && player && !Util::IsInterior();
	// the season comes from snow cover: a lake freezes once its ice snow line covers it
	const bool active = (settings.Enabled || settings.Rivers) && outside && tile.load();
	peakWinter = globals::features::snowCover.IsPeakWinter();
	// water past the loaded cells is not in the water system, the shader freezes it from the same snow line (IceCover.hlsli)
	perFrame.FarIce = active && settings.Enabled && globals::features::snowCover.SeasonalSnowAt(player->GetPosition()).has_value();
	perFrame.IceAltitude = globals::features::snowCover.IceAltitude();
	perFrame.SeaHeight = active && waterSystem->worldSpace ? waterSystem->worldSpace->GetDefaultWaterHeight() : -RE::NI_INFINITY;
	perFrame.Opacity = settings.Opacity;
	if (active) {
		PruneCells(*calendar);
	} else {
		lastHour = -1.0f;
	}
	if (!outside) {
		perFrame.LandSize = 0;
		landGrid = {};
		landMeshes.clear();
	} else {
		// the map follows the player, the render camera jumps around while menus draw
		auto* worldSpace = player->GetWorldspace();
		if (active && worldSpace != lastWorldSpace) {
			lastWorldSpace = worldSpace;
			clearBreakMap = true;
			brokenCells.clear();
		}
		const auto anchor = player->GetPosition();
		// placed water is gathered even when nothing freezes, snow fades under it
		GatherLakes(*waterSystem, anchor, active);
		UpdateLand();
		if (!lakes.empty()) {
			perFrame.Origin[0] = static_cast<int32_t>(std::floor(anchor.x / BREAK_TEXEL_SIZE)) - BREAK_MAP_SIZE / 2;
			perFrame.Origin[1] = static_cast<int32_t>(std::floor(anchor.y / BREAK_TEXEL_SIZE)) - BREAK_MAP_SIZE / 2;
			GatherActors(anchor);
		}
	}
	DrainFires();
	gathering.store(!lakes.empty(), std::memory_order_relaxed);
	if (lakes.empty()) {
		ClearFootings();
		return perFrame;
	}
	perFrame.LakeCount = static_cast<uint>(lakes.size());
	perFrame.Hours = calendar->GetHoursPassed();
	perFrame.RefreezeHours = settings.RefreezeHours;
	for (uint32_t i = 0; i < lakes.size(); ++i) {
		perFrame.LakeBounds[i] = lakes[i].bounds;
		(&perFrame.LakeHeights[i / 4].x)[i % 4] = lakes[i].height;
		(&perFrame.LakeShelves[i / 4].x)[i % 4] = lakes[i].shelf;
		(&perFrame.LakeLevels[i / 4].x)[i % 4] = lakes[i].level;
	}
	UpdateBreakMap();
	HoldFootings();
	return perFrame;
}

// terrain heights and placed water of the loaded cells, one block of the maps to a cell
void IceCover::UpdateLand()
{
	const auto grid = Util::GetExteriorGrid();
	if (!grid || grid->width > maxGridWidth) {
		perFrame.LandSize = 0;
		landGrid = {};
		landMeshes.clear();
		return;
	}
	auto* worldSpace = CS_ENGINE_READ(TES, CapturePoint, globals::game::tes->GetRuntimeData2().worldSpace);
	const bool reset = grid->width != landGrid.width || worldSpace != landWorldSpace;
	const bool moved = grid->originX != landGrid.originX || grid->originY != landGrid.originY;
	const bool dirty = landDirty.exchange(false, std::memory_order_relaxed);
	landGrid = *grid;
	if (reset) {
		ResetLand(worldSpace);
	}
	if (reset || moved) {
		AssignSlots();
	}
	perFrame.LandOrigin[0] = grid->originX * static_cast<int32_t>(LAND_CELL_VERTICES);
	perFrame.LandOrigin[1] = grid->originY * static_cast<int32_t>(LAND_CELL_VERTICES);
	perFrame.LandSize = grid->width * LAND_CELL_VERTICES;
	UpdateLandMeshes();
	if (reset || moved || dirty) {
		CheckLandCells();
	}
	BuildCells();
}

// a new worldspace or grid size, or the first frame back outside, every block is built again
void IceCover::ResetLand(RE::TESWorldSpace* a_worldSpace)
{
	landWorldSpace = a_worldSpace;
	const size_t count = static_cast<size_t>(landGrid.width) * landGrid.width;
	slotCells.assign(count, { std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::min() });
	landCells.assign(count, nullptr);
	dirtyCells.assign(count, 0);
	cellHeights.resize(count);
	landMeshes.clear();
	std::ranges::fill(perFrame.ValidBlocks, 0u);
}

// the map wraps around the world, a cell keeps its block while the grid moves and only the cells coming in need one
void IceCover::AssignSlots()
{
	for (uint32_t y = 0; y < landGrid.width; ++y) {
		for (uint32_t x = 0; x < landGrid.width; ++x) {
			const std::array cell{ landGrid.originX + static_cast<int32_t>(x), landGrid.originY + static_cast<int32_t>(y) };
			const uint32_t slot = LandSlot(cell[0], cell[1]);
			if (slotCells[slot] == cell) {
				continue;
			}
			slotCells[slot] = cell;
			landCells[slot] = nullptr;
			dirtyCells[slot] = 1;
			perFrame.ValidBlocks[slot / 32] &= ~(1u << (slot % 32));
			cellsDirty = true;
		}
	}
}

// placed water that came, went or moved marks the cells under it
void IceCover::UpdateLandMeshes()
{
	std::vector<LandMesh> meshes;
	meshes.reserve(waterMeshes.size());
	for (const auto& mesh : waterMeshes) {
		if (!mesh.shape) {
			continue;
		}
		const auto& bound = mesh.shape->worldBound;
		const float4 bounds(bound.center.x - bound.radius, bound.center.y - bound.radius, bound.center.x + bound.radius, bound.center.y + bound.radius);
		const auto known = std::ranges::find(landMeshes, mesh.shape, &LandMesh::shape);
		if (known != landMeshes.end()) {
			if (known->world != mesh.shape->world) {
				MarkCellsUnder(known->bounds);
				MarkCellsUnder(bounds);
				known->bounds = bounds;
				known->world = mesh.shape->world;
			}
			meshes.push_back(std::move(*known));
			continue;
		}
		LandMesh added{ mesh.shape, bounds, mesh.shape->world };
		for (size_t i = mesh.firstBox; i < mesh.firstBox + mesh.boxCount; ++i) {
			added.boxes.push_back(waterBoxes[i]);
		}
		MarkCellsUnder(added.bounds);
		meshes.push_back(std::move(added));
	}
	for (const auto& mesh : landMeshes) {
		if (mesh.shape) {
			MarkCellsUnder(mesh.bounds);
		}
	}
	landMeshes = std::move(meshes);
}

// a cell whose land loaded, unloaded or changed since it was last read
void IceCover::CheckLandCells()
{
	for (uint32_t y = 0; y < landGrid.width; ++y) {
		for (uint32_t x = 0; x < landGrid.width; ++x) {
			const auto* land = GetGridLand(landGrid, x, y);
			const void* data = land ? land->loadedData : nullptr;
			const int32_t cellX = landGrid.originX + static_cast<int32_t>(x);
			const int32_t cellY = landGrid.originY + static_cast<int32_t>(y);
			auto& known = landCells[LandSlot(cellX, cellY)];
			if (known == data) {
				continue;
			}
			known = data;
			if (land) {
				auto& heights = cellHeights[LandSlot(cellX, cellY)];
				static_assert(sizeof(land->loadedData->heights) + sizeof(float) == sizeof(CellHeights));
				std::memcpy(heights.data(), land->loadedData->heights, sizeof(land->loadedData->heights));
				heights.back() = LandBase(*land);
			}
			MarkCellsAround(cellX, cellY);
		}
	}
}

uint32_t IceCover::LandSlot(int32_t a_x, int32_t a_y) const
{
	const auto width = static_cast<int32_t>(landGrid.width);
	return static_cast<uint32_t>(((a_y % width + width) % width) * width + (a_x % width + width) % width);
}

void IceCover::MarkCell(int32_t a_x, int32_t a_y)
{
	const auto width = static_cast<int32_t>(landGrid.width);
	const int32_t x = a_x - landGrid.originX;
	const int32_t y = a_y - landGrid.originY;
	if (x < 0 || y < 0 || x >= width || y >= width) {
		return;
	}
	dirtyCells[LandSlot(a_x, a_y)] = 1;
	cellsDirty = true;
}

// the cell's own block and the three whose ring reads its last row or column
void IceCover::MarkCellsAround(int32_t a_x, int32_t a_y)
{
	MarkCell(a_x, a_y);
	MarkCell(a_x + 1, a_y);
	MarkCell(a_x, a_y + 1);
	MarkCell(a_x + 1, a_y + 1);
}

void IceCover::MarkCellsUnder(const float4& a_bounds)
{
	const auto width = static_cast<int32_t>(landGrid.width);
	const int32_t minX = std::max(static_cast<int32_t>(std::floor(a_bounds.x / Util::ExteriorCellSize)), landGrid.originX);
	const int32_t minY = std::max(static_cast<int32_t>(std::floor(a_bounds.y / Util::ExteriorCellSize)), landGrid.originY);
	const int32_t maxX = std::min(static_cast<int32_t>(std::floor(a_bounds.z / Util::ExteriorCellSize)), landGrid.originX + width - 1);
	const int32_t maxY = std::min(static_cast<int32_t>(std::floor(a_bounds.w / Util::ExteriorCellSize)), landGrid.originY + width - 1);
	for (int32_t y = minY; y <= maxY; ++y) {
		for (int32_t x = minX; x <= maxX; ++x) {
			MarkCell(x, y);
		}
	}
}

// every dirty cell with land gets its block, one without loses it
void IceCover::BuildCells()
{
	if (!cellsDirty) {
		return;
	}
	cellsDirty = false;
	uint32_t built = 0;
	for (uint32_t y = 0; y < landGrid.width; ++y) {
		for (uint32_t x = 0; x < landGrid.width; ++x) {
			const int32_t cellX = landGrid.originX + static_cast<int32_t>(x);
			const int32_t cellY = landGrid.originY + static_cast<int32_t>(y);
			const uint32_t slot = LandSlot(cellX, cellY);
			if (!dirtyCells[slot]) {
				continue;
			}
			if (!landCells[slot]) {
				dirtyCells[slot] = 0;
				perFrame.ValidBlocks[slot / 32] &= ~(1u << (slot % 32));
				continue;
			}
			if (built == MaxCellBuilds) {
				cellsDirty = true;
				continue;
			}
			++built;
			dirtyCells[slot] = 0;
			BuildCell(cellX, cellY);
			perFrame.ValidBlocks[slot / 32] |= 1u << (slot % 32);
		}
	}
}

// from one vertex before the cell to its far edge, the cells before it give their last column and row, NoLand where one is not loaded
float IceCover::RingHeight(int32_t a_cellX, int32_t a_cellY, int32_t a_column, int32_t a_row) const
{
	if (a_column < 0 && a_row < 0) {
		return NoLand;
	}
	if (a_column < 0) {
		--a_cellX;
		a_column += LAND_CELL_VERTICES;
	}
	if (a_row < 0) {
		--a_cellY;
		a_row += LAND_CELL_VERTICES;
	}
	if (a_cellX < landGrid.originX || a_cellY < landGrid.originY || !landCells[LandSlot(a_cellX, a_cellY)]) {
		return NoLand;
	}
	return LandHeight(cellHeights[LandSlot(a_cellX, a_cellY)], static_cast<uint32_t>(a_column), static_cast<uint32_t>(a_row));
}

// the engine draws a BSTriShape with BSGraphics::Renderer::DrawTriShape: 16 bit indices, three to a triangle, a vertex stride in the low nibble of the desc and the position first as floats
void IceCover::ReadMesh(LandMesh& a_mesh)
{
	if (a_mesh.read) {
		return;
	}
	a_mesh.read = true;
	auto& shape = *a_mesh.shape;
	const auto* data = shape.GetGeometryRuntimeData().rendererData;
	// a dynamic shape keeps its positions out of the vertex buffer
	if (shape.AsDynamicTriShape() || !data || !data->rawVertexData || !data->rawIndexData) {
		return;
	}
	const size_t stride = (std::bit_cast<uint64_t>(data->vertexDesc) & 0xF) * 4;
	const auto& counts = shape.GetTrishapeRuntimeData();
	if (stride < sizeof(RE::NiPoint3)) {
		return;
	}
	a_mesh.corners.reserve(static_cast<size_t>(counts.triangleCount) * 3);
	for (size_t triangle = 0; triangle < counts.triangleCount; ++triangle) {
		const auto* indices = data->rawIndexData + triangle * 3;
		if (indices[0] >= counts.vertexCount || indices[1] >= counts.vertexCount || indices[2] >= counts.vertexCount) {
			continue;
		}
		for (size_t i = 0; i < 3; ++i) {
			std::memcpy(&a_mesh.corners.emplace_back(), reinterpret_cast<const std::byte*>(data->rawVertexData) + indices[i] * stride, sizeof(RE::NiPoint3));
		}
	}
}

// a smooth slope per vertex, so the shore fade does not jump at every land triangle, and the lowest placed water above the bed at every water texel, so a pool under a higher reach keeps its own level
void IceCover::BuildCell(int32_t a_x, int32_t a_y)
{
	const uint32_t slot = LandSlot(a_x, a_y);
	const auto& heights = cellHeights[slot];
	std::vector<float4> vertices(LAND_CELL_VERTICES * LAND_CELL_VERTICES);
	for (int32_t y = 0; y < static_cast<int32_t>(LAND_CELL_VERTICES); ++y) {
		for (int32_t x = 0; x < static_cast<int32_t>(LAND_CELL_VERTICES); ++x) {
			const float height = RingHeight(a_x, a_y, x, y);
			vertices[y * LAND_CELL_VERTICES + x] = float4(height, Gradient(RingHeight(a_x, a_y, x - 1, y), height, RingHeight(a_x, a_y, x + 1, y)), Gradient(RingHeight(a_x, a_y, x, y - 1), height, RingHeight(a_x, a_y, x, y + 1)), 0.0f);
		}
	}

	constexpr int32_t BlockTexels = LAND_BLOCK_TEXELS;
	std::vector<float> water(LAND_BLOCK_TEXELS * LAND_BLOCK_TEXELS, RE::NI_INFINITY);
	const auto setWater = [&](int32_t x, int32_t y, float height) {
		auto& texel = water[static_cast<size_t>(y) * LAND_BLOCK_TEXELS + x];
		if (height >= texel) {
			return;
		}
		const uint32_t column = static_cast<uint32_t>(x) / WaterScale;
		const uint32_t row = static_cast<uint32_t>(y) / WaterScale;
		const float fx = static_cast<float>(x % WaterScale) / WaterScale;
		const float fy = static_cast<float>(y % WaterScale) / WaterScale;
		const float land = std::lerp(std::lerp(LandHeight(heights, column, row), LandHeight(heights, column + 1, row), fx), std::lerp(LandHeight(heights, column, row + 1), LandHeight(heights, column + 1, row + 1), fx), fy);
		if (height >= land) {
			texel = height;
		}
	};
	const int32_t originX = a_x * BlockTexels;
	const int32_t originY = a_y * BlockTexels;
	const float minX = static_cast<float>(a_x) * Util::ExteriorCellSize;
	const float minY = static_cast<float>(a_y) * Util::ExteriorCellSize;
	for (auto& mesh : landMeshes) {
		if (!mesh.shape || mesh.bounds.z < minX || mesh.bounds.x > minX + Util::ExteriorCellSize || mesh.bounds.w < minY || mesh.bounds.y > minY + Util::ExteriorCellSize) {
			continue;
		}
		ReadMesh(mesh);
		for (size_t i = 0; i + 2 < mesh.corners.size(); i += 3) {
			const auto a = mesh.world * mesh.corners[i];
			const auto b = mesh.world * mesh.corners[i + 1];
			const auto c = mesh.world * mesh.corners[i + 2];
			const float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
			if (std::abs(area) < MinWaterArea) {
				continue;
			}
			const int32_t firstX = std::max(static_cast<int32_t>(std::ceil(std::min({ a.x, b.x, c.x }) / WaterSpacing)) - originX, 0);
			const int32_t firstY = std::max(static_cast<int32_t>(std::ceil(std::min({ a.y, b.y, c.y }) / WaterSpacing)) - originY, 0);
			const int32_t lastX = std::min(FloorToInt(std::max({ a.x, b.x, c.x }) / WaterSpacing) - originX, BlockTexels - 1);
			const int32_t lastY = std::min(FloorToInt(std::max({ a.y, b.y, c.y }) / WaterSpacing) - originY, BlockTexels - 1);
			for (int32_t y = firstY; y <= lastY; ++y) {
				const float py = static_cast<float>(originY + y) * WaterSpacing;
				for (int32_t x = firstX; x <= lastX; ++x) {
					const float px = static_cast<float>(originX + x) * WaterSpacing;
					const float wa = ((c.x - b.x) * (py - b.y) - (c.y - b.y) * (px - b.x)) / area;
					const float wb = ((a.x - c.x) * (py - c.y) - (a.y - c.y) * (px - c.x)) / area;
					const float wc = 1.0f - wa - wb;
					if (wa >= 0.0f && wb >= 0.0f && wc >= 0.0f) {
						setWater(x, y, wa * a.z + wb * b.z + wc * c.z);
					}
				}
			}
		}
		if (!mesh.corners.empty()) {
			continue;
		}
		for (const auto& box : mesh.boxes) {
			const int32_t firstX = std::max(FloorToInt(box.bounds.x / WaterSpacing) - originX, 0);
			const int32_t firstY = std::max(FloorToInt(box.bounds.y / WaterSpacing) - originY, 0);
			const int32_t lastX = std::min(static_cast<int32_t>(std::ceil(box.bounds.z / WaterSpacing)) - originX, BlockTexels - 1);
			const int32_t lastY = std::min(static_cast<int32_t>(std::ceil(box.bounds.w / WaterSpacing)) - originY, BlockTexels - 1);
			for (int32_t y = firstY; y <= lastY; ++y) {
				for (int32_t x = firstX; x <= lastX; ++x) {
					setWater(x, y, box.height);
				}
			}
		}
	}
	for (auto& texel : water) {
		if (texel == RE::NI_INFINITY) {
			texel = NoLand;
		}
	}

	const uint32_t column = slot % landGrid.width;
	const uint32_t row = slot / landGrid.width;
	uploads->Queue({ .target = kPlacedWater, .x = column * LAND_BLOCK_TEXELS, .y = row * LAND_BLOCK_TEXELS, .width = LAND_BLOCK_TEXELS, .height = LAND_BLOCK_TEXELS }, water.data(), LAND_BLOCK_TEXELS * sizeof(float), sizeof(float));
	uploads->Queue({ .target = kLandVertices, .x = column * LAND_CELL_VERTICES, .y = row * LAND_CELL_VERTICES, .width = LAND_CELL_VERTICES, .height = LAND_CELL_VERTICES }, vertices.data(), LAND_CELL_VERTICES * sizeof(float4), sizeof(float4));
}

// a river only freezes along its banks, where the bed is shallower than the shelf
bool IceCover::IsOnIce(const Lake& a_lake, float a_x, float a_y, float a_shelfScale) const
{
	if (a_lake.shelf < 0.0f) {
		return true;
	}
	float land = 0.0f;
	auto* tes = CS_ENGINE_READ(TES, CapturePoint, globals::game::tes);
	if (!tes || !tes->GetLandHeight(RE::NiPoint3(a_x, a_y, a_lake.height), land)) {
		return false;
	}
	return a_lake.height - land <= a_lake.shelf * a_shelfScale;
}

void IceCover::GatherLakes(RE::TESWaterSystem& a_waterSystem, const RE::NiPoint3& a_eye, bool a_freeze)
{
	waterBoxes.clear();
	waterMeshes.clear();
	const auto* worldSpace = a_waterSystem.worldSpace;
	const float seaHeight = worldSpace ? worldSpace->GetDefaultWaterHeight() : -RE::NI_INFINITY;
	std::vector<bool> rivers;
	{
		RE::BSSpinLockGuard guard(a_waterSystem.lock);
		for (const auto& object : a_waterSystem.waterObjects) {
			if (!object || !object->shape || !object->waterType) {
				continue;
			}
			// flowmap water is a river, it only freezes along the banks
			const bool river = object->waterType->flags.any(RE::TESWaterForm::Flag::kEnableFlowmap);
			const auto& bound = object->shape->worldBound;
			if (std::abs(bound.center.z - seaHeight) < SeaHeightTolerance) {
				continue;
			}
			waterMeshes.push_back({ object->shape, waterBoxes.size(), 0 });
			if (object->multiBounds.empty()) {
				waterBoxes.push_back({ float4(bound.center.x - bound.radius, bound.center.y - bound.radius, bound.center.x + bound.radius, bound.center.y + bound.radius), bound.center.z });
				rivers.push_back(river);
				continue;
			}
			for (const auto& multiBound : object->multiBounds) {
				if (multiBound && multiBound->size.z <= FlatBoundHeight) {
					waterBoxes.push_back({ float4(multiBound->center.x - multiBound->size.x, multiBound->center.y - multiBound->size.y, multiBound->center.x + multiBound->size.x, multiBound->center.y + multiBound->size.y), multiBound->center.z, multiBound->size.z });
					rivers.push_back(river);
					waterMeshes.back().boxCount++;
				}
			}
		}
	}
	if (a_freeze) {
		// water at one level that touches is one lake
		std::vector<size_t> lakeOf(waterBoxes.size());
		for (size_t i = 0; i < waterBoxes.size(); ++i) {
			lakeOf[i] = i;
		}
		for (size_t i = 0; i < waterBoxes.size(); ++i) {
			const auto& box = waterBoxes[i];
			for (size_t j = 0; j < i; ++j) {
				const auto& other = waterBoxes[j];
				if (std::abs(box.height - other.height) >= LakeLevelTolerance || box.bounds.x > other.bounds.z || other.bounds.x > box.bounds.z || box.bounds.y > other.bounds.w || other.bounds.y > box.bounds.w) {
					continue;
				}
				size_t root = i;
				while (lakeOf[root] != root) {
					root = lakeOf[root];
				}
				size_t otherRoot = j;
				while (lakeOf[otherRoot] != otherRoot) {
					otherRoot = lakeOf[otherRoot];
				}
				lakeOf[std::max(root, otherRoot)] = std::min(root, otherRoot);
			}
		}
		// a lake cell can carry a flowing water type, at the level of still water it touches it freezes with that lake
		std::vector<bool> river(waterBoxes.size(), true);
		for (size_t i = 0; i < waterBoxes.size(); ++i) {
			while (lakeOf[lakeOf[i]] != lakeOf[i]) {
				lakeOf[i] = lakeOf[lakeOf[i]];
			}
			if (!rivers[i]) {
				river[lakeOf[i]] = false;
			}
		}
		const auto& snowCover = globals::features::snowCover;
		for (size_t i = 0; i < waterBoxes.size(); ++i) {
			const auto& box = waterBoxes[i];
			const size_t lake = lakeOf[i];
			if (!(river[lake] ? settings.Rivers : settings.Enabled)) {
				continue;
			}
			const RE::NiPoint3 center((box.bounds.x + box.bounds.z) * 0.5f, (box.bounds.y + box.bounds.w) * 0.5f, box.height);
			const auto boxSnow = snowCover.IceSnowAt(center);
			const auto boxSummer = snowCover.SummerSnowAt(center);
			if (!boxSnow || !boxSummer) {
				break;
			}
			// the shader freezes each pixel by its own snow line, a box the line reaches nowhere stays out
			const auto boxMaximum = snowCover.IceSnowMaximum(box.bounds.x, box.bounds.y, box.bounds.z, box.bounds.w, box.height);
			if (boxMaximum && *boxMaximum < FreezeSnowAmount) {
				continue;
			}
			AddLake(box, a_eye, river[lake], *boxSnow, *boxSummer);
		}
	}
	if (lakes.size() > MAX_LAKES) {
		std::ranges::nth_element(lakes, lakes.begin() + MAX_LAKES, std::less{}, &Lake::distanceSq);
		lakes.resize(MAX_LAKES);
	}
}

void IceCover::AddLake(const WaterBox& a_box, const RE::NiPoint3& a_eye, bool a_river, float a_snow, float a_summer)
{
	// the shelf grows out from the banks as the winter deepens past the point where lakes freeze
	const float shelf = a_river ? settings.ShoreDepth * std::clamp((a_snow - FreezeSnowAmount) / (1.0f - FreezeSnowAmount), 0.0f, 1.0f) : -1.0f;
	if (a_river && shelf <= 0.0f) {
		return;
	}
	const bool permanent = a_summer >= FreezeSnowAmount;
	lakes.push_back({ a_box.bounds, a_box.height, BoundDistanceSq(a_box.bounds.x, a_box.bounds.y, a_box.bounds.z, a_box.bounds.w, a_eye), shelf, a_box.level, permanent });
}

// where water overlaps, the lake nearest in height, as IceCover.hlsli picks by level
std::optional<float> IceCover::GetIceHeight(float a_x, float a_y, float a_z) const
{
	constexpr float IceHeightSlack = 4.0f;
	const auto* lake = FindLake(a_x, a_y, a_z);
	if (!lake || std::abs(a_z - lake->height) > lake->level + IceHeightSlack || !IsOnIce(*lake, a_x, a_y, FastShelf)) {
		return std::nullopt;
	}
	return lake->height;
}

const IceCover::Lake* IceCover::FindLake(float a_x, float a_y, float a_z) const
{
	const Lake* found = nullptr;
	for (const auto& lake : lakes) {
		if (a_x < lake.bounds.x || a_y < lake.bounds.y || a_x > lake.bounds.z || a_y > lake.bounds.w) {
			continue;
		}
		if (!found || std::abs(a_z - lake.height) < std::abs(a_z - found->height)) {
			found = &lake;
		}
	}
	// open past its snow line, as IceCover.hlsli tests each pixel
	if (found) {
		const auto snow = globals::features::snowCover.IceSnowAt(RE::NiPoint3(a_x, a_y, found->height));
		if (!snow || *snow < FreezeSnowAmount) {
			return nullptr;
		}
	}
	return found;
}

// a projectile goes on through the water to the bed, the ice it hit is where its flight crossed the lowest surface above it
RE::NiPoint3 IceCover::GetFireHit(const Fire& a_fire) const
{
	auto hit = a_fire.position;
	const Lake* crossed = nullptr;
	for (const auto& lake : lakes) {
		if (a_fire.velocity.z >= 0.0f || a_fire.position.z >= lake.height) {
			continue;
		}
		if (crossed && lake.height >= crossed->height) {
			continue;
		}
		const float back = (lake.height - a_fire.position.z) / a_fire.velocity.z;
		const float x = a_fire.position.x + a_fire.velocity.x * back;
		const float y = a_fire.position.y + a_fire.velocity.y * back;
		if (x < lake.bounds.x || y < lake.bounds.y || x > lake.bounds.z || y > lake.bounds.w) {
			continue;
		}
		crossed = &lake;
		hit = RE::NiPoint3(x, y, lake.height);
	}
	return hit;
}

void IceCover::GatherActors(const RE::NiPoint3& a_eye)
{
	// the player first, so a crowd never pushes them out of the probes
	AddActor(CS_ENGINE_READ(Player, CapturePoint, globals::game::player), a_eye);
	if (const auto processLists = CS_ENGINE_READ(Data, CapturePoint, RE::ProcessLists::GetSingleton())) {
		for (auto& handle : processLists->highActorHandles) {
			AddActor(handle.get().get(), a_eye);
		}
	}
}

void IceCover::AddActor(RE::Actor* a_actor, const RE::NiPoint3& a_eye)
{
	if (!a_actor || !a_actor->Is3DLoaded()) {
		return;
	}
	const auto position = a_actor->GetPosition();
	const auto lake = FindLake(position.x, position.y, position.z);
	if (!lake || position.z > lake->height + FootingReach || position.z + a_actor->GetHeight() < lake->height) {
		return;
	}
	// thin ice holds nobody up and breaks under whoever wades or swims through it
	const bool thin = !lake->permanent && !peakWinter;
	if (!thin) {
		// a swimmer is never held up and leaves the ice as it is
		if (a_actor->AsActorState()->IsSwimming()) {
			return;
		}
		AddFooting(*a_actor, *lake, position);
	}
	if (lake->permanent || position.z > lake->height + ActorSurfaceReach || position.GetSquaredDistance(a_eye) > BreakReach * BreakReach || !IsOnIce(*lake, position.x, position.y, 1.0f)) {
		return;
	}
	const auto boundMin = a_actor->GetBoundMin();
	const auto boundMax = a_actor->GetBoundMax();
	const float width = std::max(ActorMinRadius, std::max(boundMax.x - boundMin.x, boundMax.y - boundMin.y));
	AddStamp(position.x, position.y, width, thin ? ThinIceBreak : WalkerCrack);
	// past the thin rim of a fast reach the shader may show open water, so it stays quiet there
	if (IsOnIce(*lake, position.x, position.y, FastShelf)) {
		Crack(RE::NiPoint3(position.x, position.y, lake->height));
	}
}

void IceCover::DrainFires()
{
	std::vector<Fire> drained;
	{
		std::scoped_lock lock(fireLock);
		drained.swap(fires);
	}
	for (const auto& fire : drained) {
		const auto hit = GetFireHit(fire);
		const auto lake = FindLake(hit.x, hit.y, hit.z);
		if (lake && !lake->permanent && std::abs(hit.z - lake->height) <= fire.radius && IsOnIce(*lake, hit.x, hit.y, 1.0f)) {
			AddStamp(hit.x, hit.y, fire.radius, FireBreak);
			if (IsOnIce(*lake, hit.x, hit.y, FastShelf)) {
				Crack(RE::NiPoint3(hit.x, hit.y, lake->height));
			}
		}
	}
}

void IceCover::AddFooting(const RE::Actor& a_actor, const Lake& a_lake, const RE::NiPoint3& a_position)
{
	if (footings.size() >= MAX_FOOTINGS) {
		return;
	}
	footings.push_back({ a_actor.GetFormID(), a_position.x, a_position.y, a_lake.height, false, RE::GetDurationOfApplicationRunTime() });
}

void IceCover::AddStamp(float a_x, float a_y, float a_radius, float a_strength)
{
	if (stamps.size() < MAX_STAMPS) {
		// cracks run out past the hole, the water shader only opens the inner part
		stamps.emplace_back(a_x / BREAK_TEXEL_SIZE - static_cast<float>(perFrame.Origin[0]), a_y / BREAK_TEXEL_SIZE - static_cast<float>(perFrame.Origin[1]), a_radius * CrackSpread / BREAK_TEXEL_SIZE, a_strength);
	}
}

// a sound only where the ice was still whole, so standing in a hole stays quiet
void IceCover::Crack(const RE::NiPoint3& a_position)
{
	if (!tile.load()) {
		return;
	}
	const float hours = CS_ENGINE_READ(Calendar, CapturePoint, globals::game::calendar->GetHoursPassed());
	const auto key = (static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(std::floor(a_position.x / CrackCellSize)))) << 32) | static_cast<uint32_t>(static_cast<int32_t>(std::floor(a_position.y / CrackCellSize)));
	const auto [cell, inserted] = brokenCells.try_emplace(key, hours);
	const bool whole = inserted || hours - cell->second > settings.RefreezeHours * RecrackFraction;
	cell->second = hours;
	if (!whole || cracksThisFrame >= MaxCracksPerFrame) {
		return;
	}
	const uint32_t now = RE::GetDurationOfApplicationRunTime();
	const bool lakeCrack = now - lastLakeCrack >= LakeCrackCooldown;
	if (lakeCrack) {
		lastLakeCrack = now;
	}
	GameThread::Write(GameWrite::kIceCrackSound, std::bind_front(PlayCrack, a_position, lakeCrack));
	++cracksThisFrame;
}

void IceCover::UpdateBreakMap()
{
	constexpr size_t Texels = static_cast<size_t>(BREAK_MAP_SIZE) * BREAK_MAP_SIZE;
	if (breakMap.empty() || clearBreakMap) {
		clearBreakMap = false;
		breakMap.assign(Texels, 0);
		breakHits.assign(Texels, float2());
		dirtyBreakTiles = UINT64_MAX;
	} else {
		ScrollBreakMap();
	}
	std::ranges::copy(perFrame.Origin, previousOrigin);
	ApplyStamps();
	QueueBreakTiles();
}

// the rows and columns that came in start whole
void IceCover::ScrollBreakMap()
{
	const auto clear = [&](int32_t a_minX, int32_t a_minY, int32_t a_maxX, int32_t a_maxY) {
		for (int32_t y = a_minY; y < a_maxY; ++y) {
			for (int32_t x = a_minX; x < a_maxX; ++x) {
				const int32_t texelX = x & (BREAK_MAP_SIZE - 1);
				const int32_t texelY = y & (BREAK_MAP_SIZE - 1);
				auto& texel = breakMap[static_cast<size_t>(texelY) * BREAK_MAP_SIZE + texelX];
				if (texel != 0) {
					texel = 0;
					dirtyBreakTiles |= 1ull << (texelY / BREAK_TILE_SIZE * (BREAK_MAP_SIZE / BREAK_TILE_SIZE) + texelX / BREAK_TILE_SIZE);
				}
			}
		}
	};
	const auto [x, y] = std::array{ perFrame.Origin[0], perFrame.Origin[1] };
	const auto [oldX, oldY] = std::array{ previousOrigin[0], previousOrigin[1] };
	const int32_t endX = x + BREAK_MAP_SIZE;
	const int32_t endY = y + BREAK_MAP_SIZE;
	clear(x, y, std::clamp(oldX, x, endX), endY);
	clear(std::clamp(oldX + BREAK_MAP_SIZE, x, endX), y, endX, endY);
	clear(x, y, endX, std::clamp(oldY, y, endY));
	clear(x, std::clamp(oldY + BREAK_MAP_SIZE, y, endY), endX, endY);
}

void IceCover::ApplyStamps()
{
	constexpr uint32_t MaxMinute = 0xFFFFFF;
	if (stamps.empty()) {
		return;
	}
	for (const auto& stamp : stamps) {
		const int32_t minX = std::max(FloorToInt(stamp.x - stamp.z), 0);
		const int32_t minY = std::max(FloorToInt(stamp.y - stamp.z), 0);
		const int32_t maxX = std::min(FloorToInt(stamp.x + stamp.z), BREAK_MAP_SIZE - 1);
		const int32_t maxY = std::min(FloorToInt(stamp.y + stamp.z), BREAK_MAP_SIZE - 1);
		for (int32_t y = minY; y <= maxY; ++y) {
			for (int32_t x = minX; x <= maxX; ++x) {
				const float hit = 1.0f - std::hypot(static_cast<float>(x) + 0.5f - stamp.x, static_cast<float>(y) + 0.5f - stamp.y) / stamp.z;
				if (hit <= 0.0f) {
					continue;
				}
				const uint32_t index = static_cast<uint32_t>(((perFrame.Origin[1] + y) & (BREAK_MAP_SIZE - 1)) * BREAK_MAP_SIZE + ((perFrame.Origin[0] + x) & (BREAK_MAP_SIZE - 1)));
				auto& hits = breakHits[index];
				if (hits.x == 0.0f && hits.y == 0.0f) {
					hitTexels.push_back(index);
				}
				// below one a stamp only cracks the ice and never opens a hole
				if (stamp.w < 1.0f) {
					hits.y = std::max(hits.y, std::min(hit, stamp.w));
				} else {
					hits.x = std::max(hits.x, hit);
				}
			}
		}
	}
	const uint32_t minute = std::min(static_cast<uint32_t>(std::max(perFrame.Hours, 0.0f) * 60.0f), MaxMinute);
	for (const uint32_t index : hitTexels) {
		const auto hits = std::exchange(breakHits[index], float2());
		auto& texel = breakMap[index];
		const float age = perFrame.Hours - static_cast<float>(texel >> 8) / 60.0f;
		// cracks only land on whole ice, so walking past a hole leaves it healing as it was
		const float strength = texel == 0 || age >= perFrame.RefreezeHours ? std::max(hits.x, hits.y) : hits.x;
		if (strength <= 0.0f) {
			continue;
		}
		// a hole that is still open keeps its strength, one that is skinning over breaks afresh
		const float previous = texel == 0 || age >= perFrame.RefreezeHours * OpenFraction ? 0.0f : static_cast<float>(texel & 0xFF) / 255.0f;
		const uint32_t amount = std::max(static_cast<uint32_t>(std::lround(std::max(strength, previous) * 255.0f)), 1u);
		const uint32_t packed = (minute << 8) | amount;
		if (packed != texel) {
			texel = packed;
			dirtyBreakTiles |= 1ull << (index / BREAK_MAP_SIZE / BREAK_TILE_SIZE * (BREAK_MAP_SIZE / BREAK_TILE_SIZE) + index % BREAK_MAP_SIZE / BREAK_TILE_SIZE);
		}
	}
	hitTexels.clear();
	stamps.clear();
}

void IceCover::QueueBreakTiles()
{
	constexpr int32_t Tiles = BREAK_MAP_SIZE / BREAK_TILE_SIZE;
	for (uint64_t dirty = std::exchange(dirtyBreakTiles, 0); dirty != 0; dirty &= dirty - 1) {
		const int32_t index = std::countr_zero(dirty);
		const uint32_t x = static_cast<uint32_t>(index % Tiles * BREAK_TILE_SIZE);
		const uint32_t y = static_cast<uint32_t>(index / Tiles * BREAK_TILE_SIZE);
		uploads->Queue({ .target = kBreakMap, .x = x, .y = y, .width = BREAK_TILE_SIZE, .height = BREAK_TILE_SIZE }, breakMap.data() + static_cast<size_t>(y) * BREAK_MAP_SIZE + x, BREAK_MAP_SIZE * sizeof(uint32_t), sizeof(uint32_t));
	}
}

// strength in x and age in y as IceCover.hlsli's Decode, texel counted from the world's origin
float2 IceCover::DecodeBreak(int32_t a_x, int32_t a_y) const
{
	const int32_t localX = a_x - perFrame.Origin[0];
	const int32_t localY = a_y - perFrame.Origin[1];
	if (localX < 0 || localY < 0 || localX >= BREAK_MAP_SIZE || localY >= BREAK_MAP_SIZE) {
		return float2(0.0f, 1.0f);
	}
	const uint32_t packed = breakMap[static_cast<size_t>(a_y & (BREAK_MAP_SIZE - 1)) * BREAK_MAP_SIZE + (a_x & (BREAK_MAP_SIZE - 1))];
	const float age = (perFrame.Hours - static_cast<float>(packed >> 8) / 60.0f) / perFrame.RefreezeHours;
	if (packed == 0 || age >= 1.0f) {
		return float2(0.0f, 1.0f);
	}
	return float2(static_cast<float>(packed & 0xFF) / 255.0f, std::max(age, 0.0f));
}

float IceCover::SampleBreak(float a_x, float a_y) const
{
	const float x = a_x / BREAK_TEXEL_SIZE - 0.5f;
	const float y = a_y / BREAK_TEXEL_SIZE - 0.5f;
	const int32_t cornerX = FloorToInt(x);
	const int32_t cornerY = FloorToInt(y);
	const float fx = x - static_cast<float>(cornerX);
	const float fy = y - static_cast<float>(cornerY);
	return std::lerp(std::lerp(DecodeBreak(cornerX, cornerY).x, DecodeBreak(cornerX + 1, cornerY).x, fx), std::lerp(DecodeBreak(cornerX, cornerY + 1).x, DecodeBreak(cornerX + 1, cornerY + 1).x, fx), fy);
}

// a shelf shard is open water once the bed under its centre is deeper than the shelf, as IceCover.hlsli
bool IceCover::IsOpenShelf(float a_x, float a_y, float a_seed, const Lake& a_lake) const
{
	float land = 0.0f;
	auto* tes = CS_ENGINE_READ(TES, CapturePoint, globals::game::tes);
	if (!tes || !tes->GetLandHeight(RE::NiPoint3(a_x, a_y, a_lake.height), land)) {
		return true;
	}
	const auto baked = tile.load();
	constexpr float Scale = static_cast<float>(IceBake::SIZE) / ShoreNoiseTile;
	const uint32_t x = static_cast<uint32_t>(FloorToInt(a_x * Scale)) & (IceBake::SIZE - 1);
	const uint32_t y = static_cast<uint32_t>(FloorToInt(a_y * Scale)) & (IceBake::SIZE - 1);
	const float noise = DirectX::PackedVector::XMConvertHalfToFloat(baked->noise[static_cast<size_t>(y) * IceBake::SIZE + x].y);
	return a_lake.height - land > a_lake.shelf * FastShelf * std::lerp(ShelfJitter, 1.0f, std::lerp(noise, a_seed, ShardBreakup));
}

// whole ice under a point, a hole skinning over is still too thin to stand on
bool IceCover::IsSolid(const Lake& a_lake, float a_x, float a_y) const
{
	const auto baked = tile.load();
	constexpr float Scale = static_cast<float>(IceBake::SIZE) / ShardTileSize;
	const uint32_t x = static_cast<uint32_t>(FloorToInt(a_x * Scale)) & (IceBake::SIZE - 1);
	const uint32_t y = static_cast<uint32_t>(FloorToInt(a_y * Scale)) & (IceBake::SIZE - 1);
	DirectX::XMFLOAT4 shard;
	DirectX::XMStoreFloat4(&shard, DirectX::PackedVector::XMLoadHalf4(&baked->shards[static_cast<size_t>(y) * IceBake::SIZE + x]));
	const float centerX = a_x + shard.x;
	const float centerY = a_y + shard.y;
	if (a_lake.shelf >= 0.0f && IsOpenShelf(centerX, centerY, shard.w, a_lake)) {
		return false;
	}
	return SampleBreak(centerX, centerY) <= std::lerp(MinShardThreshold, MaxShardThreshold, shard.w);
}

void IceCover::HoldFootings()
{
	std::unordered_map<RE::FormID, Footing> latest;
	for (auto& footing : footings) {
		const auto* lake = FindLake(footing.x, footing.y, footing.height);
		footing.solid = lake && IsSolid(*lake, footing.x, footing.y);
		latest[footing.actor] = footing;
	}
	{
		std::unique_lock guard(heldLock);
		held.swap(latest);
	}
	QueueFloors();
}

void IceCover::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Frozen lakes"), &settings.Enabled);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Still lakes and ponds freeze while the seasonal snow line covers them. Fire breaks the ice. You can walk on it."));
	}

	ImGui::Checkbox(T(TKEY("rivers"), "Frozen river banks"), &settings.Rivers);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("rivers_tooltip"), "Ice grows out from river banks over shallow water and widens as winter deepens. Fast water keeps only a thin rim."));
	}

	{
		Util::DisableGuard disable(!settings.Rivers);
		ImGui::SliderFloat(T(TKEY("shore_depth"), "Shore ice depth"), &settings.ShoreDepth, MinShoreDepth, MaxShoreDepth, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("shore_depth_tooltip"), "How deep the river bed can get before shore ice stops. Fast water freezes over a third of that depth."));
		}
	}

	// holes and the sheet are the same on lakes and river banks
	Util::DisableGuard disable(!settings.Enabled && !settings.Rivers);
	ImGui::SliderFloat(T(TKEY("refreeze"), "Refreeze time"), &settings.RefreezeHours, MinRefreezeHours, MaxRefreezeHours, "%.1f h", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("refreeze_tooltip"), "Game hours a hole needs to freeze over again."));
	}

	ImGui::SliderFloat(T(TKEY("opacity"), "Ice opacity"), &settings.Opacity, MinOpacity, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("opacity_tooltip"), "How much of the water the ice hides. Lower values show more of the water below."));
	}
}

void IceCover::LoadSettings(const json& a_json)
{
	settings = a_json;
	settings.ShoreDepth = std::clamp(settings.ShoreDepth, MinShoreDepth, MaxShoreDepth);
	settings.RefreezeHours = std::clamp(settings.RefreezeHours, MinRefreezeHours, MaxRefreezeHours);
	settings.Opacity = std::clamp(settings.Opacity, MinOpacity, 1.0f);
	lastHour = -1.0f;
}

void IceCover::SaveSettings(json& o_json)
{
	o_json = settings;
}

void IceCover::RestoreDefaultSettings()
{
	settings = {};
	lastHour = -1.0f;
}

#undef I18N_KEY_PREFIX
