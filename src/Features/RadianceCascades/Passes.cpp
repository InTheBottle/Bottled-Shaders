// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/RadianceCascades.h"

#include "Deferred.h"
#include "Features/IBL.h"
#include "Features/IBL/ORGIBL.h"
#include "Features/InteriorSun.h"
#include "Features/PhysicalSky.h"
#include "Features/PhysicalSky/ORGPhysicalSky.h"
#include "Features/Skylighting.h"
#include "Features/Skylighting/ORGSkylighting.h"
#include "Features/TerrainShadows.h"
#include "Features/TerrainShadows/ORGTerrainShadows.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FileTexture.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "TerrainHeightMap.h"
#include "Utils/Game.h"

#include <DirectXTex.h>
#include <Render/LatchBlock.h>
#include <Render/OwnedDescriptorBinding.h>

#include <cstring>

namespace
{
	namespace Frame = RenderGraph::Frame;
	namespace Vars = RenderGraph::Frame::Vars;
	using namespace RenderGraph::AnchorPasses;
	using GraphResources::Lifetime;
	using ShaderBindings::Handle;

	constexpr const char* kClientId = "cs.radiance-cascades";
	constexpr std::int32_t kOrder = 100;

	constexpr uint kEnvSkylighting = 1;  // Mirrors kEnv* in Common.hlsli.
	constexpr uint kEnvIBL = 2;

	constexpr float kAOMaxScreenRadius = 0.2f;
	constexpr float kAOMipBias = -4.0f;
	constexpr float kAOMaxSlopeCompensation = 4.0f;
	constexpr float kAOBackfaceThreshold = 0.5f;
	constexpr float kAOFilterDepthSensitivity = 512.0f;
	constexpr float kAOFilterNormalSensitivity = 128.0f;
	constexpr const wchar_t* kAOSampleCounts[RadianceCascades::kAOQualityCount] = { L"8", L"12", L"16", L"24" };
	constexpr std::uint32_t kOccluderSize[3] = { 24, 24, 16 };

	constexpr uint Groups(uint a_threads, uint a_groupSize = 8) { return (a_threads + a_groupSize - 1) / a_groupSize; }

	/** @brief The entries every list but the AO's begins with: the shared buffers, RCPerPass and the two samplers. */
	struct FixedBlock
	{
		SharedConstants::Handles shared;
		Handle constants, pointSampler, linearSampler;
	};
	constexpr std::uint32_t kFixedWords = ShaderBindings::Words<FixedBlock>();
	constexpr std::uint32_t kSharedWords = ShaderBindings::Words<SharedConstants::Handles>();

	uint AOMipCount(uint a_width, uint a_height, uint a_maxMips)
	{
		uint mips = 1;
		while (mips < a_maxMips && (std::min(a_width, a_height) >> mips) >= 32)
			++mips;
		return mips;
	}

	uint HashFrame(uint a_frame)
	{
		uint seed = a_frame * 0x9E3779B9u;
		seed ^= seed >> 16;
		seed *= 0x85EBCA6Bu;
		seed ^= seed >> 13;
		seed *= 0xC2B2AE35u;
		return seed ^ (seed >> 16);
	}

	/** @brief What the passes are made for, as the frame's settings and place ask. */
	struct Shape
	{
		bool lights = false;    // the AO and the composite's inputs
		bool ambient = false;   // the environment is traced through the cascades
		bool tracedAO = false;
		bool interior = false;  // the voxel layer
		int aoQuality = 0;
		uint farDivisor = 0;  // of Skylighting's grid; 0 without the far layer
		std::uint32_t main = 0;

		bool operator==(const Shape&) const = default;
	};

	struct ClientKey
	{
		Shape shape;
		Vars::Extent2D render{};
		std::uint64_t heightMap = 0;

		bool operator==(const ClientKey&) const = default;
	};

	Vars::Extent2D RenderSizeOf(const Frame::Inputs& a_in)
	{
		const auto size = a_in.Get(Vars::RenderSize());
		return { (std::max)(size.width, 1u), (std::max)(size.height, 1u) };
	}
	/** @brief The region the near layer works in. */
	Vars::Extent2D WorkSizeOf(const Vars::Extent2D& a_render) { return { (std::max)(a_render.width / 2, 1u), (std::max)(a_render.height / 2, 1u) }; }

	D3D11_TEXTURE2D_DESC Desc2D(const Vars::Extent2D& a_size, DXGI_FORMAT a_format, UINT a_mips)
	{
		return { .Width = a_size.width, .Height = a_size.height, .MipLevels = a_mips, .ArraySize = 1, .Format = a_format, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
	}
}

struct RadianceCascades::Pass
{
	enum Region : std::uint32_t
	{
		kRegionPrep,
		kRegionFar,
		kRegionCascade,  // one each; the resolve reads the first
		kRegionPack = kRegionCascade + kMaxCascades,
		kRegionAO,
		kRegions
	};
	static constexpr std::uint32_t kRegionBytes = 256;
	static_assert(sizeof(PassCB) <= kRegionBytes && sizeof(AOCB) <= kRegionBytes);
	static constexpr std::uint32_t Offset(std::uint32_t a_region) { return a_region * kRegionBytes; }
	static constexpr std::uint32_t kVoxelOffset = kRegions * kRegionBytes;

	enum GateEntry : std::uint32_t
	{
		kPrep,
		kDownsample,
		kAlbedo = kDownsample + kSurfaceMips - 1,
		kFar,
		kCascade,
		kResolve = kCascade + kMaxCascades,
		kAOPrepass,
		kAOMain,
		kAOFilter,
		kAOTemporal,
		kPack,
		kEntries
	};

	enum Target : std::uint32_t
	{
		kDepthNormal,
		kIrradianceAO,
		kStats,
		kMoment,
		kAmbient,
		kHistories
	};

	template <class T>
	using Program = RenderGraph::Programs::Fixed<T>;

	// Half resolution. The current ones are copied into the histories once the frame is resolved.
	std::array<Frame::DeclaredTexture2D, kHistories> current, history;
	Frame::DeclaredTexture2D radiance, surface, probes;
	// Cascade c is written to c & 1, so cascade 1 always ends in the second.
	std::array<Frame::DeclaredTexture2D, 2> cascade, moment, open, env;
	Frame::DeclaredTexture2D aoPacked, aoRaw, aoFiltered, ao, aoHistory, packed, packedAmbient;
	Frame::DeclaredTexture3D farLayer;
	std::unique_ptr<GraphResources::StructuredBuffer> albedo;
	std::unique_ptr<GraphResources::Texture3D> occluders;
	std::unique_ptr<GraphResources::Texture2D> noise;

	Program<ComputeProgram> prep, downsample, albedoAverage, farUpdate, resolve, pack, aoPrepass, aoFilter, aoTemporal;
	std::array<Program<ComputeProgram>, kStageCount> cascades;
	std::array<Program<ComputeProgram>, kAOQualityCount> aoMain;
	org::OwnedDescriptorBinding pointSampler, linearSampler;
	std::shared_ptr<org::LatchBlock> latch;
	std::shared_ptr<RenderGraph::RunGate> gate;

	Frame::Observed<std::optional<Shape>> shape{ "RadianceCascades.Shape" };
	Frame::DeclaredClient client;
	const ClientKey* committed = nullptr;
	bool hasHistory = false;
	bool measured = false;
	uint aoFrame = 0;

	const Shape* Running() const
	{
		const auto* adopted = shape.Adopted();
		return adopted && *adopted ? &**adopted : nullptr;
	}

	static uint CascadeCount(const Vars::Extent2D& a_work)
	{
		const float diagonal = std::hypot(static_cast<float>(a_work.width), static_cast<float>(a_work.height));
		uint count = 2;
		while (count < kMaxCascades && IntervalStart(count) < diagonal)
			++count;
		return count;
	}

	/** @brief Whole texels of every cascade at every quality. */
	static Vars::Extent2D CascadeSize(const Vars::Extent2D& a_work)
	{
		uint size[2] = { 1, 1 };
		const uint work[2] = { a_work.width, a_work.height };
		for (const auto& layout : kLayouts) {
			for (uint c = 0; c < kMaxCascades; ++c) {
				for (uint axis = 0; axis < 2; ++axis)
					size[axis] = std::max(size[axis], ProbeCount(work[axis], c) << TileBits(layout[c].directionBits, axis));
			}
		}
		return { size[0], size[1] };
	}

	static Vars::Extent2D ProbeSize(const Vars::Extent2D& a_work)
	{
		constexpr uint align = kProbeSpacing0 << kProbeMips;
		return { Groups(a_work.width, align) * align / 4, Groups(a_work.height, align) * align / 4 };
	}

	Frame::DeclaredTexture2D Declare2D(std::string_view a_name, DXGI_FORMAT a_format, UINT a_mips, Lifetime a_lifetime, Frame::Birth a_birth, bool (*a_exists)(const Shape&), Vars::Extent2D (*a_size)(const Vars::Extent2D&))
	{
		return Frame::DeclareTexture2D(
			std::string(a_name), Frame::DependsOn(Vars::RenderSize(), shape.Var()),
			[this, a_format, a_mips, a_exists, a_size](const Frame::Inputs& a_in) {
				const auto* value = shape.Get(a_in);
				const uint smallest = 1u << (a_mips - 1);
				Vars::Extent2D size{ smallest, smallest };
				if (value && *value && a_exists(**value)) {
					size = a_size(RenderSizeOf(a_in));
					size = { (std::max)(size.width, smallest), (std::max)(size.height, smallest) };
				}
				return Desc2D(size, a_format, a_mips);
			},
			GraphResources::Options{ .lifetime = a_lifetime, .birth = std::move(a_birth) });
	}

	void Setup();
	void SetupTextures();
	void LoadTables();
	void SetupPrograms();
	bool Make(const ClientKey& a_key, FrameAnchors::ClientDesc& a_client);
	void AddNear(Builder& a_builder, const ClientKey& a_key);
	void AddCascades(Builder& a_builder, uint a_cascades);
	void AddOutput(Builder& a_builder, const ClientKey& a_key);
	std::vector<Bind> Bindings(std::uint32_t a_region, std::vector<Bind> a_views) const;
	void Commit(const ClientKey& a_key, uint a_cascades);
	PassCB Constants(const ClientKey& a_key);
	AOCB AOConstants(const PassCB& a_cb) const;
};

std::vector<Bind> RadianceCascades::Pass::Bindings(std::uint32_t a_region, std::vector<Bind> a_views) const
{
	std::vector<Bind> bindings{ Bind::Shared(), Bind::Constants(Offset(a_region)), Bind::Handle(pointSampler.Index()), Bind::Handle(linearSampler.Index()) };
	bindings.insert(bindings.end(), std::make_move_iterator(a_views.begin()), std::make_move_iterator(a_views.end()));
	return bindings;
}

void RadianceCascades::Pass::SetupTextures()
{
	using Extent = Vars::Extent2D;
	constexpr auto always = [](const Shape&) { return true; };
	constexpr auto lights = [](const Shape& a_shape) { return a_shape.lights; };
	constexpr auto ambient = [](const Shape& a_shape) { return a_shape.ambient; };
	constexpr auto lightsAmbient = [](const Shape& a_shape) { return a_shape.lights && a_shape.ambient; };
	constexpr auto traced = [](const Shape& a_shape) { return a_shape.tracedAO; };
	constexpr auto full = [](const Extent& a_render) { return a_render; };
	constexpr auto half = [](const Extent& a_render) { return WorkSizeOf(a_render); };
	constexpr auto cascadeSize = [](const Extent& a_render) { return CascadeSize(WorkSizeOf(a_render)); };
	constexpr auto probeSize = [](const Extent& a_render) { return ProbeSize(WorkSizeOf(a_render)); };
	const auto zero = Frame::Birth::Zero();
	const Frame::Birth none;

	struct HistoryInfo
	{
		std::string_view name, historyName;
		DXGI_FORMAT format;
	};
	constexpr std::array<HistoryInfo, kHistories> histories{ {
		{ "RadianceCascades::DepthNormal", "RadianceCascades::DepthNormalHistory", DXGI_FORMAT_R32G32B32A32_FLOAT },
		{ "RadianceCascades::IrradianceAO", "RadianceCascades::IrradianceAOHistory", DXGI_FORMAT_R16G16B16A16_FLOAT },
		{ "RadianceCascades::Stats", "RadianceCascades::StatsHistory", DXGI_FORMAT_R11G11B10_FLOAT },
		{ "RadianceCascades::Moment", "RadianceCascades::MomentHistory", DXGI_FORMAT_R16G16B16A16_FLOAT },
		{ "RadianceCascades::Ambient", "RadianceCascades::AmbientHistory", DXGI_FORMAT_R16G16B16A16_FLOAT },
	} };
	for (std::uint32_t i = 0; i < kHistories; ++i) {
		const auto& info = histories[i];
		bool (*const exists)(const Shape&) = i == kAmbient ? +ambient : +always;
		current[i] = Declare2D(info.name, info.format, 1, Lifetime::Transient, none, exists, half);
		history[i] = Declare2D(info.historyName, info.format, 1, Lifetime::History, zero, exists, half);
	}
	radiance = Declare2D("RadianceCascades::Radiance", DXGI_FORMAT_R16G16B16A16_FLOAT, kSurfaceMips, Lifetime::Transient, none, always, half);
	surface = Declare2D("RadianceCascades::Surface", DXGI_FORMAT_R32G32_UINT, kSurfaceMips, Lifetime::Transient, none, always, half);
	probes = Declare2D("RadianceCascades::Probes", DXGI_FORMAT_R32G32B32A32_FLOAT, kProbeMips, Lifetime::Transient, none, always, probeSize);
	for (std::uint32_t i = 0; i < 2; ++i) {
		const auto pair = [&](std::string_view a_first, std::string_view a_second, bool (*a_exists)(const Shape&)) {
			return Declare2D(i == 0 ? a_first : a_second, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, i == 0 ? Lifetime::Transient : Lifetime::Persistent, i == 0 ? none : zero, a_exists, cascadeSize);
		};
		cascade[i] = pair("RadianceCascades::CascadeA", kCascade1Id, always);
		moment[i] = pair("RadianceCascades::CascadeMomentA", kCascade1MomentId, always);
		open[i] = pair("RadianceCascades::CascadeOpenA", kCascade1OpenId, always);
		env[i] = Declare2D(i == 0 ? "RadianceCascades::CascadeEnvA" : "RadianceCascades::CascadeEnvB", DXGI_FORMAT_R16G16B16A16_FLOAT, 1, Lifetime::Transient, none, ambient, cascadeSize);
	}
	packed = Declare2D(kPackedId, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, Lifetime::Persistent, Frame::Birth::Value({ 0.0f, 0.0f, 0.0f, 1.0f }), lights, full);
	packedAmbient = Declare2D(kPackedAmbientId, DXGI_FORMAT_R10G10B10A2_UNORM, 1, Lifetime::Persistent, Frame::Birth::Value({ 1.0f, 1.0f, 1.0f, 1.0f }), lightsAmbient, full);
	aoPacked = Declare2D("RadianceCascades::AOPacked", DXGI_FORMAT_R32_UINT, kAOMaxMips, Lifetime::Transient, none, traced, full);
	aoRaw = Declare2D("RadianceCascades::AORaw", DXGI_FORMAT_R8G8B8A8_UNORM, 1, Lifetime::Transient, none, traced, full);
	aoFiltered = Declare2D("RadianceCascades::AOFiltered", DXGI_FORMAT_R8G8B8A8_UNORM, 1, Lifetime::Transient, none, traced, full);
	ao = Declare2D(kBentNormalId, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, Lifetime::Persistent, zero, traced, full);
	aoHistory = Declare2D("RadianceCascades::AOHistory", DXGI_FORMAT_R16G16B16A16_FLOAT, 1, Lifetime::History, zero, traced, full);

	farLayer = Frame::DeclareTexture3D(
		std::string(kFarLayerId), Frame::DependsOn(shape.Var()),
		[this](const Frame::Inputs& a_in) {
			const auto* value = shape.Get(a_in);
			const uint divisor = value && *value ? (*value)->farDivisor : 0u;
			return D3D11_TEXTURE3D_DESC{ .Width = divisor ? 256u / divisor : 1u,
				.Height = divisor ? 256u / divisor : 1u,
				.Depth = divisor ? 128u / divisor * 6u : 1u,
				.MipLevels = 1,
				.Format = DXGI_FORMAT_R11G11B10_FLOAT,
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
		},
		GraphResources::Options{ .lifetime = Lifetime::Persistent, .birth = zero });

	const D3D11_BUFFER_DESC albedoDesc{ .ByteWidth = sizeof(float4), .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, .MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, .StructureByteStride = sizeof(float4) };
	albedo = std::make_unique<GraphResources::StructuredBuffer>(albedoDesc, 1u, "RadianceCascades::AlbedoAverage", GraphResources::Options{ .lifetime = Lifetime::Persistent });

	for (const auto* texture : { &packed, &packedAmbient, &ao, &cascade[1], &moment[1], &open[1] })
		PublishedResources::Publish(**texture);
	PublishedResources::Publish(*farLayer);
}

void RadianceCascades::Pass::LoadTables()
{
	noise = RenderGraph::PublishFileTexture("Data\\Shaders\\Common\\BlueNoise\\STBN.dds", "RadianceCascades::BlueNoise");

	constexpr const wchar_t* path = L"Data\\Shaders\\RadianceCascades\\CORTAO\\OccluderLUT16.dds";
	DirectX::ScratchImage file;
	const HRESULT result = DirectX::LoadFromDDSFile(path, DirectX::DDS_FLAGS_NONE, nullptr, file);
	const auto& info = file.GetMetadata();
	if (FAILED(result) || info.dimension != DirectX::TEX_DIMENSION_TEXTURE3D || info.width != kOccluderSize[0] || info.height != kOccluderSize[1] || info.depth != kOccluderSize[2] || info.format != DXGI_FORMAT_R16_UNORM)
		RenderGraph::Fatal("Radiance Cascades", "the traced AO's occluder table could not be read");
	const D3D11_TEXTURE3D_DESC desc{ .Width = kOccluderSize[0], .Height = kOccluderSize[1], .Depth = kOccluderSize[2], .MipLevels = 1, .Format = info.format, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE };
	occluders = std::make_unique<GraphResources::Texture3D>(desc, "RadianceCascades::AOOccluderTable", GraphResources::Options{ .lifetime = Lifetime::Persistent });
	std::vector<GraphResources::SubresourceData> slices;
	for (std::size_t z = 0; z < info.depth; ++z) {
		const auto* image = file.GetImage(0, 0, z);
		slices.push_back({ image->pixels, static_cast<UINT>(image->rowPitch), static_cast<UINT>(image->slicePitch) });
	}
	if (!occluders->Upload(slices))
		RenderGraph::Fatal("Radiance Cascades", "the traced AO's occluder table could not be uploaded");
}

void RadianceCascades::Pass::SetupPrograms()
{
	using Defines = std::vector<std::pair<std::wstring, std::wstring>>;
	const auto queue = [](const char* a_source, std::uint32_t a_words, Defines a_defines = {}) {
		return RenderGraph::Programs::Queue("RadianceCascades", ComputeProgram::Desc{ .source = a_source, .constantWords = a_words, .defines = std::move(a_defines) });
	};
	Defines environment;
	if (globals::features::skylighting.loaded)
		environment.emplace_back(L"SKYLIGHTING", L"");
	if (globals::features::ibl.loaded)
		environment.emplace_back(L"IBL", L"");
	if (globals::features::physicalSky.loaded)
		environment.emplace_back(L"PHYSICAL_SKY", L"");
	const auto with = [&environment](const wchar_t* a_define) {
		auto defines = environment;
		defines.emplace_back(a_define, L"");
		return defines;
	};
	prep = queue("RadianceCascades/PrepCS.hlsl", kFixedWords + 15, environment);
	downsample = queue("RadianceCascades/DownsampleCS.hlsl", kFixedWords + 7);
	albedoAverage = queue("RadianceCascades/AlbedoCS.hlsl", kFixedWords + 3);
	farUpdate = queue("RadianceCascades/FarUpdateCS.hlsl", kFixedWords + 8, environment);
	cascades[kStageFirst] = queue("RadianceCascades/CascadeCS.hlsl", kFixedWords + 20, with(L"CASCADE0"));
	cascades[kStageMiddle] = queue("RadianceCascades/CascadeCS.hlsl", kFixedWords + 12);
	cascades[kStageTop] = queue("RadianceCascades/CascadeCS.hlsl", kFixedWords + 15, with(L"CASCADE_TOP"));
	resolve = queue("RadianceCascades/ResolveCS.hlsl", kFixedWords + 15);
	pack = queue("RadianceCascades/PackCS.hlsl", kFixedWords + 9);
	aoPrepass = queue("RadianceCascades/CORTAO/PrepassCS.hlsl", kSharedWords + 11);
	for (int quality = 0; quality < kAOQualityCount; ++quality)
		aoMain[quality] = queue("RadianceCascades/CORTAO/MainCS.hlsl", kSharedWords + 7, { { L"CORTAO_SAMPLE_COUNT", kAOSampleCounts[quality] } });
	aoFilter = queue("RadianceCascades/CORTAO/FilterCS.hlsl", 4);
	aoTemporal = queue("RadianceCascades/CORTAO/TemporalCS.hlsl", kFixedWords + 5);
}

void RadianceCascades::Pass::Setup()
{
	using ShaderBindings::SamplerPreset;
	pointSampler = ShaderBindings::Sampler(SamplerPreset::PointClamp);
	linearSampler = ShaderBindings::Sampler(SamplerPreset::LinearClamp);
	latch = RenderGraph::MakeLatch("cs.radiance-cascades.latch", kVoxelOffset + InteriorVoxels::kLatchBytes);
	gate = RenderGraph::RunGate::Create("cs.radiance-cascades.gate", kEntries + InteriorVoxels::kGateEntries);
	SetupTextures();
	LoadTables();
	SetupPrograms();
	client = Frame::DeclareClient<ClientKey>(
		kClientId, Frame::DependsOn(Vars::RenderSize(), Vars::HeightMap(), shape.Var()),
		[this](const Frame::Inputs& a_in) -> std::optional<ClientKey> {
			const auto* value = shape.Get(a_in);
			if (!value || !*value)
				return std::nullopt;
			ClientKey key{ .shape = **value, .render = RenderSizeOf(a_in) };
			if (key.shape.farDivisor && globals::features::terrainShadows.loaded)
				key.heightMap = a_in.Get(Vars::HeightMap()).id;
			return key;
		},
		[this](const ClientKey& a_key, FrameAnchors::ClientDesc& a_client) { return Make(a_key, a_client); });
}

void RadianceCascades::Pass::AddNear(Builder& a_builder, const ClientKey& a_key)
{
	const auto engine = [](std::uint32_t a_target) { return Bind::Srv(FrameAnchors::EngineTexture(FrameAnchors::Colour(a_target))); };
	const auto depth = Bind::Srv(FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY)));
	const auto sky = globals::features::skylighting.loaded ? Bind::Published(ORGSkylighting::kProbeArrayId) : Bind::Unused();
	const auto envIBL = globals::features::ibl.loaded ? Bind::Published(ORGIBL::kEnvId) : Bind::Unused();
	const auto skyIBL = globals::features::ibl.loaded ? Bind::Published(ORGIBL::kSkyId) : Bind::Unused();
	a_builder.Add(Dispatch{ .name = "prep",
		.program = prep.Get(),
		.bindings = Bindings(kRegionPrep, { depth, engine(NORMALROUGHNESS), engine(a_key.shape.main), engine(ALBEDO), engine(MASKS), Bind::Srv(*history[kIrradianceAO]), engine(RE::RENDER_TARGETS::kMOTION_VECTOR),
											  Bind::Srv(*history[kDepthNormal]), engine(MASKS2), Bind::Uav(*current[kDepthNormal]), Bind::Uav(*radiance, 0), Bind::Uav(*surface, 0), sky, envIBL, skyIBL }),
		.gate = kPrep });
	for (uint mip = 1; mip < kSurfaceMips; ++mip) {
		a_builder.Add(Dispatch{ .name = std::format("downsample-{}", mip),
			.program = downsample.Get(),
			.bindings = Bindings(kRegionPrep, { Bind::Srv(*radiance, mip - 1), Bind::Srv(*surface, mip - 1), Bind::Srv(*current[kDepthNormal]), Bind::Srv(*surface, 0), Bind::Uav(*radiance, mip), Bind::Uav(*surface, mip),
												  mip >= 2 ? Bind::Uav(*probes, mip - 2) : Bind::Unused() }),
			.gate = kDownsample + mip - 1 });
	}
	if (!a_key.shape.farDivisor)
		return;
	a_builder.Add(Dispatch{ .name = "albedo",
		.program = albedoAverage.Get(),
		.bindings = Bindings(kRegionPrep, { Bind::Srv(*current[kDepthNormal]), engine(ALBEDO), Bind::Uav(*albedo) }),
		.gate = kAlbedo,
		.mayNotWrite = true });
	const auto terrain = a_key.heightMap ? ORGTerrainShadows::Get().HeightTexture(a_key.heightMap) : nullptr;
	a_builder.Add(Dispatch{ .name = "far-layer",
		.program = farUpdate.Get(),
		.bindings = Bindings(kRegionFar, { sky, Bind::Published(ORGSkylighting::kShadowVisibilityId), Bind::Srv(*albedo), terrain ? Bind::Srv(*terrain) : Bind::Unused(),
											 globals::features::physicalSky.loaded ? Bind::Published(ORGPhysicalSky::kDirLightTransmittanceId) : Bind::Unused(), Bind::Uav(*farLayer), envIBL, skyIBL }),
		.gate = kFar });
}

void RadianceCascades::Pass::AddCascades(Builder& a_builder, uint a_cascades)
{
	const bool skylit = globals::features::skylighting.loaded;
	const auto sky = skylit ? Bind::Published(ORGSkylighting::kProbeArrayId) : Bind::Unused();
	const auto& voxels = globals::features::radianceCascades.interiorVoxels;
	for (uint c = a_cascades; c-- > 0;) {
		const bool top = c + 1 == a_cascades;
		const uint write = c & 1;
		const uint parent = write ^ 1;
		const auto from = [&](const std::array<Frame::DeclaredTexture2D, 2>& a_pair) { return top ? Bind::Unused() : Bind::Srv(*a_pair[parent]); };
		std::vector<Bind> views{ Bind::Srv(*current[kDepthNormal]), Bind::Srv(*radiance), Bind::Srv(*surface), from(cascade), from(moment), from(open), from(env), Bind::Srv(*probes), Bind::Uav(*cascade[write]),
			Bind::Uav(*moment[write]), Bind::Uav(*env[write]), Bind::Uav(*open[write]) };
		if (c == 0) {
			const auto cells = voxels.CellBinds();
			views.insert(views.end(), { Bind::Srv(*farLayer), skylit ? Bind::Published(ORGSkylighting::kZenithId) : Bind::Unused() });
			views.insert(views.end(), cells.begin(), cells.end());
			views.insert(views.end(), { Bind::Constants(kVoxelOffset), sky });
		} else if (top) {
			const bool ibl = globals::features::ibl.loaded;
			views.insert(views.end(), { sky, ibl ? Bind::Published(ORGIBL::kEnvId) : Bind::Unused(), ibl ? Bind::Published(ORGIBL::kSkyId) : Bind::Unused() });
		}
		a_builder.Add(Dispatch{ .name = std::format("cascade-{}", c),
			.program = cascades[c == 0 ? kStageFirst : (top ? kStageTop : kStageMiddle)].Get(),
			.bindings = Bindings(kRegionCascade + c, std::move(views)),
			.gate = kCascade + c });
	}
	a_builder.Add(Dispatch{ .name = "resolve",
		.program = resolve.Get(),
		.bindings = Bindings(kRegionCascade, { Bind::Srv(*current[kDepthNormal]), Bind::Srv(*cascade[0]), Bind::Srv(*history[kIrradianceAO]), Bind::Srv(FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGETS::kMOTION_VECTOR))),
												 Bind::Srv(*history[kDepthNormal]), Bind::Srv(*surface, 0), Bind::Srv(*history[kStats]), Bind::Srv(*moment[0]), Bind::Srv(*history[kMoment]), Bind::Srv(*env[0]), Bind::Srv(*history[kAmbient]),
												 Bind::Uav(*current[kIrradianceAO]), Bind::Uav(*current[kStats]), Bind::Uav(*current[kMoment]), Bind::Uav(*current[kAmbient]) }),
		.gate = kResolve });
}

void RadianceCascades::Pass::AddOutput(Builder& a_builder, const ClientKey& a_key)
{
	const auto depth = Bind::Srv(FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY)));
	const auto normals = Bind::Srv(FrameAnchors::EngineTexture(FrameAnchors::Colour(NORMALROUGHNESS)));
	const auto motion = Bind::Srv(FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGETS::kMOTION_VECTOR)));
	const auto copy = [&](std::string a_name, const Frame::DeclaredTexture2D& a_from, const Frame::DeclaredTexture2D& a_to) {
		a_builder.Add(CopyOf(std::move(a_name), *a_from, *a_to, 0, 0));
	};
	if (a_key.shape.tracedAO) {
		const auto constants = Bind::Constants(Offset(kRegionAO));
		std::vector<Bind> prepass{ Bind::Shared(), constants, depth, normals };
		for (uint mip = 0; mip < kAOMaxMips; ++mip)
			prepass.push_back(Bind::Uav(*aoPacked, mip));
		a_builder.Add(Dispatch{ .name = "ao-prepass", .program = aoPrepass.Get(), .bindings = std::move(prepass), .gate = kAOPrepass });
		a_builder.Add(Dispatch{ .name = "ao-main",
			.program = aoMain[a_key.shape.aoQuality].Get(),
			.bindings = { Bind::Shared(), constants, Bind::Srv(*aoPacked), normals, Bind::Srv(*occluders), Bind::SrvArray(TextureOf(*noise)), Bind::Uav(*aoRaw), Bind::Handle(pointSampler.Index()) },
			.gate = kAOMain });
		a_builder.Add(Dispatch{ .name = "ao-filter", .program = aoFilter.Get(), .bindings = { constants, Bind::Srv(*aoPacked), Bind::Srv(*aoRaw), Bind::Uav(*aoFiltered) }, .gate = kAOFilter });
		a_builder.Add(Dispatch{ .name = "ao-temporal",
			.program = aoTemporal.Get(),
			.bindings = Bindings(kRegionPack, { Bind::Srv(*aoPacked), Bind::Srv(*aoFiltered), Bind::Srv(*aoHistory), motion, Bind::Uav(*ao) }),
			.gate = kAOTemporal });
		copy("keep-ao", ao, aoHistory);
	}
	if (a_key.shape.lights) {
		a_builder.Add(Dispatch{ .name = "pack",
			.program = pack.Get(),
			.bindings = Bindings(kRegionPack, { depth, Bind::Srv(*current[kDepthNormal]), Bind::Srv(*current[kIrradianceAO]), normals, Bind::Srv(*current[kMoment]), Bind::Srv(*current[kAmbient]), Bind::Srv(*ao), Bind::Uav(*packed), Bind::Uav(*packedAmbient) }),
			.gate = kPack });
	}
	constexpr std::array<const char*, kHistories> names{ "keep-depth-normal", "keep-irradiance", "keep-stats", "keep-moment", "keep-ambient" };
	for (std::uint32_t i = 0; i < kHistories; ++i) {
		if (i != kAmbient || a_key.shape.ambient)
			copy(names[i], current[i], history[i]);
	}
}

bool RadianceCascades::Pass::Make(const ClientKey& a_key, FrameAnchors::ClientDesc& a_client)
{
	const uint count = CascadeCount(WorkSizeOf(a_key.render));
	auto& voxels = globals::features::radianceCascades.interiorVoxels;
	Builder builder(FrameAnchors::Anchor::DeferredPasses, kClientId, kOrder, latch, gate);
	AddNear(builder, a_key);
	if (a_key.shape.interior)
		voxels.AddPasses(builder, latch, kVoxelOffset, kEntries);
	AddCascades(builder, count);
	AddOutput(builder, a_key);
	const auto key = std::make_shared<const ClientKey>(a_key);
	a_client.id = kClientId;
	a_client.passes = builder.TakeOrFatal("Radiance Cascades");
	a_client.sharedConstants = true;
	a_client.gates = { gate };
	a_client.registerResources = [this, terrain = a_key.heightMap ? ORGTerrainShadows::Get().HeightTexture(a_key.heightMap) : nullptr](org::RenderGraph& a_graph) {
		for (const auto* set : { &current, &history })
			for (const auto& texture : *set)
				texture->Register(a_graph);
		for (const auto* pair : { &cascade, &moment, &open, &env })
			for (const auto& texture : *pair)
				texture->Register(a_graph);
		for (const auto* texture : { &radiance, &surface, &probes, &aoPacked, &aoRaw, &aoFiltered, &ao, &aoHistory, &packed, &packedAmbient })
			(*texture)->Register(a_graph);
		farLayer->Register(a_graph);
		albedo->Register(a_graph);
		occluders->Register(a_graph);
		noise->Register(a_graph);
		if (terrain)
			terrain->Register(a_graph);
		globals::features::radianceCascades.interiorVoxels.Register(a_graph);
	};
	a_client.commit = [this, key, count](const FrameAnchors::Point&) { Commit(*key, count); };
	a_client.active = [] { return true; };
	a_client.executed = [](const FrameAnchors::Point&) { globals::features::radianceCascades.interiorVoxels.Executed(); };
	return true;
}

RadianceCascades::PassCB RadianceCascades::Pass::Constants(const ClientKey& a_key)
{
	auto& feature = globals::features::radianceCascades;
	const auto& settings = feature.settings;
	const auto& key = a_key.shape;
	const auto work = WorkSizeOf(a_key.render);
	const auto world = Vars::WorldSize(Frame::Revision::Adopted());
	const auto held = Frame::Revision::Adopted().Extent(radiance);
	const Matrix proj = Snapshot::FrameCamera::Main().GetCameraProj().Transpose();

	PassCB cb{};
	cb.NDCToViewMul[0] = 2.0f / proj(0, 0);
	cb.NDCToViewMul[1] = -2.0f / proj(1, 1);
	cb.NDCToViewAdd[0] = -1.0f / proj(0, 0);
	cb.NDCToViewAdd[1] = 1.0f / proj(1, 1);
	cb.WorkSize[0] = work.width;
	cb.WorkSize[1] = work.height;
	cb.RcpWorkSize[0] = 1.0f / work.width;
	cb.RcpWorkSize[1] = 1.0f / work.height;
	cb.FullUVScale[0] = static_cast<float>(a_key.render.width) / (std::max)(world.width, 1u);
	cb.FullUVScale[1] = static_cast<float>(a_key.render.height) / (std::max)(world.height, 1u);
	cb.RcpTextureSize[0] = 1.0f / (std::max)(held[0], 1u);
	cb.RcpTextureSize[1] = 1.0f / (std::max)(held[1], 1u);
	cb.FullSize[0] = a_key.render.width;
	cb.FullSize[1] = a_key.render.height;

	cb.Thickness = settings.Thickness;
	cb.Strength = settings.Strength;
	cb.AOPower = settings.AOPower;
	cb.AORadius = settings.AORadius;
	cb.FrameIndex = globals::state->frameCount;
	cb.HistoryWeight = hasHistory ? settings.Temporal : 0.0f;
	// Every work pixel of a cascade-0 cell holds the probe once in four frames; a longer cycle crawls across surfaces.
	static constexpr float kProbeJitter[4][2] = { { -0.5f, -0.5f }, { 0.5f, 0.5f }, { 0.5f, -0.5f }, { -0.5f, 0.5f } };
	const auto& probeJitter = kProbeJitter[globals::state->frameCount % 4];
	cb.ProbeJitter[0] = probeJitter[0];
	cb.ProbeJitter[1] = probeJitter[1];

	cb.FarEnabled = key.farDivisor ? 1u : 0u;
	if (key.farDivisor) {
		cb.FarDims[0] = cb.FarDims[1] = 256u / key.farDivisor;
		cb.FarDims[2] = 128u / key.farDivisor;
	}
	cb.FarBounce = settings.FarBounce;
	cb.FarSky = settings.FarSky;
	cb.TerrainBound = cb.FarEnabled && a_key.heightMap && globals::terrainHeightMap && globals::terrainHeightMap->IsReady() ? 1u : 0u;
	if (cb.TerrainBound) {
		const float2 posRange = globals::terrainHeightMap->GetPosRange();
		cb.TerrainHeightRange[0] = posRange.x;
		cb.TerrainHeightRange[1] = posRange.y;
	}
	cb.MeasureAlbedo = cb.FarEnabled && settings.FarMeasureAlbedo ? 1u : 0u;
	cb.AlbedoReset = !measured || Snapshot::HistoryBreak() ? 1u : 0u;
	measured = cb.MeasureAlbedo != 0;

	cb.InteriorStrength = settings.InteriorStrength;
	if (settings.ReplaceAmbient && feature.LightsScene())
		cb.AmbientBounce = feature.AmbientKept();
	else
		cb.AmbientBounce = feature.InteriorLayerLights() ? settings.InteriorAmbientBounce : 1.0f;
	cb.MultiBounce = hasHistory ? settings.MultiBounce / std::max(settings.Strength, 1.0f) : 0.0f;

	cb.AmbientAmount = key.ambient ? settings.TracedAmbient : 0.0f;
	if (key.ambient && globals::features::skylighting.loaded && !Util::IsInterior())
		cb.EnvFlags |= kEnvSkylighting;
	if (globals::features::ibl.loaded)
		cb.EnvFlags |= kEnvIBL;
	return cb;
}

RadianceCascades::AOCB RadianceCascades::Pass::AOConstants(const PassCB& a_cb) const
{
	const uint width = a_cb.FullSize[0];
	const uint height = a_cb.FullSize[1];
	const uint packedResolution = width | (height << 16);
	const float projX = 2.0f / a_cb.NDCToViewMul[0];
	const float projY = -2.0f / a_cb.NDCToViewMul[1];
	const uint seed = HashFrame(globals::state->frameCount);
	const float apparentRadius = 2.0f * kAOMaxScreenRadius / projY;

	AOCB values{};
	values.PrepassPackedResolution = packedResolution;
	values.DepthScale = 1.0f;
	values.PrepassSeed = seed;
	values.MipCount = AOMipCount(width, height, kAOMaxMips);
	values.PackedResolution = packedResolution;
	values.RandomSeed = seed;
	values.NormalBias = std::sqrt(2.0f) / (projX * static_cast<float>(width));
	values.Radius = a_cb.AORadius;
	values.UnprojectParams[0] = a_cb.NDCToViewMul[0];
	values.UnprojectParams[1] = a_cb.NDCToViewMul[1];
	values.UnprojectParams[2] = a_cb.NDCToViewAdd[0];
	values.UnprojectParams[3] = a_cb.NDCToViewAdd[1];
	values.ProjectionParams[0] = 0.5f * projX;
	values.ProjectionParams[1] = -0.5f * projY;
	values.ProjectionParams[2] = -0.5f;
	values.ProjectionParams[3] = -0.5f;
	values.MaxApparentCircleRadiusCoefficient = apparentRadius / std::sqrt(apparentRadius * apparentRadius + 1.0f);
	values.MipBias = std::log2(projY * static_cast<float>(height) * 0.5f) + kAOMipBias;
	values.InverseMaxSlopeCompensation = 1.0f / kAOMaxSlopeCompensation;
	values.BackfaceThreshold = kAOBackfaceThreshold;
	values.FilterPackedResolution = packedResolution;
	values.DepthSensitivity = kAOFilterDepthSensitivity;
	values.NormalSensitivity = kAOFilterNormalSensitivity;
	return values;
}

void RadianceCascades::Pass::Commit(const ClientKey& a_key, uint a_cascades)
{
	auto& feature = globals::features::radianceCascades;
	const auto& settings = feature.settings;
	const auto run = RenderGraph::RunGate::Current();
	// a client made anew follows new textures, born without a history
	if (std::exchange(committed, &a_key) != &a_key || globals::state->ShouldResetHistory())
		hasHistory = false;
	const uint frame = globals::state->frameCount;
	PassCB cb = Constants(a_key);
	const auto write = [&](std::uint32_t a_region, const auto& a_value) { latch->WriteValue(run, Offset(a_region), a_value); };
	const uint width = cb.WorkSize[0];
	const uint height = cb.WorkSize[1];

	// the ambient taken out of the lit scene has Skylighting's occlusion whether or not the cascades trace it
	PassCB prepCB = cb;
	prepCB.EnvFlags |= globals::features::skylighting.loaded ? kEnvSkylighting : 0u;
	const auto ambientCover = feature.AmbientCover();
	prepCB.InteriorCover = ambientCover.centre;
	prepCB.InteriorFade = ambientCover.fade;
	write(kRegionPrep, prepCB);
	gate->OpenDispatch(kPrep, Groups(width), Groups(height));
	// two texels past the region in use: rounding, and the neighbour a filtered read takes in
	for (uint mip = 1; mip < kSurfaceMips; ++mip)
		gate->OpenDispatch(kDownsample + mip - 1, Groups((width >> mip) + 2), Groups((height >> mip) + 2));
	if (cb.FarEnabled) {
		if (cb.MeasureAlbedo)
			gate->OpenDispatch(kAlbedo, 1);
		write(kRegionFar, cb);
		gate->OpenDispatch(kFar, Groups(cb.FarDims[0], 4), Groups(cb.FarDims[1], 4), Groups(cb.FarDims[2], 4));
	}

	if (a_key.shape.interior && feature.interiorVoxels.Commit(*latch, *gate, kVoxelOffset, kEntries, { .halfRate = settings.InteriorHalfRate, .sunOn = globals::features::interiorSun.IsActiveInteriorSun(), .multiBounce = settings.MultiBounce })) {
		const auto cover = feature.interiorVoxels.GetCover();
		cb.InteriorCover = cover.centre;
		cb.InteriorFade = cover.fade;
		cb.InteriorReach = settings.InteriorScreenReach;
	}

	const auto& layout = kLayouts[settings.Quality];
	for (uint c = a_cascades; c-- > 0;) {
		const bool top = c + 1 == a_cascades;
		const uint bits = layout[c].directionBits;
		const uint sharedBits = c > 0 ? bits - layout[c - 1].directionBits : bits;
		uint groups[2];
		for (uint axis = 0; axis < 2; ++axis) {
			cb.TileBits[axis] = TileBits(bits, axis);
			cb.ParentTileBits[axis] = top ? 0 : TileBits(layout[c + 1].directionBits, axis);
			cb.SiblingBits[axis] = TileBits(sharedBits, axis);
			cb.ParentProbes[axis] = ProbeCount(cb.WorkSize[axis], c + 1);
			groups[axis] = Groups(ProbeCount(cb.WorkSize[axis], c) << cb.TileBits[axis]);
		}
		cb.CascadeIndex = c;
		cb.StepCount = layout[c].steps;
		// the first cascade's steps are even, the others' grow with the distance
		const float start = IntervalStart(c);
		const float end = IntervalStart(c + 1);
		cb.IntervalStart = start;
		cb.StepGrowth = c == 0 ? 1.0f : std::pow(end / start, 1.0f / cb.StepCount);
		cb.StepLength = c == 0 ? end / cb.StepCount : 0.0f;
		write(kRegionCascade + c, cb);
		gate->OpenDispatch(kCascade + c, groups[0], groups[1]);
	}
	// each group writes 6x6 pixels and shares the ring round them
	gate->OpenDispatch(kResolve, Groups(width, 6), Groups(height, 6));

	const uint fullWidth = cb.FullSize[0];
	const uint fullHeight = cb.FullSize[1];
	if (a_key.shape.tracedAO) {
		write(kRegionAO, AOConstants(cb));
		cb.DetailAO = 1;
		cb.DetailAOHistory = hasHistory && frame - aoFrame <= 1u ? settings.Temporal : 0.0f;
		aoFrame = frame;
		gate->OpenDispatch(kAOPrepass, Groups(fullWidth), Groups(fullHeight));
		gate->OpenDispatch(kAOMain, Groups(fullWidth, 16), Groups(fullHeight, 16));
		gate->OpenDispatch(kAOFilter, Groups(fullWidth, 16), Groups(fullHeight, 16));
		gate->OpenDispatch(kAOTemporal, Groups(fullWidth), Groups(fullHeight));
	}
	write(kRegionPack, cb);
	if (a_key.shape.lights)
		gate->OpenDispatch(kPack, Groups(fullWidth), Groups(fullHeight));
	hasHistory = true;
}

RadianceCascades::RadianceCascades() = default;
RadianceCascades::~RadianceCascades() = default;

void RadianceCascades::SetupResources()
{
	interiorVoxels.SetupResources();
	pass = std::make_unique<Pass>();
	pass->Setup();
}

void RadianceCascades::ClearShaderCache()
{
	if (pass)
		pass->hasHistory = false;
}

void RadianceCascades::Prepass()
{
	RefreshE11Overlay();
	ApplyVanillaSSAO();
	const auto main = globals::deferred ? static_cast<std::uint32_t>(globals::deferred->forwardRenderTargets[0]) : 0u;
	if (!pass || !main)
		return;
	const bool runs = settings.Enabled && !globals::state->isMapMenuOpen;
	interiorVoxels.Update(runs && InteriorLayerActive());
	if (!runs) {
		pass->shape.Observe(std::nullopt);
		pass->hasHistory = false;
		return;
	}
	const bool lights = LightsScene();
	pass->shape.Observe(Shape{ .lights = lights,
		.ambient = lights && settings.TracedAmbient > 0.0f,
		.tracedAO = lights && settings.AOSource == kAOTraced,
		.interior = InteriorLayerActive(),
		.aoQuality = settings.AOQuality,
		.farDivisor = FarLayerActive() ? (settings.ExteriorResolution == kExteriorQuarter ? 4u : 2u) : 0u,
		.main = main });
}

RadianceCascades::ProbeSources RadianceCascades::GetProbeSources() const
{
	const auto* running = pass && pass->client.Registered() ? pass->Running() : nullptr;
	if (!running || globals::state->isMapMenuOpen)
		return {};
	ProbeSources sources{ .lights = running->lights && LightsScene(), .farSky = settings.FarSky };
	if (running->farDivisor) {
		sources.farDims[0] = sources.farDims[1] = 256u / running->farDivisor;
		sources.farDims[2] = 128u / running->farDivisor;
	}
	return sources;
}

RadianceCascades::CommonBufferData RadianceCascades::GetCommonBufferData() const
{
	const auto* running = pass ? pass->Running() : nullptr;
	const bool lights = running && running->lights && LightsScene() && !globals::state->isMapMenuOpen;
	const bool replace = lights && settings.ReplaceAmbient;
	const auto cover = AmbientCover();
	uint flags = replace ? kReplacesAmbient : 0u;
	if (lights && running->tracedAO && settings.BentNormals && settings.AOPower > 0.0f)
		flags |= kBentNormals;
	return { flags, replace ? AmbientKept() : 1.0f, cover.centre, cover.fade };
}
