// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "InteriorVoxels.h"

#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/DrawcallLimitFix.h"
#include "Features/Effects11.h"
#include "Features/InteriorSun.h"
#include "Features/LightLimitFix.h"
#include "Features/RadianceCascades.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/BufferUploads.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/ConstantFields.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/Native/RenderScene.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/SharedConstants.h"
#include "RenderGraph/ShaderBindings.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"
#include "State.h"

#include <Render/LatchBlock.h>
#include <Render/RunReadback.h>

#include <deque>

// C4324: Slot holds the 16-byte-aligned LightData, which pads it.
#pragma warning(push)
#pragma warning(disable: 4324)

namespace
{
	namespace Frame = RenderGraph::Frame;
	using namespace InteriorVoxel;
	using namespace RenderGraph::AnchorPasses;
	using GraphResources::Lifetime;
	using Point3 = RE::NiPoint3;

	// Sizes mirror Voxels.hlsli.
	constexpr std::uint32_t kCellFaces = 6;
	constexpr std::uint32_t kCellSides = 2;
	constexpr std::uint32_t kMaxBricks = 16384;
	constexpr std::uint32_t kMaxLights = 1024;
	constexpr std::uint32_t kBrickLights = 32;
	constexpr std::uint32_t kVisibilityWords = 4;
	constexpr std::uint32_t kMipWords = 9;
	constexpr std::uint32_t kSlotBits = 11;
	constexpr std::uint32_t kSideThreads = 64;
	constexpr std::uint32_t kNoBrick = 0xFFFFFFFFu;
	constexpr std::uint32_t kFreshBrick = 0x01000000u;
	constexpr std::uint32_t kStatSlots = 8;
	constexpr std::uint32_t kStatClaimFails = kStatSlots + 3 * kMaxLights;
	constexpr std::uint32_t kStatWords = kStatClaimFails + 4;
	constexpr std::uint32_t kHitsCount = 1;  // InteriorGatherCS.hlsl
	constexpr std::uint32_t kHitsWrite = 2;
	constexpr std::uint32_t kNoMap = 0xFFFFFFFFu;  // InteriorVisibilityCS.hlsl

	constexpr std::uint32_t kKeepFrames = 4;                      // a light missing from the list for fewer frames keeps its slot and its traced light
	constexpr std::uint32_t kSpreadRounds = 4;                    // even, so the last one ends in the buffer the gather wrote
	constexpr std::uint32_t kMostBricks = kMaxBricks / 32 * 31;   // of a grid that moves, the rest is for the bricks doors move into
	constexpr std::uint32_t kFrameGroups = 32768;                 // a frame's light traces, past which the next light waits
	constexpr std::uint32_t kMaxGroups = 65535;                   // along a dispatch's axis
	constexpr std::uint32_t kMaxHitWords = 64u << 20;             // past which the cones are walked every time
	constexpr std::uint32_t kFrameTextures = 256;                 // averaged a frame
	constexpr float kShareSeconds = 0.5f;                         // until a new grid carries all its light
	constexpr float kCoverSlope = 4.0f;                           // a grid smaller than the cell fades out over the last quarter of its reach
	constexpr float kRetraceDistance = kVoxelSize * 0.5f;         // a light that moved or grew less reaches the same voxels; flicker stays under it
	constexpr float kSunRetraceCos = 0.99985f;                    // a degree
	constexpr float kAlbedo = 0.2f;                               // of a mesh whose texture cannot be read

	constexpr std::uint32_t Groups(std::uint32_t a_threads, std::uint32_t a_size) { return (a_threads + a_size - 1) / a_size; }

	/// RCVoxelConstants in Voxels.hlsli.
	struct alignas(16) VoxelCB
	{
		float GridOrigin[3];
		uint GroupsX;
		uint GridDims[3];
		uint BrickCap;
		uint LightCount;
		uint JobCount;
		uint SideCount;
		uint CutSides;
		float Albedo;
		float BounceScale;
		uint HitPass;
		uint Stats;
		float SunDirection[3];
		uint SunOn;
		float SunWindowRows[12][4];
		uint SunWindows;
		uint pad[3];
	};
	static_assert(offsetof(VoxelCB, SunWindowRows) == 80 && sizeof(VoxelCB) == 288, "VoxelCB must match RCVoxelConstants");

	constexpr std::uint32_t kStampOffset = sizeof(VoxelCB);
	static_assert(kStampOffset + sizeof(org::RunReadback::Stamp) <= InteriorVoxels::kLatchBytes);

	/// LightCone in InteriorLightCS.hlsl.
	using Cone = std::array<std::array<float, 4>, 3>;

	/// A light whose visibility is traced, as InteriorVisibilityCS.hlsl reads it.
	struct Job
	{
		uint slot;
		uint key;
		uint groupStart;
		uint brickMin;
		uint brickDims;
		uint mapSlice;
		float mapBias;
		float radius;
		std::array<float, 16> mapTransform;
	};
	static_assert(sizeof(Job) == 96);

	/// InteriorAlbedoCS.hlsl.
	struct TextureJob
	{
		uint descriptor;
		uint index;
		uint flags;
		uint pad;
	};

	/// A spot shadow light's map drawn this frame.
	struct ShadowMap
	{
		std::uint32_t slice = kNoMap;
		float bias = 0.0f;
		std::array<float, 16> transform{};
	};

	/// A light's place in the gpu tables; the key changes whenever the slot passes to another light.
	struct Slot
	{
		const RE::BSLight* light = nullptr;
		LightLimitFix::LightData data{};
		Cone cone{};
		Cone coneNow{};
		Point3 position{};
		Point3 traced{};
		float tracedRadius = 0.0f;
		std::uint32_t generation = 0;
		std::uint32_t key = 0;
		std::uint32_t missed = 0;
		ShadowMap map;
		bool seen = false;
		bool shadow = false;
		bool mapTraced = false;
		bool retracePending = false;
		bool slabPending = false;  // the bricks the grid last moved onto only
	};

	/// What the grid's textures and buffers are made for.
	struct GridSize
	{
		std::array<std::uint32_t, 3> dims{ 1, 1, 1 };
		std::uint32_t cap = 0;
		bool operator==(const GridSize&) const = default;
	};

	/// A texture to average, or averaged in the last run.
	struct Arrival
	{
		InteriorScene::TextureKey key;
		DCLF::GpuTextures::Binding binding;
	};

	/// The squared distance from a point to a box, 0 inside it.
	float DistanceSquared(const Point3& a_point, const Point3& a_min, const Point3& a_max)
	{
		float sum = 0.0f;
		for (int a = 0; a < 3; ++a) {
			const float beyond = std::max({ a_min[a] - a_point[a], 0.0f, a_point[a] - a_max[a] });
			sum += beyond * beyond;
		}
		return sum;
	}

	D3D11_BUFFER_DESC StructuredDesc(std::uint64_t a_elements, std::uint32_t a_stride, bool a_write)
	{
		return { .ByteWidth = static_cast<UINT>(a_elements * a_stride),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | (a_write ? static_cast<UINT>(D3D11_BIND_UNORDERED_ACCESS) : 0u),
			.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
			.StructureByteStride = a_stride };
	}
}

struct InteriorVoxels::Impl
{
	enum GateEntry : std::uint32_t
	{
		kAverage,
		kClearMap,
		kPlace,
		kCells,
		kVisibility,
		kSun,
		kLight,
		kMip,
		kCollect,
		kLinks,
		kCones,
		kHits,
		kSpread,  // one entry for every round
		kEntries
	};
	static_assert(kEntries == kGateEntries);

	/// The buffers the cpu writes.
	enum Target : std::uint32_t
	{
		kToInfo,
		kToInstance,
		kToTint,
		kToCoords,
		kToSideStarts,
		kToLights,
		kToSlotKeys,
		kToCones,
		kToJobs,
		kToTextureJobs,
		kToRowTextures,
		kToRowEmits,
		kToHitWords,
		kToStats
	};

	/// What the gather's cones hit stays the same until the grid changes: counted, written down, and from then on only summed.
	enum class HitStage
	{
		kCount,
		kCounted,
		kWrite,
		kReady,
		kOff  // no room for them: the cones are walked every time
	};

	/// The brick a slot of the per-cell buffers holds.
	struct Held
	{
		std::uint32_t key = kNoBrick;  // its place in the cell
		const Brick* brick = nullptr;
	};

	using Program = RenderGraph::Programs::Fixed<ComputeProgram>;
	using Buffer = std::unique_ptr<GraphResources::StructuredBuffer>;

	Frame::Observed<GridSize> size{ "RadianceCascades.VoxelGrid" };
	Frame::Observed<std::uint32_t> hitRoom{ "RadianceCascades.VoxelHits" };

	Frame::DeclaredTexture3D brickMap;
	Frame::DeclaredBuffer cellInfo, cellInstance, cellTint, cellAlbedo, cellVisibility, cellSun, cellBounce, cellSpread, radiance;
	Frame::DeclaredBuffer brickLights, brickMip, brickCoords, sideStarts, sides, links, hitSpans, hits;
	Buffer lights, slotKeys, cones, jobs, textureJobs, textureAlbedo, rowTextures, rowEmits, hitWords, statWords;

	Program average, albedo, place, visibility, sun, light, mip, collect, linkSides, walkCones, sumHits, spread;
	bool windows = false;  // the light pass reads Interior Sun's window entry maps
	DCLF::GpuTextures::Binding null;
	std::shared_ptr<RenderGraph::BufferUploads> uploads;
	std::shared_ptr<org::RunReadback> readback;

	VoxelCB cb{};
	std::uint64_t serial = 0;  // of the scene taken, 0 for none
	std::uint64_t lastSerial = 0;
	std::shared_ptr<const Cell> cell;  // as the gpu has it, or will once the buffers fit it
	std::shared_ptr<const Cell> next;  // the same with a door moved
	BrickWindow window;
	GridSize wanted;
	bool filled = false;
	std::vector<Held> held;
	std::vector<std::uint32_t> freeSlots;
	ankerl::unordered_dense::map<std::uint32_t, std::uint32_t> slotOfBrick;
	std::uint32_t used = 0;  // slots past this one are free
	std::uint32_t bricks = 0;
	std::uint32_t slabMin[3] = {};  // the bricks the grid last moved onto
	std::uint32_t slabMax[3] = {};

	HitStage hitStage = HitStage::kCount;
	std::uint32_t countStamp = 0;
	std::uint32_t stamp = 0;
	std::optional<std::uint32_t> countedWords;
	bool sidesDirty = true;  // the cones no longer hit what they did
	bool bothDue = true;     // and the next frame lights and gathers, instead of taking turns
	bool sunDirty = true;
	bool conesDirty = true;
	bool cellsDirty = true;
	Point3 sunTraced{};
	float share = 0.0f;  // of the grid's light, growing after the build

	std::array<Slot, kMaxLights> slots{};
	std::uint32_t slotCount = 0;
	std::uint32_t traceFrom = 0;  // the first light that had to wait
	std::unordered_map<const RE::BSLight*, std::uint32_t> slotOf;
	std::unordered_map<const RE::BSLight*, ShadowMap> maps;
	std::vector<DrawcallLimitFix::SpotShadowMap> drawnMaps;

	std::vector<Arrival> arrived;
	std::vector<Arrival> sent;
	std::vector<bool> averaged;
	std::shared_ptr<const std::vector<std::uint32_t>> textures;
	std::shared_ptr<const std::vector<InteriorScene::Emit>> emits;
	std::vector<InteriorScene::Emit> emitsSent;
	bool averagesDirty = true;

	std::deque<std::pair<std::uint32_t, Stats>> counting;  // by the run's stamp
	std::uint32_t taken = 0;
	std::uint32_t outside = 0;
	std::uint32_t dropped = 0;

	Impl();
	Frame::DeclaredBuffer PerBrick(const char* a_name, std::uint32_t a_words, std::uint32_t a_stride = sizeof(uint));
	void SetupPrograms();

	void Reset();
	void Begin(std::shared_ptr<const Cell> a_cell);
	void Restart();
	BrickWindow::Point CameraBlocks() const;
	const Brick* BrickAt(const Cell& a_cell, std::uint32_t a_key) const;
	std::array<int, 3> CoordOf(std::uint32_t a_key) const;
	bool InWindow(const std::array<int, 3>& a_brick) const;
	void PlaceGrid();
	void Fill();
	void Slide(const BrickWindow::Step& a_step);
	void Refresh();
	std::pair<Point3, Point3> Sync(const Cell& a_cell);
	void Changed(const Point3& a_lo, const Point3& a_hi, bool a_new);
	Point3 CornerOf(const std::uint32_t (&a_brick)[3]) const;
	float DistanceSquaredToGrid(const Point3& a_point) const { return DistanceSquared(a_point, CornerOf({ 0, 0, 0 }), CornerOf(cb.GridDims)); }

	void TakeAverages(RenderGraph::RunGate& a_gate, std::uint32_t a_entry);
	void TakeSurfaces(const InteriorScene::Block& a_block);
	void TakeShadowMaps();
	void TakeLights();
	void TakeLight(const LightLimitFix::CapturedLight& a_light);
	std::vector<Job> QueueTraces(std::uint32_t& a_groups);
	bool TraceLight(std::uint32_t a_slot, std::vector<Job>& a_jobs, std::uint32_t& a_groups);
	void QueueJob(std::uint32_t a_slot, bool a_slab, std::vector<Job>& a_jobs, std::uint32_t& a_groups) const;
	void UploadLights();
	bool TraceSun(bool a_on);
	void FindSunWindows();
	bool NeedsFullUpdate() const;
	void Relight(RenderGraph::RunGate& a_gate, std::uint32_t a_entry, const Input& a_input, bool a_count, const InteriorScene::Block& a_block);
	void Gather(RenderGraph::RunGate& a_gate, std::uint32_t a_entry);
	void ReadBack(Stats& a_stats);
	Stats Describe(const InteriorScene::Block& a_block) const;
};

InteriorVoxels::InteriorVoxels() = default;
InteriorVoxels::~InteriorVoxels() = default;

InteriorVoxels::Impl::Impl()
{
	const auto zero = Frame::Birth::Zero();
	brickMap = Frame::DeclareTexture3D(
		"RadianceCascades::VoxelBrickMap", Frame::DependsOn(size.Var()),
		[this](const Frame::Inputs& a_in) {
			const auto* value = size.Get(a_in);
			const auto dims = value ? value->dims : GridSize{}.dims;
			return D3D11_TEXTURE3D_DESC{ .Width = dims[0], .Height = dims[1], .Depth = dims[2], .MipLevels = 1, .Format = DXGI_FORMAT_R32_UINT, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
		},
		GraphResources::Options{ .lifetime = Lifetime::Persistent, .birth = zero });
	cellInfo = PerBrick("RadianceCascades::VoxelCellInfo", kBrickCells);
	cellInstance = PerBrick("RadianceCascades::VoxelCellInstance", kBrickCells);
	cellTint = PerBrick("RadianceCascades::VoxelCellTint", kBrickCells);
	cellAlbedo = PerBrick("RadianceCascades::VoxelCellAlbedo", kBrickCells);
	cellVisibility = PerBrick("RadianceCascades::VoxelCellVisibility", kBrickCells * kVisibilityWords);
	cellSun = PerBrick("RadianceCascades::VoxelCellSun", kBrickCells);
	cellBounce = PerBrick("RadianceCascades::VoxelCellBounce", kBrickCells * kCellSides);
	cellSpread = PerBrick("RadianceCascades::VoxelCellSpread", kBrickCells * kCellSides);
	radiance = PerBrick("RadianceCascades::VoxelRadiance", kBrickCells * kCellFaces);
	brickLights = PerBrick("RadianceCascades::VoxelBrickLights", kBrickLights);
	brickMip = PerBrick("RadianceCascades::VoxelBrickMip", kMipWords);
	brickCoords = PerBrick("RadianceCascades::VoxelBrickCoords", 1);
	sideStarts = PerBrick("RadianceCascades::VoxelSideStarts", 1);
	sides = PerBrick("RadianceCascades::VoxelSides", kBrickCells);
	links = PerBrick("RadianceCascades::VoxelSideLinks", kBrickCells);
	hitSpans = PerBrick("RadianceCascades::VoxelHitSpans", kBrickCells, 2 * sizeof(uint));
	hits = Frame::DeclareBuffer(
		"RadianceCascades::VoxelHits", Frame::DependsOn(hitRoom.Var()),
		[this](const Frame::Inputs& a_in) {
			const auto* value = hitRoom.Get(a_in);
			return StructuredDesc(std::max(value ? *value : 0u, 1u), sizeof(uint), true);
		},
		GraphResources::Options{ .lifetime = Lifetime::Persistent, .birth = zero });

	const auto make = [](const char* a_name, std::uint32_t a_count, std::uint32_t a_stride, bool a_write) {
		return std::make_unique<GraphResources::StructuredBuffer>(StructuredDesc(a_count, a_stride, a_write), a_count, a_name, GraphResources::Options{ .lifetime = Lifetime::Persistent });
	};
	lights = make("RadianceCascades::VoxelLights", kMaxLights, sizeof(LightLimitFix::LightData), false);
	slotKeys = make("RadianceCascades::VoxelSlotKeys", kMaxLights, sizeof(uint), false);
	cones = make("RadianceCascades::VoxelLightCones", kMaxLights, sizeof(Cone), false);
	jobs = make("RadianceCascades::VoxelVisibilityJobs", kMaxLights, sizeof(Job), false);
	textureJobs = make("RadianceCascades::VoxelTextureJobs", kFrameTextures, sizeof(TextureJob), false);
	textureAlbedo = make("RadianceCascades::VoxelTextureAlbedo", InteriorScene::kMaxTextures, sizeof(float4), true);
	rowTextures = make("RadianceCascades::VoxelInstanceTexture", InteriorScene::kMaxRows, sizeof(uint), false);
	rowEmits = make("RadianceCascades::VoxelInstanceEmit", InteriorScene::kMaxRows, sizeof(InteriorScene::Emit), false);
	hitWords = make("RadianceCascades::VoxelHitWords", 4, sizeof(uint), true);
	statWords = make("RadianceCascades::VoxelStats", kStatWords, sizeof(uint), true);

	// in Target's order
	uploads = RenderGraph::BufferUploads::Create("Radiance Cascades", { cellInfo.Get(), cellInstance.Get(), cellTint.Get(), brickCoords.Get(), sideStarts.Get(), lights.get(), slotKeys.get(), cones.get(), jobs.get(), textureJobs.get(), rowTextures.get(), rowEmits.get(), hitWords.get(), statWords.get() });
	readback = org::RunReadback::Create("RadianceCascades::VoxelReadback", { sizeof(uint), kStatWords * static_cast<std::uint32_t>(sizeof(uint)) }, RenderGraph::FatalHandler("Radiance Cascades"));
	null = DCLF::GpuTextures::Get().NullBinding();
	SetupPrograms();
	Reset();
}

Frame::DeclaredBuffer InteriorVoxels::Impl::PerBrick(const char* a_name, std::uint32_t a_words, std::uint32_t a_stride)
{
	return Frame::DeclareBuffer(
		a_name, Frame::DependsOn(size.Var()),
		[this, a_words, a_stride](const Frame::Inputs& a_in) {
			const auto* value = size.Get(a_in);
			const std::uint64_t count = value ? static_cast<std::uint64_t>(value->cap) * a_words : 0;
			return StructuredDesc(std::max<std::uint64_t>(count, 1), a_stride, true);
		},
		GraphResources::Options{ .lifetime = Lifetime::Persistent, .birth = Frame::Birth::Zero() });
}

void InteriorVoxels::Impl::SetupPrograms()
{
	using Defines = std::vector<std::pair<std::wstring, std::wstring>>;
	constexpr std::uint32_t kShared = ShaderBindings::Words<SharedConstants::Handles>();
	const auto queue = [](const char* a_file, const wchar_t* a_entry, std::uint32_t a_words, Defines a_defines = {}) {
		return RenderGraph::Programs::Queue("RadianceCascades", ComputeProgram::Desc{ .source = std::string("RadianceCascades/") + a_file, .entry = a_entry, .constantWords = a_words, .defines = std::move(a_defines) });
	};
	const auto& interiorSun = globals::features::interiorSun;
	windows = interiorSun.loaded && globals::features::interiorSun.HasShaderDefine(RE::BSShader::Type::ImageSpace);
	average = queue("InteriorAlbedoCS.hlsl", L"averageTexture", kShared + 8);
	albedo = queue("InteriorAlbedoCS.hlsl", L"cells", kShared + 8);
	place = queue("InteriorPlaceCS.hlsl", L"main", 5);
	visibility = queue("InteriorVisibilityCS.hlsl", L"main", 13);
	sun = queue("InteriorVisibilityCS.hlsl", L"sun", 13);
	light = queue("InteriorLightCS.hlsl", L"main", kShared + (windows ? 19u : 16u), windows ? Defines{ { L"INTERIOR_SUN_WINDOWS", L"" } } : Defines{});
	mip = queue("InteriorMipCS.hlsl", L"main", 4);
	collect = queue("InteriorSidesCS.hlsl", L"collect", 8);
	linkSides = queue("InteriorSidesCS.hlsl", L"links", 8);
	walkCones = queue("InteriorGatherCS.hlsl", L"cones", 13);
	sumHits = queue("InteriorGatherCS.hlsl", L"hits", 13);
	spread = queue("InteriorSpreadCS.hlsl", L"main", 8);
}

void InteriorVoxels::SetupResources() { impl = std::make_unique<Impl>(); }

void InteriorVoxels::Register(org::RenderGraph& a_graph) const
{
	const auto& p = *impl;
	p.brickMap->Register(a_graph);
	for (const auto* buffer : { &p.cellInfo, &p.cellInstance, &p.cellTint, &p.cellAlbedo, &p.cellVisibility, &p.cellSun, &p.cellBounce, &p.cellSpread, &p.radiance, &p.brickLights, &p.brickMip, &p.brickCoords, &p.sideStarts, &p.sides, &p.links, &p.hitSpans, &p.hits })
		(*buffer)->Register(a_graph);
	for (const auto* buffer : { &p.lights, &p.slotKeys, &p.cones, &p.jobs, &p.textureJobs, &p.textureAlbedo, &p.rowTextures, &p.rowEmits, &p.hitWords, &p.statWords })
		(*buffer)->Register(a_graph);
}

std::array<Bind, 4> InteriorVoxels::CellBinds() const { return { Bind::Srv(*impl->brickMap), Bind::Srv(*impl->cellInfo), Bind::Srv(*impl->radiance), Bind::Srv(*impl->cellBounce) }; }

void InteriorVoxels::AddPasses(Builder& a_builder, std::shared_ptr<const org::LatchBlock> a_latchBlock, std::uint32_t a_latch, std::uint32_t a_gate) const
{
	const auto& p = *impl;
	const auto constants = Bind::Constants(a_latch);
	const auto none = Bind::Unused();
	const auto srv = [](const auto& a_buffer) { return Bind::Srv(*a_buffer); };
	const auto uav = [](const auto& a_buffer) { return Bind::Uav(*a_buffer); };
	const auto dispatch = [&](std::string a_name, const Impl::Program& a_program, std::uint32_t a_entry, std::vector<Bind> a_bindings) {
		a_builder.Add(Dispatch{ .name = std::move(a_name), .program = a_program.Get(), .bindings = std::move(a_bindings), .gate = a_gate + a_entry });
	};
	const auto coords = srv(p.brickCoords), info = srv(p.cellInfo), map = srv(p.brickMap);

	a_builder.Add("voxel-upload", FrameAnchors::PassKind::Copy, p.uploads->Pass({}, FrameAnchors::Anchor::DeferredPasses, 0).make, true);
	dispatch("voxel-average", p.average, Impl::kAverage, { Bind::Shared(), constants, srv(p.textureJobs), none, none, none, uav(p.textureAlbedo), none, none });
	a_builder.Add(Clear{ .name = "voxel-clear-map", .target = TextureOf(*p.brickMap), .uintValue = std::array<std::uint32_t, 4>{}, .gate = a_gate + Impl::kClearMap });
	dispatch("voxel-place", p.place, Impl::kPlace, { constants, coords, uav(p.brickMap), uav(p.cellBounce), uav(p.brickLights) });
	dispatch("voxel-albedo", p.albedo, Impl::kCells, { Bind::Shared(), constants, none, srv(p.cellInstance), srv(p.cellTint), srv(p.rowTextures), uav(p.textureAlbedo), uav(p.cellAlbedo), uav(p.cellInfo) });
	dispatch("voxel-visibility", p.visibility, Impl::kVisibility, { constants, map, info, srv(p.cellInstance), none, srv(p.lights), srv(p.slotKeys), srv(p.jobs), Bind::SrvArray(FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS))), uav(p.brickLights), uav(p.cellVisibility), uav(p.statWords), none });
	dispatch("voxel-sun", p.sun, Impl::kSun, { constants, map, info, srv(p.cellInstance), coords, none, none, none, none, none, none, none, uav(p.cellSun) });
	std::vector<Bind> lit{ Bind::Shared(), constants, coords, info, srv(p.lights), srv(p.slotKeys), srv(p.brickLights), srv(p.cellVisibility), srv(p.cellAlbedo), srv(p.cones), srv(p.cellBounce), srv(p.cellInstance), srv(p.rowEmits), srv(p.textureAlbedo), srv(p.cellSun), uav(p.radiance), uav(p.statWords) };
	const auto windowMaps = DrawcallLimitFix::SunWindowMapIds();
	for (std::uint32_t c = 0; p.windows && c < DrawcallLimitFix::SunWindowMaps::kCascades; ++c)
		lit.push_back(c < windowMaps.size() ? Bind::Published(windowMaps[c]) : Bind::Handle(p.null.index));
	dispatch("voxel-light", p.light, Impl::kLight, std::move(lit));
	dispatch("voxel-mip", p.mip, Impl::kMip, { constants, info, srv(p.radiance), uav(p.brickMip) });
	dispatch("voxel-sides", p.collect, Impl::kCollect, { constants, none, info, none, srv(p.sideStarts), none, uav(p.sides), none });
	dispatch("voxel-links", p.linkSides, Impl::kLinks, { constants, coords, info, map, none, srv(p.sides), none, uav(p.links) });
	dispatch("voxel-cones", p.walkCones, Impl::kCones, { constants, coords, info, map, srv(p.sides), srv(p.radiance), srv(p.brickMip), none, none, uav(p.cellBounce), uav(p.hitSpans), uav(p.hitWords), uav(p.hits) });
	dispatch("voxel-hits", p.sumHits, Impl::kHits, { constants, none, none, none, srv(p.sides), srv(p.radiance), srv(p.brickMip), srv(p.hitSpans), srv(p.hits), uav(p.cellBounce), none, none, none });
	static_assert(kSpreadRounds % 2 == 0);
	for (std::uint32_t round = 0; round < kSpreadRounds; ++round) {
		const bool back = round % 2 != 0;
		dispatch(std::format("voxel-spread-{}", round), p.spread, Impl::kSpread, { constants, coords, info, map, srv(p.sides), srv(p.links), srv(back ? p.cellSpread : p.cellBounce), uav(back ? p.cellBounce : p.cellSpread) });
	}
	p.readback->Bind(std::move(a_latchBlock), a_latch + kStampOffset);
	constexpr std::array<const char*, 2> kParts{ "voxel-hits-readback", "voxel-stats-readback" };
	for (std::uint32_t part = 0; part < kParts.size(); ++part) {
		std::string why;
		if (auto pass = p.readback->BufferPass(part, (part == 0 ? p.hitWords : p.statWords)->Graph(), why))
			a_builder.Add(kParts[part], FrameAnchors::PassKind::Copy, std::move(pass));
		else
			a_builder.Fail(why);
	}
}

void InteriorVoxels::Impl::Reset()
{
	serial = 0;
	cell = next = nullptr;
	wanted = {};
	filled = false;
	held = {};
	freeSlots = {};
	slotOfBrick = {};
	used = bricks = 0;
	share = 0.0f;
	for (std::uint32_t i = 0; i < slotCount; ++i)
		slots[i] = Slot{ .generation = slots[i].generation };
	slotCount = 0;
	slotOf.clear();
	sent.clear();
	averaged.assign(InteriorScene::kMaxTextures, false);
	textures = nullptr;
	emits = nullptr;
	emitsSent.clear();
	uploads->Forget();
	size.Observe({});
	hitRoom.Observe(0);
}

BrickWindow::Point InteriorVoxels::Impl::CameraBlocks() const
{
	const auto eye = Snapshot::FrameCamera::DrawnEye();
	BrickWindow::Point point;
	for (int a = 0; a < 3; ++a)
		point[a] = (eye[a] - cell->corner[a]) / kBlockSize;
	return point;
}

void InteriorVoxels::Impl::Begin(std::shared_ptr<const Cell> a_cell)
{
	cell = std::move(a_cell);
	window.Fit(cell->blocks, cell->bits.data(), kMaxBricks, kMostBricks);
	const auto most = window.Most();
	wanted.cap = std::min(most + most / 4 + 64, kMaxBricks);  // room for the bricks doors move into
	for (int a = 0; a < 3; ++a)
		wanted.dims[a] = static_cast<std::uint32_t>(window.Size()[a] * BrickWindow::kBlockBricks);
	size.Observe(wanted);
	if (!window.Whole())
		logger::info("[RadianceCascades] This interior is too large for one voxel grid; a grid of {} x {} x {} bricks follows the camera.", wanted.dims[0], wanted.dims[1], wanted.dims[2]);
	Restart();
}

// the grid from nothing, round the camera
void InteriorVoxels::Impl::Restart()
{
	next = nullptr;
	filled = false;
	held.assign(wanted.cap, {});
	freeSlots.clear();
	slotOfBrick.clear();
	used = bricks = 0;
	share = 0.0f;
	for (std::uint32_t i = 0; i < slotCount; ++i)
		slots[i] = Slot{ .generation = slots[i].generation };
	slotCount = 0;
	slotOf.clear();
	emitsSent.clear();
	averagesDirty = true;
	conesDirty = true;
	hitStage = HitStage::kCount;
	cb.SunOn = 0;
	window.Place(CameraBlocks());
}

std::array<int, 3> InteriorVoxels::Impl::CoordOf(std::uint32_t a_key) const
{
	const auto width = static_cast<std::uint32_t>(cell->blocks[0] * BrickWindow::kBlockBricks);
	const auto height = static_cast<std::uint32_t>(cell->blocks[1] * BrickWindow::kBlockBricks);
	return { static_cast<int>(a_key % width), static_cast<int>(a_key / width % height), static_cast<int>(a_key / (width * height)) };
}

bool InteriorVoxels::Impl::InWindow(const std::array<int, 3>& a_brick) const
{
	bool inside = true;
	for (int a = 0; a < 3; ++a) {
		const int from = a_brick[a] - window.First()[a] * BrickWindow::kBlockBricks;
		inside &= from >= 0 && from < window.Size()[a] * BrickWindow::kBlockBricks;
	}
	return inside;
}

const Brick* InteriorVoxels::Impl::BrickAt(const Cell& a_cell, std::uint32_t a_key) const
{
	const auto brick = CoordOf(a_key);
	if (!InWindow(brick))
		return nullptr;
	const auto& block = a_cell.grid[a_cell.At(brick[0] / 4, brick[1] / 4, brick[2] / 4)];
	return block ? block->Find(static_cast<std::uint32_t>((brick[0] & 3) + 4 * ((brick[1] & 3) + 4 * (brick[2] & 3)))) : nullptr;
}

// the grid's corner and size from the window's
void InteriorVoxels::Impl::PlaceGrid()
{
	cb.CutSides = 0;
	cb.BrickCap = wanted.cap;
	for (int a = 0; a < 3; ++a) {
		cb.GridOrigin[a] = cell->corner[a] + static_cast<float>(window.First()[a]) * kBlockSize;
		cb.GridDims[a] = wanted.dims[a];
		cb.CutSides |= ((window.CutBelow(a) ? 1u : 0u) | (window.CutAbove(a) ? 2u : 0u)) << (2 * a);
	}
}

Point3 InteriorVoxels::Impl::CornerOf(const std::uint32_t (&a_brick)[3]) const
{
	return { cb.GridOrigin[0] + static_cast<float>(a_brick[0]) * kBrickSize, cb.GridOrigin[1] + static_cast<float>(a_brick[1]) * kBrickSize, cb.GridOrigin[2] + static_cast<float>(a_brick[2]) * kBrickSize };
}

// gives every brick of the window a slot and sends what the gpu lacks; bricks that stay keep theirs with its light. Returns the box of the bricks that changed.
std::pair<Point3, Point3> InteriorVoxels::Impl::Sync(const Cell& a_cell)
{
	constexpr int kSide = BrickWindow::kBlockBricks;
	constexpr std::uint64_t kBrickBytes = kBrickCells * sizeof(uint);
	Point3 lo{ FLT_MAX, FLT_MAX, FLT_MAX };
	Point3 hi{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
	const auto touch = [&](const std::array<int, 3>& a_brick) {
		for (int a = 0; a < 3; ++a) {
			const float at = cell->corner[a] + static_cast<float>(a_brick[a]) * kBrickSize;
			lo[a] = std::min(lo[a], at);
			hi[a] = std::max(hi[a], at + kBrickSize);
		}
	};
	std::vector<std::uint8_t> fresh(wanted.cap, 0);
	std::vector<std::uint32_t> changed;
	std::vector<std::uint32_t> emptied;
	for (std::uint32_t slot = 0; slot < used; ++slot) {
		auto& entry = held[slot];
		if (entry.key == kNoBrick)
			continue;
		const auto* now = BrickAt(a_cell, entry.key);
		if (!now || (now != entry.brick && !(*now == *entry.brick))) {
			if (const auto at = CoordOf(entry.key); InWindow(at))
				touch(at);
			if (now)
				changed.push_back(slot);
		}
		entry.brick = now;
		if (now)
			continue;
		slotOfBrick.erase(entry.key);
		entry = {};
		emptied.push_back(slot);
		freeSlots.push_back(slot);
	}
	std::ranges::sort(freeSlots, std::greater{});  // the lowest is taken first

	const auto width = static_cast<std::uint32_t>(cell->blocks[0] * kSide);
	const auto height = static_cast<std::uint32_t>(cell->blocks[1] * kSide);
	const auto& first = window.First();
	const auto& span = window.Size();
	for (int z = first[2]; z < first[2] + span[2]; ++z) {
		for (int y = first[1]; y < first[1] + span[1]; ++y) {
			for (int x = first[0]; x < first[0] + span[0]; ++x) {
				const auto& block = a_cell.grid[a_cell.At(x, y, z)];
				for (std::uint64_t mask = block ? block->mask : 0; mask != 0; mask &= mask - 1) {
					const int bit = std::countr_zero(mask);
					const std::array<int, 3> at{ x * kSide + (bit & 3), y * kSide + ((bit >> 2) & 3), z * kSide + (bit >> 4) };
					const std::uint32_t key = static_cast<std::uint32_t>(at[0]) + width * (static_cast<std::uint32_t>(at[1]) + height * static_cast<std::uint32_t>(at[2]));
					if (slotOfBrick.contains(key) || (freeSlots.empty() && used == wanted.cap))
						continue;
					std::uint32_t slot = used;
					if (freeSlots.empty()) {
						++used;
					} else {
						slot = freeSlots.back();
						freeSlots.pop_back();
					}
					held[slot] = { key, block->Find(static_cast<std::uint32_t>(bit)) };
					slotOfBrick.emplace(key, slot);
					fresh[slot] = 1;
					changed.push_back(slot);
					touch(at);
				}
			}
		}
	}

	std::ranges::sort(changed);
	const auto send = [&](std::uint32_t a_target, std::array<uint, kBrickCells> Brick::* a_words) {
		for (const auto slot : changed)
			uploads->Write(a_target, slot * kBrickBytes, (held[slot].brick->*a_words).data(), kBrickBytes);
	};
	send(kToInfo, &Brick::info);
	for (const auto slot : emptied) {
		if (held[slot].key == kNoBrick)
			uploads->Zero(kToInfo, slot * kBrickBytes, kBrickBytes);
	}
	send(kToInstance, &Brick::instance);
	send(kToTint, &Brick::tint);

	std::vector<std::uint32_t> coords(used, kNoBrick);
	std::vector<std::uint32_t> starts(used);
	std::uint32_t total = 0;
	for (std::uint32_t slot = 0; slot < used; ++slot) {
		starts[slot] = total;
		const auto& entry = held[slot];
		if (entry.key == kNoBrick)
			continue;
		const auto at = CoordOf(entry.key);
		std::uint32_t packed = fresh[slot] ? kFreshBrick : 0u;
		for (int a = 0; a < 3; ++a)
			packed |= static_cast<std::uint32_t>(at[a] - first[a] * kSide) << (8 * a);
		coords[slot] = packed;
		total += entry.brick->sides;
	}
	uploads->Write(kToCoords, 0, coords.data(), coords.size() * sizeof(uint));
	uploads->Write(kToSideStarts, 0, starts.data(), starts.size() * sizeof(uint));
	cb.SideCount = std::min(total, wanted.cap * kBrickCells);
	bricks = static_cast<std::uint32_t>(slotOfBrick.size());
	cellsDirty = true;
	return { lo, hi };
}

// the bricks from lo to hi are new or not as they were; the lights reaching them and the sun trace again
void InteriorVoxels::Impl::Changed(const Point3& a_lo, const Point3& a_hi, bool a_new)
{
	for (std::uint32_t i = 0; i < slotCount; ++i) {
		auto& slot = slots[i];
		// a light hidden since the last move lacks the bricks of that one too
		slot.retracePending |= std::exchange(slot.slabPending, false);
		const float away = DistanceSquared(slot.traced, a_lo, a_hi);
		if (slot.key == 0 || away >= slot.tracedRadius * slot.tracedRadius)
			continue;
		// nothing new stands between the bricks that stayed and a light among them, and a light's own map sees past the grid
		const bool among = away > 0.0f && DistanceSquaredToGrid(slot.traced) == 0.0f;
		(a_new && (slot.mapTraced || among) ? slot.slabPending : slot.retracePending) = true;
	}
	sidesDirty = true;
	sunDirty = true;
}

void InteriorVoxels::Impl::Fill()
{
	PlaceGrid();
	Sync(*cell);
	uploads->Zero(kToStats, kStatClaimFails * sizeof(uint), sizeof(uint));
	filled = true;
	sidesDirty = true;
	bothDue = true;
	sunDirty = true;
}

// the bricks a moved door covered and those it covers now
void InteriorVoxels::Impl::Refresh()
{
	const auto [lo, hi] = Sync(*next);
	cell = std::exchange(next, nullptr);
	if (lo.x > hi.x)
		return;
	Changed(lo, hi, false);
	bothDue = true;
}

// a block on after the camera; the bricks the grid leaves give their room to those it moves onto
void InteriorVoxels::Impl::Slide(const BrickWindow::Step& a_step)
{
	constexpr std::uint32_t block = BrickWindow::kBlockBricks;
	window.Move(a_step);
	PlaceGrid();
	for (int a = 0; a < 3; ++a) {
		slabMin[a] = 0;
		slabMax[a] = cb.GridDims[a];
	}
	(a_step.up ? slabMin : slabMax)[a_step.axis] = a_step.up ? cb.GridDims[a_step.axis] - block : block;
	Sync(*cell);
	Changed(CornerOf(slabMin), CornerOf(slabMax), true);
}

// a texture's colour is averaged once, from its smallest mip; until then its meshes have the default one
void InteriorVoxels::Impl::TakeAverages(RenderGraph::RunGate& a_gate, std::uint32_t a_entry)
{
	std::vector<TextureJob> list;
	bool opened = false;
	sent.clear();
	const auto ready = std::ranges::partition(arrived, [this](const Arrival& a_arrival) { return a_arrival.key.serial != serial; });
	auto waiting = ready.size();
	while (waiting-- > 0 && list.size() < kFrameTextures) {
		auto arrival = std::move(arrived.back());
		arrived.pop_back();
		if (!arrival.binding.owner || arrival.key.index >= InteriorScene::kMaxTextures)
			continue;
		list.push_back({ arrival.binding.index, arrival.key.index, arrival.key.flags, 0 });
		averaged[arrival.key.index] = true;
		opened |= (arrival.key.flags >> 8) != 0;
		FrameAnchors::HoldForRun(arrival.binding.owner);
		sent.push_back(std::move(arrival));
	}
	if (list.empty())
		return;
	uploads->Write(kToTextureJobs, 0, list.data(), list.size() * sizeof(TextureJob));
	a_gate.OpenDispatch(a_entry + kAverage, static_cast<std::uint32_t>(list.size()));
	averagesDirty = true;
	// a cutout's texture says how much of it is open to the lights, the sun and the cones
	for (std::uint32_t i = 0; opened && i < slotCount; ++i)
		slots[i].retracePending = true;
	sunDirty |= opened;
	sidesDirty |= opened;
	bothDue |= opened;
}

// the rows the cells name: each mesh's texture and emission, those of a texture not averaged yet left out
void InteriorVoxels::Impl::TakeSurfaces(const InteriorScene::Block& a_block)
{
	const bool averages = std::exchange(averagesDirty, false);
	const auto known = [this](std::uint32_t a_texture) { return a_texture < averaged.size() && averaged[a_texture]; };
	if ((averages || a_block.textures != textures) && a_block.textures) {
		textures = a_block.textures;
		auto rows = *textures;
		for (auto& texture : rows)
			texture = known(texture) ? texture : InteriorScene::kNoTexture;
		uploads->Write(kToRowTextures, 0, rows.data(), rows.size() * sizeof(uint));
		cellsDirty = true;
	}
	if ((averages || a_block.emits != emits) && a_block.emits) {
		emits = a_block.emits;
		auto rows = *emits;
		for (auto& emit : rows) {
			if (emit.glow != InteriorScene::kNoTexture && !known(emit.glow & ~InteriorScene::kUntintedGlow))
				emit = {};
		}
		std::size_t first = 0;
		std::size_t end = rows.size();
		if (emitsSent.size() == rows.size()) {
			while (first < end && rows[first] == emitsSent[first])
				++first;
			while (end > first && rows[end - 1] == emitsSent[end - 1])
				--end;
		}
		uploads->Write(kToRowEmits, first * sizeof(InteriorScene::Emit), rows.data() + first, (end - first) * sizeof(InteriorScene::Emit));
		emitsSent = std::move(rows);
	}
}

// the spot shadow lights whose maps are drawn this frame: their slices and transforms (BSShadowFrustumLight::Render se 0x132d040 / ae 0x151aac0 / 1.7.104 0x1587a30)
void InteriorVoxels::Impl::TakeShadowMaps()
{
	maps.clear();
	DrawcallLimitFix::DrawnSpotShadowMaps(drawnMaps);
	for (const auto& drawn : drawnMaps)
		maps[drawn.light] = { drawn.slice, drawn.biasScale * LightLimitFix::LOCAL_SHADOW_DEPTH_BIAS, drawn.transform };
}

// a light gone from the scene for kKeepFrames frees its slot; the brick entries it leaves behind stop matching the slot's key
void InteriorVoxels::Impl::TakeLights()
{
	taken = outside = dropped = 0;
	for (std::uint32_t i = 0; i < slotCount; ++i)
		slots[i].seen = false;
	const auto& prepared = RenderGraph::Engine::Native::Scene::Current();
	if (prepared.valid && prepared.pointLights) {
		for (const auto& entry : prepared.pointLights->lights)
			TakeLight(entry);
	}
	std::uint32_t last = 0;
	for (std::uint32_t i = 0; i < slotCount; ++i) {
		auto& slot = slots[i];
		slot.missed = slot.seen ? 0 : slot.missed + 1;
		if (slot.key != 0 && slot.missed > kKeepFrames) {
			slotOf.erase(slot.light);
			slot = Slot{ .generation = slot.generation };
		}
		if (slot.key != 0)
			last = i + 1;
	}
	slotCount = last;
}

// every light in the cell, unlike llf's list: no distance dimming and no shadow-mask drop, so light off screen stays
void InteriorVoxels::Impl::TakeLight(const LightLimitFix::CapturedLight& a_light)
{
	auto data = a_light.data;
	const auto& p = a_light.position;
	if (DistanceSquaredToGrid(p) >= data.radius * data.radius) {
		++outside;
		return;
	}
	auto& effects11 = globals::features::effects11;
	if (effects11.enableEffect)
		effects11.OverridePointLightColor(data.color);
	data.positionWS.data = float3{ p.x, p.y, p.z };

	const auto [entry, added] = slotOf.try_emplace(a_light.light, kMaxLights);
	if (added) {
		std::uint32_t index = 0;
		while (index < slotCount && slots[index].key != 0)
			++index;
		if (index == kMaxLights) {
			slotOf.erase(entry);
			++dropped;
			return;
		}
		// the generation carries on, so a key from before never matches again
		const std::uint32_t generation = (slots[index].generation + 1) & ((1u << (32 - kSlotBits)) - 1);
		slots[index] = Slot{ .light = a_light.light, .generation = generation, .key = (generation << kSlotBits) | (index + 1), .retracePending = true };
		slotCount = std::max(slotCount, index + 1);
		entry->second = index;
	}
	auto& slot = slots[entry->second];
	if (slot.seen)
		return;
	slot.seen = true;
	slot.shadow = a_light.shadowLight;
	slot.data = data;
	slot.position = p;
	slot.coneNow = a_light.cone;
	const auto drawn = maps.find(a_light.light);
	slot.map = a_light.shadowLight && drawn != maps.end() ? drawn->second : ShadowMap{};
	++taken;
	// visibility is traced once per light and again only once it moves or reaches further; shadow lights count as dynamic in the engine even when placed (se 0x21efb0 / ae 0x26ec50 / 1.7.104 0x274390)
	// a shadow light traces again once its map is first there, so the engine's own shadow test replaces the voxel walk
	slot.retracePending |= p.GetDistance(slot.traced) > kRetraceDistance || data.radius - slot.tracedRadius > kRetraceDistance || (slot.map.slice != kNoMap && !slot.mapTraced);
}

// past a frame's share of traces the rest wait, and the first of them begins the next frame's
std::vector<Job> InteriorVoxels::Impl::QueueTraces(std::uint32_t& a_groups)
{
	std::vector<Job> queued;
	const std::uint32_t from = traceFrom;
	bool room = true;
	for (std::uint32_t i = 0; i < slotCount; ++i) {
		const std::uint32_t index = (from + i) % slotCount;
		if (slots[index].seen && !TraceLight(index, queued, a_groups) && std::exchange(room, false))
			traceFrom = index;
	}
	return queued;
}

// queues the trace a light is due; false where there is no room left for it
bool InteriorVoxels::Impl::TraceLight(std::uint32_t a_slot, std::vector<Job>& a_jobs, std::uint32_t& a_groups)
{
	auto& slot = slots[a_slot];
	// a light traced with its map never falls back to the voxel walk: it keeps its light until the map is drawn again
	const bool mapped = slot.map.slice != kNoMap;
	const bool waits = slot.mapTraced && !mapped;
	const bool due = slot.retracePending && !waits;
	const bool now = due && a_groups < kFrameGroups;
	// the bricks new to the grid wait for neither
	if (std::exchange(slot.slabPending, false) && !now) {
		QueueJob(a_slot, true, a_jobs, a_groups);
		slot.retracePending |= waits;
	}
	if (!now)
		return !due;
	slot.retracePending = false;
	slot.traced = slot.position;
	slot.tracedRadius = slot.data.radius;
	slot.mapTraced = mapped;
	slot.cone = slot.coneNow;
	conesDirty = true;
	QueueJob(a_slot, false, a_jobs, a_groups);
	return true;
}

// one group per brick in the box around the light's reach, or in the part of it the grid last moved onto
void InteriorVoxels::Impl::QueueJob(std::uint32_t a_slot, bool a_slab, std::vector<Job>& a_jobs, std::uint32_t& a_groups) const
{
	const auto& slot = slots[a_slot];
	std::uint32_t first[3];
	std::uint32_t span[3];
	for (int a = 0; a < 3; ++a) {
		const int lowest = static_cast<int>(a_slab ? slabMin[a] : 0);
		const int highest = static_cast<int>(a_slab ? slabMax[a] : cb.GridDims[a]) - 1;
		const float centre = slot.traced[a] - cb.GridOrigin[a];
		const int lo = std::clamp(static_cast<int>(std::floor((centre - slot.tracedRadius) / kBrickSize)), lowest, highest);
		const int hi = std::clamp(static_cast<int>(std::floor((centre + slot.tracedRadius) / kBrickSize)), lowest, highest);
		first[a] = static_cast<std::uint32_t>(lo);
		span[a] = static_cast<std::uint32_t>(hi - lo + 1);
	}
	a_jobs.push_back({
		.slot = a_slot,
		.key = slot.key,
		.groupStart = a_groups,
		.brickMin = first[0] | (first[1] << 8) | (first[2] << 16),
		.brickDims = span[0] | (span[1] << 8) | (span[2] << 16),
		.mapSlice = slot.map.slice,
		.mapBias = slot.map.bias,
		.radius = slot.tracedRadius,
		.mapTransform = slot.map.transform,
	});
	a_groups += span[0] * span[1] * span[2];
}

void InteriorVoxels::Impl::UploadLights()
{
	cb.LightCount = slotCount;
	std::vector<LightLimitFix::LightData> data(slotCount);
	std::vector<uint> keys(slotCount);
	std::vector<Cone> coneData(slotCount);
	for (std::uint32_t i = 0; i < slotCount; ++i) {
		data[i] = slots[i].data;
		keys[i] = slots[i].key;
		coneData[i] = slots[i].cone;
	}
	uploads->Write(kToLights, 0, data.data(), data.size() * sizeof(LightLimitFix::LightData));
	uploads->Write(kToSlotKeys, 0, keys.data(), keys.size() * sizeof(uint));
	// cones only change when a light is new or moves
	if (std::exchange(conesDirty, false))
		uploads->Write(kToCones, 0, coneData.data(), coneData.size() * sizeof(Cone));
}

// Interior Sun's light at every surface side, traced again when it turns on, the grid changes or it has moved a degree
bool InteriorVoxels::Impl::TraceSun(bool a_on)
{
	const bool wasOn = cb.SunOn != 0;
	cb.SunOn = a_on ? 1u : 0u;
	if (!a_on)
		return false;
	auto direction = -Snapshot::Core().dirLightDirection;
	direction.Unitize();
	if (wasOn && !sunDirty && direction.Dot(sunTraced) >= kSunRetraceCos)
		return false;
	sunTraced = direction;
	sunDirty = false;
	for (int a = 0; a < 3; ++a)
		cb.SunDirection[a] = direction[a];
	return true;
}

// Interior Sun's window maps with their cascades' transforms; a cascade without one maps every point to (-1, -1), outside the test
void InteriorVoxels::Impl::FindSunWindows()
{
	const auto drawn = cb.SunOn && windows ? DrawcallLimitFix::DrawnSunWindowMaps() : DrawcallLimitFix::SunWindowMaps{};
	cb.SunWindows = drawn.cascades;
	static_assert(sizeof(cb.SunWindowRows) == sizeof(drawn.transforms));
	std::memcpy(cb.SunWindowRows, drawn.transforms.data(), sizeof(cb.SunWindowRows));
	for (std::uint32_t i = 0; i < DrawcallLimitFix::SunWindowMaps::kCascades; ++i) {
		if (!(drawn.cascades & (1u << i)))
			cb.SunWindowRows[i * 4 + 3][0] = cb.SunWindowRows[i * 4 + 3][1] = -1.0f;
	}
}

bool InteriorVoxels::Impl::NeedsFullUpdate() const
{
	return bothDue || std::ranges::any_of(maps, [this](const auto& a_map) {
		const auto entry = slotOf.find(a_map.first);
		return entry != slotOf.end() && !(slots[entry->second].mapTraced && !slots[entry->second].retracePending);
	});
}

// traces the lights that are new or moved, then lights every surface cell, with last frame's gathered light
void InteriorVoxels::Impl::Relight(RenderGraph::RunGate& a_gate, std::uint32_t a_entry, const Input& a_input, bool a_count, const InteriorScene::Block& a_block)
{
	std::uint32_t groups = 0;
	TakeLights();
	const auto queued = QueueTraces(groups);
	UploadLights();
	if (!queued.empty()) {
		uploads->Write(kToJobs, 0, queued.data(), queued.size() * sizeof(Job));
		cb.JobCount = static_cast<std::uint32_t>(queued.size());
		cb.GroupsX = std::min(groups, kMaxGroups);
		a_gate.OpenDispatch(a_entry + kVisibility, cb.GroupsX, Groups(groups, kMaxGroups));
	}
	if (TraceSun(a_input.sunOn))
		a_gate.OpenDispatch(a_entry + kSun, used);
	FindSunWindows();
	cb.BounceScale = a_input.multiBounce;
	cb.Stats = a_count ? 1u : 0u;
	if (a_count) {
		uploads->Zero(kToStats, 0, kStatClaimFails * sizeof(uint));
		counting.emplace_back(stamp, Describe(a_block));
	}
	a_gate.OpenDispatch(a_entry + kLight, used);
}

// gathers the light arriving at every surface side from the cells as last lit
void InteriorVoxels::Impl::Gather(RenderGraph::RunGate& a_gate, std::uint32_t a_entry)
{
	bothDue = false;
	if (hitStage == HitStage::kCounted && !sidesDirty) {
		// what was gathered stands until there is room for the hits
		if (!countedWords)
			return;
		const auto* room = hitRoom.Adopted();
		if (*countedWords > kMaxHitWords) {
			hitStage = HitStage::kOff;
		} else if (const auto words = *countedWords + 4; room && *room >= words) {
			hitStage = HitStage::kWrite;
		} else {
			// a grid that moves needs a little more or less each time
			if (const auto* latest = hitRoom.Latest(); !latest || *latest < words)
				hitRoom.Observe(window.Whole() ? words : words + words / 8);
			return;
		}
	}
	const std::uint32_t groups = Groups(cb.SideCount, kSideThreads);
	a_gate.OpenDispatch(a_entry + kMip, used);
	if (groups == 0)
		return;
	if (std::exchange(sidesDirty, false)) {
		a_gate.OpenDispatch(a_entry + kCollect, used);
		a_gate.OpenDispatch(a_entry + kLinks, groups);
		hitStage = HitStage::kCount;
	}
	if (hitStage == HitStage::kReady) {
		a_gate.OpenDispatch(a_entry + kHits, groups);
	} else {
		cb.HitPass = hitStage == HitStage::kCount ? kHitsCount : (hitStage == HitStage::kWrite ? kHitsWrite : 0u);
		a_gate.OpenDispatch(a_entry + kCones, groups);
		if (hitStage == HitStage::kCount) {
			uploads->Zero(kToHitWords, 0, sizeof(uint));
			countStamp = stamp;
			countedWords.reset();
			hitStage = HitStage::kCounted;
		} else if (hitStage == HitStage::kWrite) {
			hitStage = HitStage::kReady;
		}
	}
	a_gate.OpenDispatch(a_entry + kSpread, groups);
}

// the newest counts the gpu has finished, without waiting on them
void InteriorVoxels::Impl::ReadBack(Stats& a_stats)
{
	std::uint32_t from = 0;
	if (const auto bytes = readback->Take(0, &from); hitStage == HitStage::kCounted && bytes.size() >= sizeof(uint) && from >= countStamp) {
		countedWords.emplace();
		std::memcpy(&*countedWords, bytes.data(), sizeof(uint));
	}
	const auto bytes = readback->Take(1, &from);
	while (!bytes.empty() && !counting.empty() && counting.front().first <= from) {
		if (counting.front().first == from) {
			std::vector<uint> counts(kStatWords);
			std::memcpy(counts.data(), bytes.data(), std::min(bytes.size(), kStatWords * sizeof(uint)));
			a_stats = std::move(counting.front().second);
			a_stats.bricks = counts[0];
			a_stats.surfaceCells = counts[1];
			a_stats.defaultAlbedo = counts[2];
			a_stats.unlitCells = counts[3];
			a_stats.claimFails = counts[kStatClaimFails];
			for (auto& entry : a_stats.lights) {
				entry.reach = counts[kStatSlots + entry.slot * 3];
				entry.visible = counts[kStatSlots + entry.slot * 3 + 1];
				entry.lit = counts[kStatSlots + entry.slot * 3 + 2];
			}
		}
		counting.pop_front();
	}
}

// the cpu's side of the counts, as it stands
InteriorVoxels::Stats InteriorVoxels::Impl::Describe(const InteriorScene::Block& a_block) const
{
	Stats now;
	for (int a = 0; a < 3; ++a) {
		now.grid[a] = cb.GridDims[a];
		now.origin[a] = cb.GridOrigin[a];
		now.cell[a] = static_cast<uint>(cell->blocks[a] * BrickWindow::kBlockBricks);
	}
	now.reach = window.Whole() ? 0.0f : window.Reach(CameraBlocks()) * kBlockSize;
	now.brickCap = wanted.cap;
	now.meshes = cell->meshes;
	now.triangles = cell->triangles;
	now.pendingTextures = a_block.pendingTextures + static_cast<uint>(arrived.size());
	now.taken = taken;
	now.outside = outside;
	now.dropped = dropped;
	const auto eye = Snapshot::FrameCamera::DrawnEye();
	for (std::uint32_t i = 0; i < slotCount; ++i) {
		const auto& slot = slots[i];
		if (slot.key == 0)
			continue;
		now.lights.push_back({
			.slot = i,
			.radius = slot.data.radius,
			.fade = slot.data.fade,
			.distance = eye.GetDistance(slot.traced),
			.height = slot.traced.z,
			.shadow = slot.shadow,
			.spot = slot.cone[1][3] != 0.0f,
		});
	}
	std::ranges::sort(now.lights, std::greater{}, &LightStat::radius);
	return now;
}

void InteriorVoxels::Update(bool a_active)
{
	auto& p = *impl;
	auto& scene = globals::features::radianceCascades.GetInteriorScene();
	const auto* block = a_active ? Snapshot::CurrentBlock<InteriorScene::Block>() : nullptr;
	failed = block && block->failed;
	if (!block || failed || block->serial != p.serial) {
		if (p.serial != 0)
			p.Reset();
		cover = {};
	}
	scene.Replies().Drain([&](DCLF::GpuTextures::Reply&& a_reply) { p.arrived.push_back({ InteriorScene::KeyOf(a_reply.cookie), std::move(a_reply.binding) }); });
	// a scene's first textures can be here ahead of the snapshot that names it
	const std::uint64_t oldest = block ? block->serial : p.lastSerial + 1;
	std::erase_if(p.arrived, [oldest](const Arrival& a_arrival) { return a_arrival.key.serial < oldest; });
	if (!block || failed)
		return;
	const std::uint64_t serial = p.serial = p.lastSerial = block->serial;
	auto voxels = scene.Voxels();
	if (!voxels || voxels->serial != serial || !block->textures || !block->emits || block->textures->size() < voxels->rows)
		return;
	if (!p.cell || voxels->corner != p.cell->corner) {
		p.Begin(std::move(voxels));
		cover = {};
	} else {
		if (p.window.Left(p.CameraBlocks())) {
			p.Restart();
			cover = {};
		}
		if (voxels != p.cell)
			p.next = std::move(voxels);
	}
}

bool InteriorVoxels::Commit(org::LatchBlock& a_latchBlock, RenderGraph::RunGate& a_gateBlock, std::uint32_t a_latch, std::uint32_t a_gate, const Input& a_input)
{
	auto& p = *impl;
	const auto run = RenderGraph::RunGate::Current();
	p.stamp = p.readback->Commit(run);
	a_latchBlock.WriteValue(run, a_latch + kStampOffset, org::RunReadback::Stamp{ .value = p.stamp });
	p.ReadBack(stats);
	const auto* block = Snapshot::CurrentBlock<InteriorScene::Block>();
	const bool count = std::exchange(statsWanted, false);
	if (!p.cell || !block || block->serial != p.serial)
		return false;
	if (p.uploads->Dropped()) {
		p.uploads->Forget();
		for (auto& arrival : p.sent) {
			p.averaged[arrival.key.index] = false;
			p.arrived.push_back(std::move(arrival));
		}
		p.sent.clear();
		p.Restart();
		cover = {};
	}
	if (const auto* adopted = p.size.Adopted(); !adopted || !(*adopted == p.wanted))
		return false;

	p.cb.Albedo = kAlbedo;
	p.cb.GroupsX = p.cb.JobCount = p.cb.HitPass = p.cb.Stats = 0;
	const bool lit = !a_input.halfRate || (globals::state->frameCount & 1u) == 0;
	bool placed = true;
	if (!p.filled) {
		if (p.next)
			p.cell = std::exchange(p.next, nullptr);
		p.Fill();
	} else if (p.next) {
		p.Refresh();
	} else {
		const bool settled = !p.sidesDirty && (p.hitStage == Impl::HitStage::kReady || p.hitStage == Impl::HitStage::kOff);
		const auto step = p.window.Follow(p.CameraBlocks());
		placed = lit && settled && step.axis >= 0;
		if (placed)
			p.Slide(step);
	}
	if (placed) {
		a_gateBlock.OpenDispatch(a_gate + Impl::kClearMap, 1);
		a_gateBlock.OpenDispatch(a_gate + Impl::kPlace, p.used);
	}
	p.TakeAverages(a_gateBlock, a_gate);
	p.TakeSurfaces(*block);
	if (std::exchange(p.cellsDirty, false))
		a_gateBlock.OpenDispatch(a_gate + Impl::kCells, p.used);

	p.TakeShadowMaps();
	const bool both = !a_input.halfRate || p.NeedsFullUpdate();
	if (both || lit)
		p.Relight(a_gateBlock, a_gate, a_input, count, *block);
	else
		statsWanted = count;
	if (both || !lit)
		p.Gather(a_gateBlock, a_gate);
	a_latchBlock.WriteValue(run, a_latch, p.cb);
	p.uploads->Commit();

	p.share = std::min(p.share + Snapshot::Current()->gameDelta / kShareSeconds, 1.0f);
	cover = p.window.Whole() ? Cover{ p.share, 0.0f } : Cover{ kCoverSlope * p.share, kCoverSlope / std::max(p.window.Reach(p.CameraBlocks()) * kBlockSize, 1.0f) };
	return true;
}

void InteriorVoxels::Executed()
{
	impl->uploads->Executed();
	impl->readback->Executed();
}

#pragma warning(pop)
