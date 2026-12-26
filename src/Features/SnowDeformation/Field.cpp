// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/SnowDeformation.h"

#include "Features/DrawcallLimitFix.h"
#include "Features/Skylighting.h"
#include "Features/Skylighting/ORGSkylighting.h"
#include "Features/SnowCover.h"
#include "Features/SnowDeformation/Values.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "RenderGraph/TextureUploads.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/Game.h"

#include <Render/LatchBlock.h>
#include <Render/RunReadback.h>

#include <deque>

using namespace SnowDeformationValues;

namespace
{
	constexpr const char* kClientId = "cs.snow-deformation";
	constexpr int32_t kOrder = 320;
	constexpr float kShoulder = 0.4f;
	constexpr float kChurn = 0.8f;
	constexpr float kRimNoise = 0.6f;
	constexpr float kSnowfallRefill = 0.05f;
	constexpr float kRainRefill = 0.05f;
	constexpr float kActiveEpsilon = 0.02f;
	constexpr float kFadeStartTiles = 11.5f;
	constexpr float kFadeEndTiles = 14.8f;
	constexpr float kReposeRate = 0.1f;
	constexpr float kReposeSlope = 1.19175f;
	constexpr float kSnowfallReposeRate = 0.2f;
	constexpr float kSnowfallReposeSlope = 0.57735f;
	constexpr float kProbeSpan = 0.5f;
	constexpr float kMaxSink = 64.0f;
	constexpr uint64_t kCapRefreshFrames = 1024;
	constexpr uint64_t kBlanketRetryFrames = 60;
	constexpr int32_t kFlagFresh = 1;
	constexpr int32_t kFlagClear = 2;
	constexpr int32_t kFlagSeed = 4;
	constexpr uint32_t kActiveMap = 1;
	constexpr uint32_t kShadowMap = 2;

	struct alignas(16) UpdateParams
	{
		float4 Control;
		float4 Shape;
		float4 Options;
		float4 EyeOffset;
		float4 Probe;
		int32_t OriginCell[4];
		int32_t BlanketCell[4];
		float4 BlanketShape;
		float4 BlanketFade;
		float4 Coarse;
		float4 SurfaceKeep;
		float4 Stamps[SnowDeformation::kMaxStamps];
		float4 StampShape[SnowDeformation::kMaxStamps];
		float4 StampMotion[SnowDeformation::kMaxStamps];
		float4 StampSurface[SnowDeformation::kMaxStamps];
		float4 StampBounds[SnowDeformation::kMaxStamps];
	};
	STATIC_ASSERT_ALIGNAS_16(UpdateParams);

	/** @brief The blanket's fade as scale and bias on the distance from its centre, zero without a blanket. */
	float4 BlanketFadeConstants(bool a_valid, const RE::NiPoint3& a_centre, double a_originX, double a_originY)
	{
		if (!a_valid) {
			return {};
		}
		constexpr float scale = -1.0f / (kBlanketFadeEnd - kBlanketFadeStart);
		return { static_cast<float>(static_cast<double>(a_centre.x) - a_originX), static_cast<float>(static_cast<double>(a_centre.y) - a_originY), scale, 1.0f - kBlanketFadeStart * scale };
	}

	struct TileEntry
	{
		int32_t packed = 0;
		int32_t tileX = 0;
		int32_t tileY = 0;
		int32_t pad = 0;
	};
	static_assert(sizeof(TileEntry) == 16);

	static_assert(std::tuple_size_v<decltype(Snapshot::CoreFrame::water)> == 49);

	// Mirrors SnowWorld in UpdateParams.hlsli
	struct alignas(16) World
	{
		SnowCover::PerFrame snowCover;
		Skylighting::SkylightingCB skylighting;
		int32_t waterCell[4];
		float4 waterHeights[13];
	};
	static_assert(sizeof(World) == sizeof(SnowCover::PerFrame) + sizeof(Skylighting::SkylightingCB) + 14 * 16);

	using ShaderBindings::Handle;

	// SNOW_COPY_RESOURCES order
	struct CopyBlock
	{
		Handle source, before, tiles;
	};

	// SNOW_UPDATE_RESOURCES order
	struct UpdateBlock
	{
		SharedConstants::Handles shared;
		Handle snowMap, placedWater, probes, blanket, before, coarse, land, field, linearSampler, fieldSampler, params, world, tiles;
	};

	// SNOW_PROBE_RESOURCES order
	struct ProbeBlock
	{
		SharedConstants::Handles shared;
		Handle field, blanket, depths, fieldSampler, params;
	};

	// SNOW_BLANKET_RESOURCES order
	struct BlanketBlock
	{
		SharedConstants::Handles shared;
		Handle land, snowMap, placedWater, probes, blanket, linearSampler, params, world;
	};

	enum GateEntry : uint32_t
	{
		kClear,
		kCopy = kClear + SnowDeformation::kLevels,
		kUpdate = kCopy + SnowDeformation::kLevels,
		kProbe = kUpdate + SnowDeformation::kLevels,
		kBlanket,
		kGateEntries
	};

	constexpr uint32_t Aligned(size_t a_bytes) { return static_cast<uint32_t>((a_bytes + 255) & ~size_t{ 255 }); }
	constexpr uint32_t kTileBytes = SnowDeformation::kMaxTileEntries * sizeof(TileEntry);
	constexpr uint32_t ParamsOffset(uint32_t a_level) { return a_level * Aligned(sizeof(UpdateParams)); }
	constexpr uint32_t TilesOffset(uint32_t a_level) { return ParamsOffset(SnowDeformation::kLevels) + a_level * Aligned(kTileBytes); }
	constexpr uint32_t kWorldOffset = TilesOffset(SnowDeformation::kLevels);
	constexpr uint32_t kStampOffset = kWorldOffset + Aligned(sizeof(World));
	constexpr uint32_t kLatchBytes = kStampOffset + sizeof(org::RunReadback::Stamp);

	struct ClientKey
	{
		uint32_t map = 0;
		bool operator==(const ClientKey&) const = default;
	};

	int32_t OriginTexel(int32_t a_tile) { return static_cast<int32_t>((static_cast<uint32_t>(a_tile) & (SnowDeformation::kSlots - 1)) * SnowDeformation::kTileTexels); }

	std::unique_ptr<GraphResources::Texture2D> MakeMap(uint32_t a_size, DXGI_FORMAT a_format, std::string_view a_name, GraphResources::Lifetime a_lifetime)
	{
		const D3D11_TEXTURE2D_DESC desc{ .Width = a_size, .Height = a_size, .MipLevels = 1, .ArraySize = 1, .Format = a_format, .SampleDesc = { .Count = 1 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
		GraphResources::Options options{ .lifetime = a_lifetime };
		if (a_lifetime == GraphResources::Lifetime::Persistent)
			options.birth = RenderGraph::Frame::Birth::Zero();
		return std::make_unique<GraphResources::Texture2D>(desc, std::string(a_name), options);
	}
}

struct SnowDeformation::Pass
{
	struct ProbeFrame
	{
		uint32_t stamp = 0;
		std::vector<RE::FormID> owners;
	};

	std::array<std::unique_ptr<GraphResources::Texture2D>, kLevels> fields;
	std::unique_ptr<GraphResources::Texture2D> before;
	std::unique_ptr<GraphResources::Texture2D> blanketMap;
	std::unique_ptr<GraphResources::Texture2D> land;
	std::unique_ptr<GraphResources::StructuredBuffer> depths;
	RenderGraph::Programs::Fixed<ComputeProgram> copy, update, probe, blanketProgram;
	std::shared_ptr<org::OwnedDescriptorBinding> linearSampler, fieldSampler;
	std::shared_ptr<org::LatchBlock> latch;
	std::shared_ptr<RenderGraph::RunGate> gate;
	std::shared_ptr<RenderGraph::TextureUploads> uploads;
	std::shared_ptr<org::RunReadback> readback;
	RenderGraph::Frame::Observed<uint32_t> snowMap{ "SnowDeformation.SnowMap" };
	RenderGraph::Frame::DeclaredClient client;

	// The frame's values, written into the latch by the commit.
	std::array<UpdateParams, kLevels> params{};
	std::array<std::array<TileEntry, kMaxTileEntries>, kLevels> tiles{};
	std::array<uint32_t, kLevels> tileCount{};
	World world{};
	uint32_t probes = 0;
	bool blanket = false;
	bool staged = false;
	std::deque<ProbeFrame> probeFrames;

	void StageWorld(bool a_snowCover);
	void Declare(FrameAnchors::ClientDesc& a_client, uint32_t a_snowMap);
};

SnowDeformation::SnowDeformation() = default;
SnowDeformation::~SnowDeformation() = default;

void SnowDeformation::Pass::StageWorld(bool a_snowCover)
{
	world = {};
	const auto* snow = globals::features::snowCover.loaded ? Snapshot::CurrentBlock<SnowCover::Block>() : nullptr;
	if (a_snowCover && snow)
		world.snowCover = snow->perFrame;
	if (const auto& skylighting = globals::features::skylighting; skylighting.loaded && skylighting.worldSettings)
		world.skylighting = *skylighting.worldSettings;
	const auto& core = Snapshot::Core();
	world.waterCell[0] = core.waterCell[0];
	world.waterCell[1] = core.waterCell[1];
	auto* heights = &world.waterHeights[0].x;
	for (size_t i = 0; i < core.water.size(); ++i)
		heights[i] = core.water[i].w;
	if (snow)
		snowMap.Observe(snow->map);
}

void SnowDeformation::Pass::Declare(FrameAnchors::ClientDesc& a_client, uint32_t a_snowMap)
{
	using namespace RenderGraph::AnchorPasses;
	const bool snow = globals::features::snowCover.loaded;
	const auto map = snow ? Bind::Published(SnowCover::MapIds()[a_snowMap]) : Bind::Unused();
	const auto placedWater = snow ? Bind::Published(IceCover::PLACED_WATER_ID) : Bind::Unused();
	const auto sky = globals::features::skylighting.loaded ? Bind::Published(ORGSkylighting::kProbeArrayId) : Bind::Unused();
	const auto linear = Bind::Handle(linearSampler->Index());
	const auto wrap = Bind::Handle(fieldSampler->Index());

	Builder builder(FrameAnchors::Anchor::EarlyPrepass, kClientId, kOrder + 1, latch, gate);
	for (uint32_t i = 0; i < kLevels; ++i)
		builder.Add(ClearOf(i == 0 ? "clear" : "clear-far", *fields[i], {}, kClear + i));
	for (uint32_t i = kLevels; i-- > 0;) {
		const std::string suffix = i == 0 ? "" : "-far";
		builder.Add(Dispatch{ .name = "copy" + suffix,
			.program = copy.Get(),
			.bindings = { Bind::Srv(*fields[i]), Bind::Uav(*before), Bind::Constants(TilesOffset(i)) },
			.gate = kCopy + i });
		builder.Add(Dispatch{ .name = "update" + suffix,
			.program = update.Get(),
			.bindings = { Bind::Shared(), map, placedWater, sky, Bind::Srv(*blanketMap), Bind::Srv(*before), i == 0 ? Bind::Srv(*fields[1]) : Bind::Unused(), Bind::Srv(*land),
				Bind::Uav(*fields[i]), linear, wrap, Bind::Constants(ParamsOffset(i)), Bind::Constants(kWorldOffset), Bind::Constants(TilesOffset(i)) },
			.gate = kUpdate + i,
			.mayNotWrite = true });
	}
	builder.Add(Dispatch{ .name = "probe",
		.program = probe.Get(),
		.bindings = { Bind::Shared(), Bind::Srv(*fields[0]), Bind::Srv(*blanketMap), Bind::Uav(*depths), wrap, Bind::Constants(ParamsOffset(0)) },
		.gate = kProbe,
		.mayNotWrite = true });
	readback->Bind(latch, kStampOffset);
	std::string why;
	if (auto pass = readback->BufferPass(0, depths->Graph(), why))
		builder.Add("probe-readback", FrameAnchors::PassKind::Copy, std::move(pass));
	else
		builder.Fail(why);
	builder.Add(Dispatch{ .name = "blanket",
		.program = blanketProgram.Get(),
		.bindings = { Bind::Shared(), Bind::Srv(*land), map, placedWater, sky, Bind::Uav(*blanketMap), linear, Bind::Constants(ParamsOffset(0)), Bind::Constants(kWorldOffset) },
		.gate = kBlanket,
		.mayNotWrite = true });

	a_client.id = kClientId;
	a_client.passes = builder.TakeOrFatal("Snow Deformation");
	a_client.passes.insert(a_client.passes.begin(), uploads->Pass("cs.snow-deformation.upload", FrameAnchors::Anchor::EarlyPrepass, kOrder));
	a_client.sharedConstants = true;
	a_client.gates = { gate };
	a_client.registerResources = [this](org::RenderGraph& a_graph) {
		for (const auto* texture : { fields[0].get(), fields[1].get(), before.get(), blanketMap.get(), land.get() })
			texture->Register(a_graph);
		depths->Register(a_graph);
	};
	a_client.commit = [](const FrameAnchors::Point&) { globals::features::snowDeformation.CommitField(); };
	a_client.executed = [this](const FrameAnchors::Point&) {
		uploads->Executed();
		readback->Executed();
	};
	a_client.active = [this] {
		const auto& levels = globals::features::snowDeformation.levels;
		return staged || uploads->Pending() || std::ranges::any_of(levels, &Level::clearPending);
	};
}

void SnowDeformation::SetupResources()
{
	using GraphResources::Lifetime;
	using ShaderBindings::SamplerPreset;
	pass = std::make_unique<Pass>();
	auto& p = *pass;
	p.fields[0] = MakeMap(kTexels, DXGI_FORMAT_R32_FLOAT, kFieldId, Lifetime::Persistent);
	p.fields[1] = MakeMap(kTexels, DXGI_FORMAT_R32_FLOAT, kFieldCoarseId, Lifetime::Persistent);
	p.before = MakeMap(kTexels, DXGI_FORMAT_R32_FLOAT, "SnowDeformation::FieldBefore", Lifetime::Transient);
	p.blanketMap = MakeMap(kBlanketTexels, DXGI_FORMAT_R32_FLOAT, kBlanketId, Lifetime::Persistent);
	p.land = MakeMap(kBlanketTexels, DXGI_FORMAT_R32G32B32A32_FLOAT, kBlanketLandId, Lifetime::Persistent);
	for (const auto* texture : { p.fields[0].get(), p.fields[1].get(), p.blanketMap.get(), p.land.get() })
		PublishedResources::Publish(*texture);
	const D3D11_BUFFER_DESC depths{ .ByteWidth = kMaxStamps * sizeof(float2), .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, .MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, .StructureByteStride = sizeof(float2) };
	p.depths = std::make_unique<GraphResources::StructuredBuffer>(depths, kMaxStamps, "SnowDeformation::ProbeDepths", GraphResources::Options{ .lifetime = Lifetime::Persistent });

	std::vector<std::pair<std::wstring, std::wstring>> defines;
	if (globals::features::snowCover.loaded)
		defines.emplace_back(L"SNOW_COVER", L"1");
	if (globals::features::skylighting.loaded)
		defines.emplace_back(L"SKYLIGHTING", L"1");
	const auto queue = [](const char* a_source, uint32_t a_words, std::vector<std::pair<std::wstring, std::wstring>> a_defines) {
		return RenderGraph::Programs::Queue("SnowDeformation", ComputeProgram::Desc{ .source = a_source, .constantWords = a_words, .defines = std::move(a_defines) });
	};
	p.copy = queue("SnowDeformation/SnowDeformationCopyCS.hlsl", ShaderBindings::Words<CopyBlock>(), {});
	p.update = queue("SnowDeformation/SnowDeformationUpdateCS.hlsl", ShaderBindings::Words<UpdateBlock>(), defines);
	p.probe = queue("SnowDeformation/SnowDeformationProbeCS.hlsl", ShaderBindings::Words<ProbeBlock>(), {});
	p.blanketProgram = queue("SnowDeformation/SnowDeformationBlanketCS.hlsl", ShaderBindings::Words<BlanketBlock>(), defines);
	p.linearSampler = std::make_shared<org::OwnedDescriptorBinding>(ShaderBindings::Sampler(SamplerPreset::LinearClamp));
	p.fieldSampler = std::make_shared<org::OwnedDescriptorBinding>(ShaderBindings::Sampler(SamplerPreset::LinearWrap));
	p.latch = RenderGraph::MakeLatch("cs.snow-deformation.latch", kLatchBytes);
	p.gate = RenderGraph::RunGate::Create("cs.snow-deformation.gate", kGateEntries);
	p.uploads = RenderGraph::TextureUploads::Create("Snow Deformation", { p.land->Graph() });
	p.readback = org::RunReadback::Create("SnowDeformation::ProbeReadback", { static_cast<uint32_t>(kMaxStamps * sizeof(float2)) }, RenderGraph::FatalHandler("Snow Deformation"));
	p.client = RenderGraph::Frame::DeclareClient<ClientKey>(
		kClientId, RenderGraph::Frame::DependsOn(p.snowMap.Var()),
		[&p](const RenderGraph::Frame::Inputs& a_in) -> std::optional<ClientKey> {
			const auto* map = p.snowMap.Get(a_in);
			return ClientKey{ map ? *map : 0 };
		},
		[&p](const ClientKey& a_key, FrameAnchors::ClientDesc& a_client) {
			p.Declare(a_client, a_key.map);
			return true;
		});

	for (uint32_t i = 0; i < kLevels; ++i) {
		auto& level = levels[i];
		level.cellSize = kCellSize * (i == 0 ? 1.0f : kCoarseScale);
		level.tileSize = level.cellSize * static_cast<float>(kTileTexels);
		level.fadeStart = kFadeStartTiles * level.tileSize;
		level.fadeEnd = kFadeEndTiles * level.tileSize;
	}
	constexpr size_t count = static_cast<size_t>(kBlanketTexels) * kBlanketTexels;
	blanketLand.assign(count, { 0.0f, -1.0f, 1.0f, 0.0f });
	blanketOwner.assign(count, { std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::min() });
	blanketRetry.assign(count, 0);
	blanketCapFrame.assign(count, 0);
}

void SnowDeformation::CommitField()
{
	auto& p = *pass;
	const auto run = RenderGraph::RunGate::Current();
	p.uploads->Commit();
	const org::RunReadback::Stamp stamp{ .value = p.readback->Commit(run) };
	p.latch->WriteValue(run, kStampOffset, stamp);
	for (uint32_t i = 0; i < kLevels; ++i) {
		if (std::exchange(levels[i].clearPending, false))
			p.gate->OpenDispatch(kClear + i, 1);
	}
	if (!std::exchange(p.staged, false))
		return;

	p.latch->WriteValue(run, kWorldOffset, p.world);
	constexpr uint32_t copyBlocks = (kTileTexels + 2 + 7) / 8;
	constexpr uint32_t updateBlocks = kTileTexels / 8;
	for (uint32_t i = 0; i < kLevels; ++i) {
		p.latch->WriteValue(run, ParamsOffset(i), p.params[i]);
		if (const uint32_t count = p.tileCount[i]) {
			p.latch->Write(run, TilesOffset(i), std::as_bytes(std::span(p.tiles[i]).first(count)));
			p.gate->OpenDispatch(kCopy + i, copyBlocks * copyBlocks, count);
			p.gate->OpenDispatch(kUpdate + i, updateBlocks * updateBlocks, count);
		}
	}
	if (p.probes > 0) {
		p.gate->OpenDispatch(kProbe, (p.probes + 63) / 64);
		p.probeFrames.push_back({ stamp.value, { probeOwners.begin(), probeOwners.begin() + p.probes } });
	}
	if (p.blanket) {
		p.gate->OpenDispatch(kBlanket, kBlanketTexels / 8, kBlanketTexels / 8);
		blanketTextureCentre = blanketCentre;
		blanketTextureValid = true;
	}
}

void SnowDeformation::ClearLevel(Level& a_level)
{
	a_level.slots = {};
	a_level.windowValid = false;
	a_level.prevValid = false;
	a_level.anyActive = false;
	a_level.clearPending = true;
	landActivityDirty = true;
}

void SnowDeformation::ClearField()
{
	for (auto& level : levels)
		ClearLevel(level);
	windowValid = false;
	if (pass)
		pass->probeFrames.clear();
}

void SnowDeformation::PublishLandActivity()
{
	using SnowDeformationLand::LandLevels;
	landActivityDirty = false;
	auto activity = std::make_shared<LandActivity>();
	for (const auto& level : levels) {
		for (const auto& slot : level.slots) {
			if (!slot.active)
				continue;
			const double left = static_cast<double>(slot.tileX) * level.tileSize, bottom = static_cast<double>(slot.tileY) * level.tileSize;
			for (int32_t y = FloorDiv(bottom - level.cellSize, LandLevels::kCell); y <= FloorDiv(bottom + level.tileSize + level.cellSize, LandLevels::kCell); ++y) {
				for (int32_t x = FloorDiv(left - level.cellSize, LandLevels::kCell); x <= FloorDiv(left + level.tileSize + level.cellSize, LandLevels::kCell); ++x)
					activity->cells.set(LandLevels::IndexOf(x, y));
			}
		}
	}
	std::scoped_lock lock(stampLock);
	landActivity = activity->cells.any() ? std::move(activity) : nullptr;
	landBlanket = blanketActive;
}

void SnowDeformation::UpdateLevel(uint32_t a_index, const Block& a_block, float a_decay, const float4& a_surfaceKeep, float a_deltaTime, bool a_probing)
{
	auto& level = levels[a_index];
	const bool fine = a_index == 0;
	const Level* coarse = fine ? &levels[1] : nullptr;

	const int32_t tileX = FloorDiv(a_block.position.x, level.tileSize);
	const int32_t tileY = FloorDiv(a_block.position.y, level.tileSize);
	if (!level.windowValid || std::abs(tileX - level.windowTileX) > kWindowTiles || std::abs(tileY - level.windowTileY) > kWindowTiles)
		ClearLevel(level);
	level.prevValid = level.windowValid;
	level.prevTileX = level.windowTileX;
	level.prevTileY = level.windowTileY;
	level.windowValid = true;
	level.windowTileX = tileX;
	level.windowTileY = tileY;

	auto& entries = pass->tiles[a_index];
	std::array<int16_t, kSlots * kSlots> entryOfSlot;
	entryOfSlot.fill(-1);
	uint32_t entryCount = 0;
	auto setEntry = [&](uint32_t a_slot, int32_t a_flags) {
		const auto& slot = level.slots[a_slot];
		int16_t index = entryOfSlot[a_slot];
		if (index < 0) {
			index = static_cast<int16_t>(entryCount++);
			entryOfSlot[a_slot] = index;
		}
		auto& entry = entries[index];
		entry.packed = static_cast<int32_t>(a_slot & (kSlots - 1)) | static_cast<int32_t>((a_slot / kSlots) << 8) | (a_flags << 16);
		entry.tileX = slot.tileX;
		entry.tileY = slot.tileY;
	};
	auto slotIndex = [](int32_t a_tileX, int32_t a_tileY) {
		return (static_cast<uint32_t>(a_tileY) & (kSlots - 1)) * kSlots + (static_cast<uint32_t>(a_tileX) & (kSlots - 1));
	};
	auto inWindow = [](int32_t a_tileX, int32_t a_tileY, int32_t a_centreX, int32_t a_centreY) {
		return std::abs(a_tileX - a_centreX) <= kWindowTiles && std::abs(a_tileY - a_centreY) <= kWindowTiles;
	};

	for (uint32_t i = 0; i < level.slots.size(); ++i) {
		auto& slot = level.slots[i];
		if (!slot.active)
			continue;
		slot.bound *= a_decay;
		if (!inWindow(slot.tileX, slot.tileY, tileX, tileY) || slot.bound < kActiveEpsilon) {
			setEntry(i, kFlagClear);
			slot.active = false;
			slot.bound = 0.0f;
			landActivityDirty = true;
		} else if (a_decay < 1.0f) {
			setEntry(i, 0);
		}
	}

	const bool seeding = coarse && coarse->windowValid && coarse->anyActive;
	if (seeding) {
		constexpr int32_t ratio = static_cast<int32_t>(kCoarseScale);
		for (const auto& coarseSlot : coarse->slots) {
			if (!coarseSlot.active)
				continue;
			for (int32_t fy = coarseSlot.tileY * ratio; fy < (coarseSlot.tileY + 1) * ratio; ++fy) {
				for (int32_t fx = coarseSlot.tileX * ratio; fx < (coarseSlot.tileX + 1) * ratio; ++fx) {
					if (!inWindow(fx, fy, tileX, tileY) || (level.prevValid && inWindow(fx, fy, level.prevTileX, level.prevTileY)))
						continue;
					const uint32_t index = slotIndex(fx, fy);
					auto& slot = level.slots[index];
					if (slot.active)
						continue;
					slot = { fx, fy, coarseSlot.bound, true };
					setEntry(index, kFlagFresh | kFlagSeed);
					landActivityDirty = true;
				}
			}
		}
	}

	auto& updateParams = pass->params[a_index];
	updateParams = {};
	const double originX = static_cast<double>(tileX) * level.tileSize;
	const double originY = static_cast<double>(tileY) * level.tileSize;
	const float carve = blanketActive ? blanketHeight : 0.0f;
	const bool firmRoads = a_block.settings.FirmRoads && blanketActive && !roadTextures.empty();

	for (uint32_t i = 0; i < frameStampCount; ++i) {
		const auto& stamp = frameStamps[i];
		const float snow = stampSnow[i];
		const float reach = stampReach[i];
		const float localX = static_cast<float>(stamp.x - originX);
		const float localY = static_cast<float>(stamp.y - originY);
		const float lowX = localX + std::min(0.0f, -stamp.motionX) - reach;
		const float lowY = localY + std::min(0.0f, -stamp.motionY) - reach;
		const float highX = localX + std::max(0.0f, -stamp.motionX) + reach;
		const float highY = localY + std::max(0.0f, -stamp.motionY) + reach;
		const bool wade = stamp.kind == kKindWade;
		const float stampCarve = wade ? std::max(carve - stamp.clearance, 0.0f) : carve;
		const float stampBound = stamp.kind == kKindMelt ? std::max(-stamp.rim, 2.0f * kActiveEpsilon) : std::max(stamp.depth * (1.0f + kChurn) * snow + stampCarve, stamp.rim * (1.0f + kRimNoise) * snow);

		updateParams.Stamps[i] = float4{ localX, localY, stamp.radius, stamp.depth };
		updateParams.StampShape[i] = float4{ stamp.forwardX, stamp.forwardY, stamp.halfWidth, stamp.rim };
		updateParams.StampMotion[i] = float4{ stamp.motionX, stamp.motionY, stamp.vanillaSnow, carve };
		const float stampKind = stamp.kind == kKindMelt ? 1.0f : (stamp.ground != kGroundNone ? 1.0f + static_cast<float>(stamp.ground) : 0.0f);
		updateParams.StampSurface[i] = float4{ stamp.landZ, stamp.normalZ, stampKind, wade ? 1.0f + stamp.clearance : 0.0f };
		updateParams.StampBounds[i] = float4{ lowX, lowY, highX, highY };

		const int32_t tx0 = std::max(FloorDiv(lowX, level.tileSize), -kWindowTiles);
		const int32_t tx1 = std::min(FloorDiv(highX, level.tileSize), kWindowTiles);
		const int32_t ty0 = std::max(FloorDiv(lowY, level.tileSize), -kWindowTiles);
		const int32_t ty1 = std::min(FloorDiv(highY, level.tileSize), kWindowTiles);
		for (int32_t ty = ty0; ty <= ty1; ++ty) {
			for (int32_t tx = tx0; tx <= tx1; ++tx) {
				const int32_t absoluteX = tileX + tx;
				const int32_t absoluteY = tileY + ty;
				const uint32_t index = slotIndex(absoluteX, absoluteY);
				auto& slot = level.slots[index];
				if (slot.active && slot.tileX == absoluteX && slot.tileY == absoluteY) {
					slot.bound = std::max(slot.bound, stampBound);
					const int16_t existing = entryOfSlot[index];
					setEntry(index, existing >= 0 ? (entries[existing].packed >> 16) & (kFlagFresh | kFlagSeed) : 0);
				} else {
					slot = { absoluteX, absoluteY, stampBound, true };
					setEntry(index, seeding ? (kFlagFresh | kFlagSeed) : kFlagFresh);
					landActivityDirty = true;
				}
			}
		}
	}

	const auto& skylighting = globals::features::skylighting;
	const bool skylit = a_block.snowCover && skylighting.loaded && skylighting.worldSettings;
	const RE::NiPoint3 eye = skylit ? skylighting.worldEye : RE::NiPoint3{};
	const double coarseOriginX = coarse ? static_cast<double>(coarse->windowTileX) * coarse->tileSize : 0.0;
	const double coarseOriginY = coarse ? static_cast<double>(coarse->windowTileY) * coarse->tileSize : 0.0;

	updateParams.Control = float4{ a_decay, static_cast<float>(frameStampCount), level.cellSize, kShoulder };
	updateParams.Shape = float4{ kRimWidth, kRimNoise, kChurn, std::lerp(kReposeSlope, kSnowfallReposeSlope, a_block.snowfall) };
	// The repose rates are per step at 60 fps. Scale by frame time so print walls slump at the same speed at any
	// frame rate and hold still while the game is paused; 1 is the stable limit of the four-neighbour relaxation.
	const float reposeStep = std::clamp(std::lerp(kReposeRate, kSnowfallReposeRate, a_block.snowfall) * a_deltaTime * 60.0f, 0.0f, 1.0f);
	updateParams.Options = float4{ a_block.snowCover ? 1.0f : 0.0f, skylit ? 1.0f : 0.0f, seeding ? 1.0f : 0.0f, reposeStep };
	updateParams.EyeOffset = float4{ static_cast<float>(originX - eye.x), static_cast<float>(originY - eye.y), -eye.z, 0.0f };
	updateParams.Probe = float4{ level.tileSize * 0.5f, level.fadeStart, 1.0f / (level.fadeEnd - level.fadeStart), kProbeSpan };
	updateParams.OriginCell[0] = tileX * static_cast<int32_t>(kTileTexels);
	updateParams.OriginCell[1] = tileY * static_cast<int32_t>(kTileTexels);
	updateParams.OriginCell[2] = coarse ? OriginTexel(coarse->windowTileX) : 0;
	updateParams.OriginCell[3] = coarse ? OriginTexel(coarse->windowTileY) : 0;
	updateParams.BlanketCell[0] = blanketMinX;
	updateParams.BlanketCell[1] = blanketMinY;
	updateParams.BlanketShape = float4{ blanketHeight, firmRoads ? 1.0f : 0.0f, blanketActive ? 1.0f : 0.0f, 0.0f };
	updateParams.SurfaceKeep = a_surfaceKeep;
	// the texture these passes read is the one built last frame, around its own centre
	updateParams.BlanketFade = BlanketFadeConstants(blanketActive && blanketTextureValid, blanketTextureCentre, originX, originY);
	updateParams.Coarse = float4{ static_cast<float>(originX - coarseOriginX), static_cast<float>(originY - coarseOriginY), coarse ? 1.0f / coarse->cellSize : 0.0f, a_deltaTime };

	pass->tileCount[a_index] = entryCount;
	if (fine)
		pass->probes = a_probing && entryCount > 0 ? frameStampCount : 0;
	debug.dispatchedTiles += entryCount;

	level.anyActive = false;
	for (const auto& slot : level.slots) {
		if (slot.active) {
			level.anyActive = true;
			++debug.activeTiles;
		}
	}
}

void SnowDeformation::UpdateField()
{
	debugShown = debug;
	debug = {};
	wadeEmitters.clear();
	wadeFrame = globals::state->frameCount;

	// A frame whose stage the graph never ran left tiles unwritten.
	if (std::exchange(pass->staged, false))
		ClearField();
	if (loadClearField.exchange(false, std::memory_order_relaxed)) {
		ClearField();
		std::scoped_lock lock(stampLock);
		pendingStamps.clear();
		measuredSinks.clear();
	}
	const auto* block = Snapshot::CurrentBlock<Block>();
	if (!block || !block->active) {
		if (windowValid)
			ClearField();
		blanketActive = false;
		if (landActivityDirty)
			PublishLandActivity();
		std::scoped_lock lock(stampLock);
		pendingStamps.clear();
		return;
	}
	if (globals::state->isMapMenuOpen)
		return;

	const auto& settings = block->settings;
	displaceShadows = settings.DisplaceShadows;
	if (!windowValid || block->worldspace != windowWorldspace)
		ClearField();
	windowValid = true;
	windowWorldspace = block->worldspace;

	ReadProbes();
	UpdateBlanket(*block);
	{
		std::scoped_lock lock(stampLock);
		frameStamps.swap(pendingStamps);
		pendingStamps.clear();
	}

	const float deltaTime = std::clamp(Snapshot::StepOnce(steppedSnapshot), 0.0f, kMaxDeltaTime);
	const float lifetime = std::clamp(settings.Lifetime, 10.0f, 1800.0f);
	auto keepFor = [&](uint8_t a_ground, float a_refill) {
		const float keepPerSecond = std::pow(0.1f, 1.0f / (lifetime * kGroundResponse[a_ground].lifetime)) * (1.0f - a_refill);
		return deltaTime > 0.0f ? std::pow(keepPerSecond, deltaTime) : 1.0f;
	};
	const float4 surfaceKeep{ keepFor(kGroundNone, kSnowfallRefill * block->snowfall), keepFor(kGroundMud, 0.0f), keepFor(kGroundSand, kRainRefill * block->rainfall), keepFor(kGroundAsh, 0.0f) };
	const float decay = std::max({ surfaceKeep.x, surfaceKeep.y, surfaceKeep.z, surfaceKeep.w });

	probeOwners.clear();
	stampSnow.clear();
	stampReach.clear();
	std::vector<std::pair<RE::FormID, float>> offSnow;
	uint32_t kept = 0;
	for (size_t s = 0; s < frameStamps.size() && kept < kMaxStamps; ++s) {
		const auto& stamp = frameStamps[s];
		if (stamp.kind == kKindWade && !blanketActive)
			continue;
		if (stamp.road && settings.FirmRoads && stamp.kind != kKindMelt) {
			offSnow.emplace_back(stamp.owner, 0.0f);
			continue;
		}
		const float reach = StampReach(stamp.radius, stamp.halfWidth, kCellSize * kCoarseScale);
		const float snow = stamp.ground != kGroundNone ? 1.0f : std::max(stamp.vanillaSnow, block->snowCover ? stamp.coverage : 0.0f);
		const float wade = stamp.kind == kKindWade ? blanketHeight - stamp.clearance : 0.0f;
		if (snow * std::max({ stamp.depth, stamp.rim, wade }) < kActiveEpsilon) {
			offSnow.emplace_back(stamp.owner, 0.0f);
			continue;
		}
		if (stamp.ground != kGroundNone)
			++debug.groundStamps;
		frameStamps[kept++] = stamp;
		stampSnow.push_back(snow);
		stampReach.push_back(reach);
		probeOwners.push_back(stamp.owner);
		if (stamp.kind == kKindWade)
			wadeEmitters.push_back({ static_cast<float>(stamp.x), static_cast<float>(stamp.y), stamp.landZ, stamp.clearance, stamp.radius, stamp.halfWidth, stamp.forwardX, stamp.forwardY, stamp.motionX, stamp.motionY, stamp.owner, stamp.trail });
	}
	frameStampCount = kept;
	debug.stamps = kept;

	const bool probing = settings.SinkActors || settings.SnowHeightVariable;
	if (settings.SinkActors) {
		std::erase_if(offSnow, [this](const auto& a_entry) { return std::find(probeOwners.begin(), probeOwners.end(), a_entry.first) != probeOwners.end(); });
		PublishMeasurements(offSnow);
	}

	debug.snowCover = block->snowCover;

	for (uint32_t i = kLevels; i-- > 0;)
		UpdateLevel(i, *block, decay, surfaceKeep, deltaTime, probing);
	pass->blanket = blanketActive;
	pass->StageWorld(block->snowCover);
	pass->staged = true;
	if (landActivityDirty)
		PublishLandActivity();
}

void SnowDeformation::UpdateBlanket(const Block& a_block)
{
	const float height = std::clamp(a_block.settings.BlanketHeight, 0.0f, kMaxBlanketHeight);
	const bool wasActive = blanketActive;
	blanketActive = false;
	blanketHeight = height;

	if (height > 0.0f) {
		if (a_block.worldspace != blanketWorldspace) {
			std::fill(blanketOwner.begin(), blanketOwner.end(), std::array<int32_t, 2>{ std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::min() });
			blanketWorldspace = a_block.worldspace;
		}

		blanketCentre = a_block.position;
		blanketMinX = FloorDiv(a_block.position.x, kBlanketCell) - kBlanketTexels / 2;
		blanketMinY = FloorDiv(a_block.position.y, kBlanketCell) - kBlanketTexels / 2;

		uint32_t landBudget = kBlanketLandBudget;
		std::array<bool, kBlanketTexels> dirtyRows{};
		bool capPending = false;
		bool vanillaSnow = false;
		std::vector<BlanketRequest> requests;
		{
			std::scoped_lock lock(stampLock);
			for (const auto& result : blanketResults) {
				const size_t index = static_cast<size_t>(result.y & (kBlanketTexels - 1)) * kBlanketTexels + static_cast<size_t>(result.x & (kBlanketTexels - 1));
				if (blanketOwner[index][0] != result.x || blanketOwner[index][1] != result.y)
					continue;
				auto& land = blanketLand[index];
				if (result.hasLand) {
					if (result.snow >= 0.0f) {
						land[0] = result.landZ;
						land[1] = result.snow;
						land[3] = result.road;
					} else {
						land[1] = -1.0f;
						blanketRetry[index] = frameIndex + kBlanketRetryFrames;
					}
				}
				if (result.hasCap) {
					land[2] = result.cap;
					blanketCapFrame[index] = frameIndex;
				}
				dirtyRows[index / kBlanketTexels] = true;
			}
			blanketResults.clear();
		}
		float maxLand = -std::numeric_limits<float>::max();
		blanketReady = 0;
		for (int32_t sy = 0; sy < kBlanketTexels; ++sy) {
			const int32_t wy = blanketMinY + ((sy - blanketMinY) & (kBlanketTexels - 1));
			for (int32_t sx = 0; sx < kBlanketTexels; ++sx) {
				const int32_t wx = blanketMinX + ((sx - blanketMinX) & (kBlanketTexels - 1));
				const size_t index = static_cast<size_t>(sy) * kBlanketTexels + sx;
				auto& owner = blanketOwner[index];
				auto& land = blanketLand[index];
				if (owner[0] != wx || owner[1] != wy) {
					owner = { wx, wy };
					land = { 0.0f, -1.0f, 1.0f, 0.0f };
					blanketRetry[index] = 0;
					blanketCapFrame[index] = 0;
					dirtyRows[sy] = true;
				}
				if (land[1] < 0.0f) {
					if (landBudget > 0 && blanketRetry[index] <= frameIndex) {
						--landBudget;
						blanketRetry[index] = frameIndex + 4;
						requests.push_back({ wx, wy, 0.0f, true, wasActive && blanketCapFrame[index] == 0 });
					}
					continue;
				}
				capPending = capPending || blanketCapFrame[index] == 0;
				++blanketReady;
				vanillaSnow = vanillaSnow || land[1] > 0.5f;
				maxLand = std::max(maxLand, land[0]);
			}
		}

		for (int32_t row = 0; row < kBlanketTexels;) {
			if (!dirtyRows[row]) {
				++row;
				continue;
			}
			int32_t end = row + 1;
			while (end < kBlanketTexels && dirtyRows[end])
				++end;
			pass->uploads->Queue({ .y = static_cast<uint32_t>(row), .width = kBlanketTexels, .height = static_cast<uint32_t>(end - row) }, blanketLand.data() + static_cast<size_t>(row) * kBlanketTexels, kBlanketTexels * sizeof(blanketLand[0]), sizeof(blanketLand[0]));
			row = end;
		}

		if (wasActive) {
			constexpr uint32_t cells = kBlanketTexels * kBlanketTexels;
			uint32_t rays = 0;
			for (uint32_t index = 0; capPending && index < cells && rays < kCapRaysPerFrame; ++index) {
				if (blanketLand[index][1] >= 0.0f && blanketCapFrame[index] == 0) {
					blanketCapFrame[index] = frameIndex;
					requests.push_back({ blanketOwner[index][0], blanketOwner[index][1], blanketLand[index][0], false, true });
					++rays;
				}
			}
			for (uint32_t step = 0; step < cells && rays < kCapRaysPerFrame; ++step) {
				const uint32_t index = (blanketCapCursor + step) % cells;
				if (blanketLand[index][1] >= 0.0f && frameIndex - blanketCapFrame[index] >= kCapRefreshFrames) {
					blanketCapFrame[index] = frameIndex;
					requests.push_back({ blanketOwner[index][0], blanketOwner[index][1], blanketLand[index][0], false, true });
					++rays;
					blanketCapCursor = (index + 1) % cells;
				}
			}
		}
		{
			std::scoped_lock lock(stampLock);
			blanketRequests.swap(requests);
		}

		if (blanketReady > 0)
			blanketMaxLand.store(maxLand, std::memory_order_relaxed);
		const bool snowCoverPossible = a_block.snowCover && blanketSnowPossible.load(std::memory_order_relaxed);
		blanketActive = blanketReady > 0 && (vanillaSnow || snowCoverPossible);
	}
	landActivityDirty = landActivityDirty || blanketActive != wasActive;
}

SnowDeformation::CommonBufferData SnowDeformation::GetCommonBufferData() const
{
	CommonBufferData data{};
	if (!loaded || !windowValid || !(blanketActive || levels[0].anyActive || levels[1].anyActive))
		return data;
	std::array<uint32_t, 3> maps{};
	if (!DrawcallLimitFix::SnowDeformationMaps(maps))
		return data;
	const auto window = [](const Level& a_level) {
		return float4{ static_cast<float>(a_level.windowTileX) * a_level.tileSize, static_cast<float>(a_level.windowTileY) * a_level.tileSize, 0.0f, a_level.windowValid && a_level.anyActive ? 1.0f : 0.0f };
	};
	const auto eye = Util::GetEyePosition();
	data.Fade = BlanketFadeConstants(blanketActive, blanketCentre, 0.0, 0.0);
	data.Fine = window(levels[0]);
	data.Coarse = window(levels[1]);
	for (uint32_t i = 0; i < kLevels; ++i) {
		data.Texels[2 * i] = OriginTexel(levels[i].windowTileX);
		data.Texels[2 * i + 1] = OriginTexel(levels[i].windowTileY);
	}
	std::ranges::copy(maps, data.Maps);
	data.Maps[3] = kActiveMap | (displaceShadows ? kShadowMap : 0u);
	data.Eye = float4{ eye.x, eye.y, eye.z, blanketActive ? 1.0f / blanketHeight : 0.0f };
	return data;
}

SnowDeformation::SurfaceView SnowDeformation::GetSurfaceView() const
{
	SurfaceView view{};
	if (blanketActive) {
		view.blanket = true;
		view.blanketMinX = blanketMinX;
		view.blanketMinY = blanketMinY;
	}
	const auto& fine = levels[0];
	if (windowValid && fine.windowValid) {
		view.field = true;
		view.fieldTileX = fine.windowTileX;
		view.fieldTileY = fine.windowTileY;
	}
	return view;
}

void SnowDeformation::ReadProbes()
{
	uint32_t stamp = 0;
	const auto bytes = pass->readback->Take(0, &stamp);
	auto& frames = pass->probeFrames;
	while (!frames.empty() && frames.front().stamp < stamp)
		frames.pop_front();
	if (bytes.empty() || frames.empty() || frames.front().stamp != stamp)
		return;
	const auto owners = std::move(frames.front().owners);
	frames.pop_front();
	std::array<float2, kMaxStamps> depths{};
	std::memcpy(depths.data(), bytes.data(), std::min(bytes.size(), sizeof(depths)));

	std::unordered_map<RE::FormID, float2> measured;
	for (size_t i = 0; i < owners.size(); ++i) {
		const float depth = std::isfinite(depths[i].x) ? std::clamp(depths[i].x, 0.0f, kMaxSink) : 0.0f;
		const float raise = std::isfinite(depths[i].y) ? std::clamp(depths[i].y, 0.0f, kMaxBlanketHeight) : 0.0f;
		auto& held = measured[owners[i]];
		held.x = std::max(held.x, depth);
		held.y = std::max(held.y, raise);
	}
	std::scoped_lock lock(stampLock);
	for (const auto& [owner, values] : measured) {
		measuredSinks[owner] = values.x;
		measuredRaise[owner] = values.y;
	}
}

void SnowDeformation::PublishMeasurements(const std::vector<std::pair<RE::FormID, float>>& a_measurements)
{
	if (a_measurements.empty())
		return;
	std::scoped_lock lock(stampLock);
	for (const auto& [owner, depth] : a_measurements)
		measuredSinks[owner] = depth;
}

void SnowDeformation::UpdateFieldOnce()
{
	if (!pass || std::exchange(updatedFrame, globals::state->frameCount) == globals::state->frameCount)
		return;
	++frameIndex;
	UpdateField();
}
