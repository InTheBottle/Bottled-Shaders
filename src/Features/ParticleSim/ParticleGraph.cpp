// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/ParticleSim/ParticleGraph.h"

#include "Deferred.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/CloudShadows.h"
#include "Features/CloudShadows/ORGCloudShadows.h"
#include "Features/Effects11.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/IBL.h"
#include "Features/IBL/ORGIBL.h"
#include "Features/LightLimitFix.h"
#include "Features/LightLimitFix/ORGLightCulling.h"
#include "Features/LightLimitFix/ORGLocalShadows.h"
#include "Features/ParticleSim.h"
#include "Features/PhysicalSky.h"
#include "Features/PhysicalSky/ORGVolumetricClouds.h"
#include "Features/Skylighting.h"
#include "Features/Skylighting/ORGSkylighting.h"
#include "Features/SnowCover.h"
#include "Features/SnowDeformation.h"
#include "Features/TerrainBlending.h"
#include "Features/TerrainShadows.h"
#include "Features/TerrainShadows/ORGTerrainShadows.h"
#include "Features/UnifiedWater.h"
#include "Features/VolumetricShadows.h"
#include "Features/VolumetricShadows/ORGVolumetricShadows.h"
#include "Features/WorldOverlays.h"
#include "Globals.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FileTexture.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/BufferUploads.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "Snapshot/Publication.h"
#include "Wind.h"

#include "../../../features/Particle Simulation/Shaders/ParticleSim/PixelTableList.hlsli"

#include <DirectXTex.h>
#include <Render/ConstantViews.h>
#include <Render/LatchBlock.h>
#include <Resources/GloballyIndexedResource.h>

namespace
{
	using Bind = RenderGraph::AnchorPasses::Bind;
	using Defines = std::vector<std::pair<std::string, std::string>>;

	constexpr const char* kClientId = "cs.particles";
	constexpr std::uint32_t kBuffered = ParticleSim::kMaxParticles + ParticleSim::kMaxLeaves;
	constexpr std::uint32_t kGroup = 64;          // SimulateCS.hlsl's
	constexpr std::uint32_t kQuadVertices = 6;    // ParticleSim::QuadCorner
	constexpr std::uint32_t kCloudQuads = 3;      // per sprite, in ParticleVS.hlsl
	constexpr std::array<float, 4> kNoFront{ 1.0e9f, 1.0e9f, 1.0e9f, 1.0e9f };

	constexpr std::uint32_t kDyeSize = 512;
	constexpr std::uint32_t kDyeGroup = 8;
	constexpr float kDyeExtent = 4096.0f;
	constexpr float kDyeHalfLife = 14.0f;
	constexpr float kDyeDiffusionRate = 3.0f;
	constexpr float kDyeFlowSpeed = 45.0f;

	/** @brief DyeValues in DyeCS.hlsl. */
	struct DyeFrame
	{
		float2 Centre;
		float2 PreviousCentre;
		float Extent;
		float TexelSize;
		float FlowStep;
		float Diffusion;
		float Decay;
		std::uint32_t BlobCount;
		float2 FlowOffset;
		float2 FlowSize;
		float2 Padding;
		float4 Blobs[ParticleSim::kMaxDyeLeaks];
	};
	static_assert(sizeof(DyeFrame) == 192);

	// The latch. The frame's values are constant buffers, the lights latch loads.
	constexpr std::uint32_t kMainOffset = 0;
	constexpr std::uint32_t kFrontOffset = 1024;
	constexpr std::uint32_t kSolidOffset = 2048;
	constexpr std::uint32_t kDyeOffset = 3072;
	constexpr std::uint32_t kSunShadowOffset = 3328;
	constexpr std::uint32_t kStrictLightsOffset = 3840;
	constexpr std::uint32_t kLatchBytes = 5120;
	static_assert(sizeof(ParticleSim::FrameData) <= kFrontOffset - kMainOffset);
	static_assert(sizeof(Deferred::DirectionalShadowLightData) <= kStrictLightsOffset - kSunShadowOffset);
	static_assert(sizeof(LightLimitFix::StrictLightDataCB) <= kLatchBytes - kStrictLightsOffset);
	static_assert(kFrontOffset % org::ConstantViews::kAlignment == 0 && kDyeOffset % org::ConstantViews::kAlignment == 0);

	using Handle = ShaderBindings::Handle;
	using Latch = ShaderBindings::Latch;

	// The push blocks, in the order of the shaders' resource lists
	struct SpawnBlock
	{
		SharedConstants::Handles shared;
		Handle sceneDepth, albedo, normalRoughness, snowMap, events, probes, blanket, field, particles, linearSampler, frame;
	};
	struct SimulateBlock
	{
		SharedConstants::Handles shared;
		Handle particles, zenith, frame;
	};
	struct DyeBlock
	{
		Handle previous, flow, dye, linearClamp, frame;
	};
	struct DrawBlock
	{
		SharedConstants::Handles shared;
		Handle frame, particles, occluders;
		Latch table, strictLights, sunShadow;
		Handle linearSampler, sceneDepth, shadowMask, front;
	};
	struct CloudBlock
	{
		SharedConstants::Handles shared;
		Handle frame, clouds;
		Latch table, strictLights, sunShadow;
		Handle linearSampler, sceneDepth, shadowMask, front, sheet, mist, cloudSampler, mistSampler;
	};
	struct CompositeBlock
	{
		Handle accumulation, revealage;
	};
	static_assert(sizeof(DrawBlock) == 68 && sizeof(CloudBlock) == 80);

#define PARTICLE_PIXEL_COUNT(N) +1
	constexpr std::size_t kTableEntries = 0 PARTICLE_PIXEL_TABLE(PARTICLE_PIXEL_COUNT);
#undef PARTICLE_PIXEL_COUNT

	enum GateEntry : std::uint32_t
	{
		kClearFront,
		kClearAccumulation,
		kClearRevealage,
		kCloudFront,
		kCloudAccumulate,
		kClearParticles,
		kSpawn,
		kSimulate,
		kClearDye,
		kCopyDye,
		kDyeStep,
		kParticleAccumulate,
		kComposite,
		kCloudMain,
		kParticleMain,
		kGateEntries
	};

	enum UploadTarget : std::uint32_t
	{
		kToEvents,
		kToClouds,
		kToOccluders
	};

	/** @brief The current's map, an engine texture. */
	struct Flow
	{
		std::uint32_t index = DCLF::GpuTextures::kInvalid;
		std::shared_ptr<const void> owner;

		bool operator==(const Flow&) const = default;
	};

	struct Seen
	{
		WorldOverlays::SkyReads sky{};
		std::uint32_t snowMap = 0;
		bool cloudShadows = false;
		bool terrain = false;
		bool localShadows = false;
		bool shadowCopy = false;
		bool sheet = false;
		bool wboit = false;
		Flow flow{};

		bool operator==(const Seen&) const = default;
	};

	struct ClientKey
	{
		std::shared_ptr<const RasterProgram> cloudFront, cloudAccumulate, cloudMain, particleAccumulate, particleMain, composite;
		Seen seen{};
		bool ibl = false;

		bool operator==(const ClientKey&) const = default;
	};

	constexpr rhi::BlendAttachment kPremultiplied{ .enable = true,
		.srcColor = rhi::BlendFactor::One,
		.dstColor = rhi::BlendFactor::InvSrcAlpha,
		.srcAlpha = rhi::BlendFactor::Zero,
		.dstAlpha = rhi::BlendFactor::One };

	D3D11_BUFFER_DESC StructuredDesc(std::uint32_t a_count, std::uint32_t a_stride, bool a_write)
	{
		return { .ByteWidth = a_count * a_stride,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | (a_write ? static_cast<UINT>(D3D11_BIND_UNORDERED_ACCESS) : 0u),
			.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
			.StructureByteStride = a_stride };
	}

	std::unique_ptr<GraphResources::StructuredBuffer> MakeBuffer(const char* a_name, std::uint32_t a_count, std::uint32_t a_stride, bool a_write = false)
	{
		return std::make_unique<GraphResources::StructuredBuffer>(StructuredDesc(a_count, a_stride, a_write), a_count, a_name,
			GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent });
	}

	std::shared_ptr<org::OwnedDescriptorBinding> MakeSampler(bool a_wrapU, bool a_wrapV)
	{
		D3D11_SAMPLER_DESC desc{};
		desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		desc.AddressU = a_wrapU ? D3D11_TEXTURE_ADDRESS_WRAP : D3D11_TEXTURE_ADDRESS_CLAMP;
		desc.AddressV = a_wrapV ? D3D11_TEXTURE_ADDRESS_WRAP : D3D11_TEXTURE_ADDRESS_CLAMP;
		desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		desc.MaxLOD = D3D11_FLOAT32_MAX;
		return std::make_shared<org::OwnedDescriptorBinding>(ShaderBindings::CreateSamplerFromD3D11(desc));
	}

	Defines ComputeDefines()
	{
		Defines defines;
		if (globals::features::skylighting.loaded)
			defines.emplace_back("SKYLIGHTING", "");
		if (globals::features::terrainBlending.loaded)
			defines.emplace_back("TERRAIN_BLENDING", "");
		if (globals::features::effects11.loaded)
			defines.emplace_back("EFFECTS11", "");
		return defines;
	}

	Defines PixelDefines()
	{
		auto defines = ComputeDefines();
		if (globals::features::ibl.loaded)
			defines.emplace_back("IBL", "");
		if (globals::features::exponentialHeightFog.loaded)
			defines.emplace_back("EXP_HEIGHT_FOG", "");
		if (globals::features::lightLimitFix.loaded)
			defines.emplace_back("LIGHT_LIMIT_FIX", "");
		if (globals::features::terrainShadows.loaded)
			defines.emplace_back("TERRAIN_SHADOWS", "");
		if (globals::features::cloudShadows.loaded)
			defines.emplace_back("CLOUD_SHADOWS", "");
		if (globals::features::physicalSky.loaded)
			defines.emplace_back("PHYSICAL_SKY", "");
		if (globals::features::volumetricShadows.loaded)
			defines.emplace_back("VOLUMETRIC_SHADOWS", "");
		return defines;
	}

	std::vector<RasterProgram::Target> MainTarget(rhi::BlendAttachment a_blend)
	{
		a_blend.writeMask = static_cast<rhi::ColorWriteEnable>(rhi::ColorWriteEnable::R | rhi::ColorWriteEnable::G | rhi::ColorWriteEnable::B);
		return { { .format = WorldOverlays::MainFormat(), .blend = a_blend } };
	}

	std::vector<RasterProgram::Target> AccumulationTargets()
	{
		constexpr rhi::BlendAttachment add{ .enable = true, .srcColor = rhi::BlendFactor::One, .dstColor = rhi::BlendFactor::One, .srcAlpha = rhi::BlendFactor::One, .dstAlpha = rhi::BlendFactor::One };
		constexpr rhi::BlendAttachment reveal{ .enable = true, .srcColor = rhi::BlendFactor::One, .dstColor = rhi::BlendFactor::One, .srcAlpha = rhi::BlendFactor::Zero, .dstAlpha = rhi::BlendFactor::InvSrcAlpha };
		return { { .format = rhi::Format::R16G16B16A16_Float, .blend = add }, { .format = rhi::Format::R16G16B16A16_Float, .blend = reveal } };
	}

	std::vector<RasterProgram::Target> FrontTarget()
	{
		return { { .format = rhi::Format::R32_Float,
			.blend = { .enable = true,
				.srcColor = rhi::BlendFactor::One,
				.dstColor = rhi::BlendFactor::One,
				.colorOp = rhi::BlendOp::Min,
				.srcAlpha = rhi::BlendFactor::One,
				.dstAlpha = rhi::BlendFactor::One,
				.alphaOp = rhi::BlendOp::Min,
				.writeMask = rhi::ColorWriteEnable::R } } };
	}

	RenderGraph::Frame::DeclaredProgram<RasterProgram> DeclareDraw(std::string a_name, bool a_cloud, std::vector<RasterProgram::Target> (*a_targets)())
	{
		return WorldOverlays::DeclareRaster(std::move(a_name), [a_cloud, a_targets] {
			auto defines = PixelDefines();
			if (a_cloud)
				defines.emplace_back("MOUNTAIN_CLOUD", "");
			return RasterProgram::Desc{ .pixelSource = "ParticleSim/ParticlePS.hlsl",
				.vertexSource = "ParticleSim/ParticleVS.hlsl",
				.constantWords = a_cloud ? ShaderBindings::Words<CloudBlock>() : ShaderBindings::Words<DrawBlock>(),
				.defines = RenderGraph::AnchorPasses::Defines(defines),
				.targets = a_targets() };
		});
	}

	RenderGraph::Frame::DeclaredTexture2D DeclareScreen(const char* a_name, DXGI_FORMAT a_format)
	{
		using namespace RenderGraph::Frame;
		return DeclareTexture2D(a_name,
			SizedDesc2D{ DependsOn(Vars::RenderSize(), Vars::DisplaySize()),
				[a_format](const Inputs& a_in) {
					const auto size = Vars::WorldSize(a_in);
					return D3D11_TEXTURE2D_DESC{ .Width = size.width, .Height = size.height, .MipLevels = 1, .ArraySize = 1, .Format = a_format, .SampleDesc = { .Count = 1 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS };
				} },
			GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient });
	}

	RenderGraph::Frame::DeclaredTexture2D DeclareDye(std::string a_name, const GraphResources::Options& a_options)
	{
		return RenderGraph::Frame::DeclareTexture2D(std::move(a_name), RenderGraph::Frame::Dependencies{},
			[](const RenderGraph::Frame::Inputs&) {
				return D3D11_TEXTURE2D_DESC{ .Width = kDyeSize, .Height = kDyeSize, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R16G16_FLOAT, .SampleDesc = { .Count = 1 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
			},
			a_options);
	}
}

struct ParticleGraph::Impl
{
	RenderGraph::Programs::Fixed<ComputeProgram> spawn, simulate, clearParticles, dyeProgram;
	RenderGraph::Frame::DeclaredProgram<RasterProgram> cloudFront, cloudAccumulate, cloudMain, particleAccumulate, particleMain, compositeProgram;

	std::unique_ptr<GraphResources::StructuredBuffer> particles, events, clouds, occluders;
	RenderGraph::Frame::DeclaredTexture2D accumulation, revealage, front, dye, dyeBefore;
	std::unique_ptr<GraphResources::Texture2D> sheet, mist, noise;
	std::shared_ptr<org::OwnedDescriptorBinding> linearSampler, cloudSampler, mistSampler;
	std::shared_ptr<RenderGraph::BufferUploads> uploads;
	std::shared_ptr<org::LatchBlock> latch;
	std::shared_ptr<RenderGraph::RunGate> gate;
	RenderGraph::Frame::Observed<Seen> observed{ "ParticleSim.Reads" };
	RenderGraph::Frame::DeclaredClient client;

	// What the buffers hold
	std::shared_ptr<const std::vector<ParticleSim::CloudSprite>> sentClouds;
	std::shared_ptr<const std::vector<ParticleSim::SmokeOccluder>> sentOccluders;
	bool clearPending = true;
	bool clearCommitted = false;
	bool dyeActive = false;
	float2 dyeCentre{};
	std::uint64_t frames = 0;

	std::vector<Bind> PixelTable(const ClientKey& a_key) const;
	void Declare(const ClientKey& a_key, FrameAnchors::ClientDesc& a_client);
	void Commit(const ClientKey& a_key);
	void CommitDye(const ParticleSim::Block& a_block, float a_deltaTime, bool a_flow);
};

ParticleGraph::ParticleGraph() :
	impl(std::make_unique<Impl>())
{
	using namespace RenderGraph::Frame;
	auto& p = *impl;
	const auto queue = [](const char* a_source, std::uint32_t a_words, const Defines& a_defines = {}, const wchar_t* a_entry = L"main") {
		return RenderGraph::Programs::Queue("ParticleSim",
			ComputeProgram::Desc{ .source = a_source, .entry = a_entry, .constantWords = a_words, .defines = RenderGraph::AnchorPasses::Defines(a_defines) });
	};
	const auto compute = ComputeDefines();
	p.spawn = queue("ParticleSim/SpawnCS.hlsl", ShaderBindings::Words<SpawnBlock>(), compute);
	p.simulate = queue("ParticleSim/SimulateCS.hlsl", ShaderBindings::Words<SimulateBlock>(), compute);
	p.clearParticles = queue("ParticleSim/SimulateCS.hlsl", ShaderBindings::Words<SimulateBlock>(), {}, L"ClearMain");
	p.dyeProgram = queue("ParticleSim/DyeCS.hlsl", ShaderBindings::Words<DyeBlock>());

	p.cloudFront = DeclareDraw("ParticleSim::CloudFront", true, &FrontTarget);
	p.cloudAccumulate = DeclareDraw("ParticleSim::CloudAccumulate", true, &AccumulationTargets);
	p.cloudMain = DeclareDraw("ParticleSim::Clouds", true, [] { return MainTarget(kPremultiplied); });
	p.particleAccumulate = DeclareDraw("ParticleSim::Accumulate", false, &AccumulationTargets);
	p.particleMain = DeclareDraw("ParticleSim::Particles", false, [] { return MainTarget(kPremultiplied); });
	p.compositeProgram = WorldOverlays::DeclareRaster("ParticleSim::Composite", [] {
		auto blend = kPremultiplied;
		blend.dstColor = rhi::BlendFactor::SrcAlpha;
		return RasterProgram::Desc{ .pixelSource = "ParticleSim/WBOITComposite.hlsl",
			.pixelEntry = L"PSMain",
			.vertexSource = "ParticleSim/WBOITComposite.hlsl",
			.vertexEntry = L"VSMain",
			.constantWords = ShaderBindings::Words<CompositeBlock>(),
			.targets = MainTarget(blend) };
	});

	p.particles = MakeBuffer("ParticleSim::ParticleBuffer", kBuffered, sizeof(ParticleSim::Particle), true);
	p.events = MakeBuffer("ParticleSim::Events", ParticleSim::kMaxEventsPerFrame, sizeof(ParticleSim::SpawnEvent));
	p.clouds = MakeBuffer("ParticleSim::CloudSprites", ParticleSim::kMaxCloudSprites, sizeof(ParticleSim::CloudSprite));
	p.occluders = MakeBuffer("ParticleSim::SmokeOccluders", ParticleSim::kMaxSmokePuffs, sizeof(ParticleSim::SmokeOccluder));
	p.uploads = RenderGraph::BufferUploads::Create("Particle Simulation", { p.events.get(), p.clouds.get(), p.occluders.get() });

	p.accumulation = DeclareScreen("ParticleSim::Accumulation", DXGI_FORMAT_R16G16B16A16_FLOAT);
	p.revealage = DeclareScreen("ParticleSim::Revealage", DXGI_FORMAT_R16G16B16A16_FLOAT);
	p.front = DeclareScreen("ParticleSim::FrontDepth", DXGI_FORMAT_R32_FLOAT);
	p.dye = DeclareDye(std::string(kDyeId), { .lifetime = GraphResources::Lifetime::Persistent, .birth = Birth::Zero() });
	p.dyeBefore = DeclareDye("ParticleSim::DyeBefore", { .lifetime = GraphResources::Lifetime::Transient });
	PublishedResources::Publish(*p.dye);
	p.noise = RenderGraph::PublishFileTexture("Data\\Shaders\\Common\\BlueNoise\\STBN.dds", "ParticleSim::BlueNoise");

	p.linearSampler = MakeSampler(false, false);
	p.cloudSampler = MakeSampler(true, false);
	p.mistSampler = MakeSampler(true, true);
	p.latch = RenderGraph::MakeLatch("cs.particles.latch", kLatchBytes);
	p.gate = RenderGraph::RunGate::Create("cs.particles.gate", kGateEntries);

	p.client = DeclareClient<ClientKey>(
		kClientId, DependsOn(p.observed.Var(), Vars::RenderSize(), globals::features::ibl.settings.EnableIBL),
		[&p](const Inputs& a_in) -> std::optional<ClientKey> {
			const auto* seen = p.observed.Get(a_in);
			if (!seen)
				return std::nullopt;
			const auto& ibl = globals::features::ibl;
			return ClientKey{ p.cloudFront.For(a_in), p.cloudAccumulate.For(a_in), p.cloudMain.For(a_in), p.particleAccumulate.For(a_in), p.particleMain.For(a_in),
				p.compositeProgram.For(a_in), *seen, ibl.loaded && a_in.Get(ibl.settings.EnableIBL) != 0 };
		},
		[&p](const ClientKey& a_key, FrameAnchors::ClientDesc& a_client) {
			p.Declare(a_key, a_client);
			return true;
		});
}

ParticleGraph::~ParticleGraph() = default;

void ParticleGraph::Observe()
{
	auto& p = *impl;
	const auto* block = Snapshot::CurrentBlock<ParticleSim::Block>();
	if (!block || !block->dye.active)
		p.dyeActive = false;

	if (const auto images = globals::features::particleSim.TakeCloudImages()) {
		if (images->sheet)
			p.sheet = RenderGraph::MakeImageTexture(*images->sheet, "ParticleSim::CloudSheet");
		if (images->mist)
			p.mist = RenderGraph::MakeImageTexture(*images->mist, "ParticleSim::MistTile");
	}

	Seen seen;
	seen.sky = WorldOverlays::SeeSky();
	seen.cloudShadows = seen.sky.clouds && ORGVolumetricClouds::OutputsWritten();
	seen.terrain = globals::features::terrainShadows.IsShadowMapReady();
	const auto& lights = globals::features::lightLimitFix;
	seen.localShadows = lights.loaded && lights.IsLocalShadowCacheActive() && lights.GetLocalShadowDataSRV();
	const auto& shadows = globals::features::volumetricShadows;
	seen.shadowCopy = shadows.loaded && shadows.sharedShadowMapWritten;
	if (const auto* snow = globals::features::snowCover.loaded ? Snapshot::CurrentBlock<SnowCover::Block>() : nullptr)
		seen.snowMap = snow->map;
	seen.sheet = p.sheet != nullptr;
	const auto* latest = p.observed.Latest();
	seen.wboit = block ? block->wboit : latest && latest->wboit;
	if (const auto& water = globals::features::unifiedWater; water.loaded) {
		DCLF::GpuTextures::Binding flow;
		if (auto* view = water.GetFlowmapSRV(); view && DCLF::GpuTextures::Get().ResolveBinding(view).Take(flow).Ready())
			seen.flow = { flow.index, std::move(flow.owner) };
	}
	p.observed.Observe(seen);
}

float4 ParticleGraph::WaterDyeWindow() const
{
	return impl->dyeActive ? float4{ impl->dyeCentre.x, impl->dyeCentre.y, kDyeExtent, 1.0f } : float4{};
}

std::uint64_t ParticleGraph::RenderedFrames() const
{
	return impl->frames;
}

std::vector<Bind> ParticleGraph::Impl::PixelTable(const ClientKey& a_key) const
{
	const auto& seen = a_key.seen;
	const auto null = Bind::Handle(WorldOverlays::NullTexture());
	const auto when = [&null](bool a_have, std::string_view a_id, org::SRVViewType a_view = static_cast<org::SRVViewType>(UINT32_MAX)) {
		return a_have ? Bind::Published(a_id, static_cast<std::uint32_t>(a_view)) : null;
	};
	const bool lights = globals::features::lightLimitFix.loaded;
	auto table = WorldOverlays::SkyTable(seen.sky);
	table.insert(table.end(),
		{ when(seen.cloudShadows, ORGVolumetricClouds::kShadowVolumeId), when(seen.cloudShadows, ORGVolumetricClouds::kCloudShadowMeanId),
			when(seen.terrain, ORGTerrainShadows::kShadowHeightId),
			globals::features::cloudShadows.loaded ? Bind::Published(ORGCloudShadows::PublishedLayerId(CloudShadows::kMaxCloudLayers - 1), static_cast<std::uint32_t>(org::SRVViewType::TextureCube)) : null,
			when(seen.shadowCopy, ORGVolumetricShadows::kShadowCopyId), when(a_key.ibl, ORGIBL::kEnvId), when(a_key.ibl, ORGIBL::kSkyId),
			when(globals::features::skylighting.loaded, ORGSkylighting::kProbeArrayId), when(lights, ORGLightCulling::kLightsId), when(lights, ORGLightCulling::kLightIndexListId),
			when(lights, ORGLightCulling::kLightGridId), when(seen.localShadows, ORGLocalShadows::kDataId),
			when(seen.localShadows, ORGLocalShadows::kCacheId, org::SRVViewType::Texture2DArrayFull), Bind::SrvArray(RenderGraph::AnchorPasses::TextureOf(*noise)) });
	if (table.size() != kTableEntries)
		RenderGraph::Fatal("Particle Simulation", "the pixel table does not match PixelTableList.hlsli");
	return table;
}

void ParticleGraph::Impl::Declare(const ClientKey& a_key, FrameAnchors::ClientDesc& a_client)
{
	using namespace RenderGraph::AnchorPasses;
	const auto& seen = a_key.seen;
	const auto null = Bind::Handle(WorldOverlays::NullTexture());
	const auto main = WorldOverlays::MainColour();
	const auto depth = Bind::Srv(WorldOverlays::MainDepth());
	const auto mask = Bind::Srv(FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGETS::kSHADOW_MASK)));
	const auto linear = Bind::Handle(linearSampler->Index());
	const auto table = PixelTable(a_key);
	const auto frontDepth = seen.wboit ? Bind::Srv(*front) : null;

	const auto cloudBinds = [&](std::uint32_t a_frame, const Bind& a_front) {
		return std::vector<Bind>{ Bind::Shared(), Bind::Constants(a_frame), Bind::Srv(*clouds), Bind::Table(), Bind::Latch(kStrictLightsOffset), Bind::Latch(kSunShadowOffset), linear, depth, mask,
			a_front, Bind::Srv(*sheet), mist ? Bind::Srv(*mist) : null, Bind::Handle(cloudSampler->Index()), Bind::Handle(mistSampler->Index()) };
	};
	const auto particleBinds = [&](std::uint32_t a_frame) {
		return std::vector<Bind>{ Bind::Shared(), Bind::Constants(a_frame), Bind::Srv(*particles), Bind::Srv(*occluders), Bind::Table(), Bind::Latch(kStrictLightsOffset), Bind::Latch(kSunShadowOffset),
			linear, depth, mask, frontDepth };
	};

	Builder builder(FrameAnchors::Anchor::EngineDraws, kClientId, WorldOverlays::kParticles, latch, gate);
	builder.Add("upload", FrameAnchors::PassKind::Copy, uploads->Pass({}, FrameAnchors::Anchor::EngineDraws, 0).make, true);
	if (seen.wboit) {
		builder.Add(ClearOf("clear-front", *front, kNoFront, kClearFront));
		builder.Add(ClearOf("clear-accumulation", *accumulation, {}, kClearAccumulation));
		builder.Add(ClearOf("clear-revealage", *revealage, { 0.0f, 0.0f, 0.0f, 1.0f }, kClearRevealage));
		if (seen.sheet) {
			builder.Add(Draw{ .name = "clouds.front", .program = a_key.cloudFront, .bindings = cloudBinds(kFrontOffset, null), .target = TextureOf(*front), .gate = kCloudFront, .table = table });
			builder.Add(Draw{ .name = "clouds",
				.program = a_key.cloudAccumulate,
				.bindings = cloudBinds(kMainOffset, frontDepth),
				.target = TextureOf(*accumulation),
				.extraTargets = { TextureOf(*revealage) },
				.gate = kCloudAccumulate,
				.table = table });
		}
	}

	const auto simulateBinds = [&](const Bind& a_zenith) { return std::vector<Bind>{ Bind::Shared(), Bind::Uav(*particles), a_zenith, Bind::Constants(kMainOffset) }; };
	const bool skylighting = globals::features::skylighting.loaded;
	const bool deformation = globals::features::snowDeformation.loaded;
	builder.Add(Dispatch{ .name = "clear", .program = clearParticles.Get(), .bindings = simulateBinds(null), .gate = kClearParticles });
	builder.Add(Dispatch{ .name = "spawn",
		.program = spawn.Get(),
		.bindings = { Bind::Shared(), depth, Bind::Srv(FrameAnchors::EngineTexture(FrameAnchors::Colour(ALBEDO))), Bind::Srv(FrameAnchors::EngineTexture(FrameAnchors::Colour(NORMALROUGHNESS))),
			globals::features::snowCover.loaded ? Bind::Published(SnowCover::MapIds()[seen.snowMap]) : null, Bind::Srv(*events),
			skylighting ? Bind::Published(ORGSkylighting::kProbeArrayId) : null, deformation ? Bind::Published(SnowDeformation::kBlanketId) : null,
			deformation ? Bind::Published(SnowDeformation::kFieldId) : null, Bind::Uav(*particles), linear, Bind::Constants(kMainOffset) },
		.gate = kSpawn });
	builder.Add(Dispatch{ .name = "simulate", .program = simulate.Get(), .bindings = simulateBinds(skylighting ? Bind::Published(ORGSkylighting::kZenithId) : null), .gate = kSimulate });

	auto clearDye = ClearOf("clear-dye", *dye, {}, kClearDye);
	builder.Add(std::move(clearDye));
	auto copyDye = CopyOf("copy-dye", *dye, *dyeBefore, kDyeSize, kDyeSize);
	copyDye.gate = kCopyDye;
	builder.Add(std::move(copyDye));
	builder.Add(Dispatch{ .name = "dye",
		.program = dyeProgram.Get(),
		.bindings = { Bind::Srv(*dyeBefore), seen.flow.owner ? Bind::Handle(seen.flow.index) : null, Bind::Uav(*dye), linear, Bind::Constants(kDyeOffset) },
		.gate = kDyeStep });

	if (seen.wboit) {
		builder.Add(Draw{ .name = "particles",
			.program = a_key.particleAccumulate,
			.bindings = particleBinds(kMainOffset),
			.target = TextureOf(*accumulation),
			.extraTargets = { TextureOf(*revealage) },
			.gate = kParticleAccumulate,
			.table = table });
		builder.Add(Draw{ .name = "composite", .program = a_key.composite, .bindings = { Bind::Srv(*accumulation), Bind::Srv(*revealage) }, .target = main, .gate = kComposite });
	} else if (seen.sheet) {
		builder.Add(Draw{ .name = "clouds", .program = a_key.cloudMain, .bindings = cloudBinds(kMainOffset, null), .target = main, .gate = kCloudMain, .table = table });
	}
	builder.Add(Draw{ .name = seen.wboit ? "solid" : "particles",
		.program = a_key.particleMain,
		.bindings = particleBinds(seen.wboit ? kSolidOffset : kMainOffset),
		.target = main,
		.gate = kParticleMain,
		.table = table });

	a_client.id = kClientId;
	a_client.sharedConstants = true;
	a_client.passes = builder.TakeOrFatal("Particle Simulation");
	a_client.gates = { gate };
	a_client.registerResources = [this, wboit = seen.wboit, flow = seen.flow.owner](org::RenderGraph& a_graph) {
		for (const auto* buffer : { &particles, &events, &clouds, &occluders })
			(*buffer)->Register(a_graph);
		if (wboit) {
			accumulation->Register(a_graph);
			revealage->Register(a_graph);
			front->Register(a_graph);
		}
		dye->Register(a_graph);
		dyeBefore->Register(a_graph);
		noise->Register(a_graph);
		if (sheet)
			sheet->Register(a_graph);
		if (mist)
			mist->Register(a_graph);
	};
	a_client.active = [] {
		const auto* block = WorldOverlays::Running() ? Snapshot::CurrentBlock<ParticleSim::Block>() : nullptr;
		return block && (block->particles || block->clouds);
	};
	a_client.commit = [this, key = a_key](const FrameAnchors::Point&) { Commit(key); };
	a_client.executed = [this](const FrameAnchors::Point&) {
		uploads->Executed();
		if (std::exchange(clearCommitted, false))
			clearPending = false;
	};
}

void ParticleGraph::Impl::Commit(const ClientKey& a_key)
{
	const auto* block = Snapshot::CurrentBlock<ParticleSim::Block>();
	if (!block)
		return;
	const auto run = RenderGraph::RunGate::Current();
	const auto step = globals::features::particleSim.TakeStep();
	clearPending |= step.clear;
	const bool wboit = a_key.seen.wboit;

	if (uploads->Dropped()) {
		sentClouds.reset();
		sentOccluders.reset();
	}
	const auto cloudCount = a_key.seen.sheet && block->clouds ? static_cast<std::uint32_t>(block->clouds->size()) : 0u;
	const auto occluderCount = block->occluders ? static_cast<std::uint32_t>(block->occluders->size()) : 0u;
	const auto eventCount = static_cast<std::uint32_t>(step.events.size());
	if (eventCount > 0)
		uploads->Write(kToEvents, 0, step.events.data(), std::span(step.events).size_bytes());
	if (cloudCount > 0 && sentClouds != block->clouds) {
		uploads->Write(kToClouds, 0, block->clouds->data(), std::span(*block->clouds).size_bytes());
		sentClouds = block->clouds;
	}
	if (occluderCount > 0 && sentOccluders != block->occluders) {
		uploads->Write(kToOccluders, 0, block->occluders->data(), std::span(*block->occluders).size_bytes());
		sentOccluders = block->occluders;
	}
	uploads->Commit();

	auto frame = block->frame;
	frame.DeltaTime = step.deltaTime;
	frame.EventCount = eventCount;
	frame.RenderHeight = static_cast<float>(RenderGraph::Frame::Revision::Adopted().Get(RenderGraph::Frame::Vars::RenderSize()).height);
	frame.FireflyParams.z = static_cast<float>(occluderCount);
	if (!(frame.FrameFlags & ParticleSim::kFrameFlagInterior)) {
		const auto& wind = Wind::Get();
		frame.Wind = float2{ wind.direction.x * wind.speed * 60.0f, wind.direction.y * wind.speed * 60.0f };
	}
	const auto& deformation = globals::features::snowDeformation;
	const auto surface = deformation.loaded ? deformation.GetSurfaceView() : SnowDeformation::SurfaceView{};
	if (surface.blanket) {
		frame.FrameFlags |= ParticleSim::kFrameFlagBlanket;
		frame.BlanketCell[0] = surface.blanketMinX;
		frame.BlanketCell[1] = surface.blanketMinY;
	}
	if (surface.field) {
		frame.FrameFlags |= ParticleSim::kFrameFlagField;
		frame.FieldTile[0] = surface.fieldTileX;
		frame.FieldTile[1] = surface.fieldTileY;
	}
	frame.SurfaceParams = float4{ SnowDeformation::kBlanketCell, SnowDeformation::kCellSize, static_cast<float>(SnowDeformation::kTileTexels), static_cast<float>(SnowDeformation::kWindowTiles) };
	frame.SurfaceMasks[0] = static_cast<std::uint32_t>(SnowDeformation::kBlanketTexels - 1);
	frame.SurfaceMasks[1] = SnowDeformation::kTexels - 1;

	auto shown = frame;
	if (wboit)
		shown.FrameFlags |= ParticleSim::kFrameFlagWBOIT;
	latch->WriteValue(run, kMainOffset, shown);
	shown.FrameFlags |= ParticleSim::kFrameFlagFrontPass;
	latch->WriteValue(run, kFrontOffset, shown);
	shown.FrameFlags = frame.FrameFlags | ParticleSim::kFrameFlagSolidPass;
	latch->WriteValue(run, kSolidOffset, shown);
	latch->WriteValue(run, kSunShadowOffset, Deferred::LastDirectionalShadowLightData());
	latch->WriteValue(run, kStrictLightsOffset, globals::features::lightLimitFix.strictLightData);

	const std::uint32_t cloudQuads = cloudCount * kCloudQuads;
	if (wboit) {
		gate->OpenDispatch(kClearFront, 1);
		gate->OpenDispatch(kClearAccumulation, 1);
		gate->OpenDispatch(kClearRevealage, 1);
		gate->OpenDraw(kComposite);
		if (cloudQuads > 0) {
			gate->OpenDraw(kCloudFront, kQuadVertices, cloudQuads);
			gate->OpenDraw(kCloudAccumulate, kQuadVertices, cloudQuads);
		}
	} else if (cloudQuads > 0) {
		gate->OpenDraw(kCloudMain, kQuadVertices, cloudQuads);
	}

	if (block->particles) {
		if (clearPending) {
			gate->OpenDispatch(kClearParticles, kBuffered / kGroup);
			clearCommitted = true;
		}
		if (eventCount > 0)
			gate->OpenDispatch(kSpawn, eventCount);
		gate->OpenDispatch(kSimulate, kBuffered / kGroup);
		if (wboit)
			gate->OpenDraw(kParticleAccumulate, kQuadVertices, kBuffered);
		gate->OpenDraw(kParticleMain, kQuadVertices, kBuffered);
	}
	CommitDye(*block, step.deltaTime, a_key.seen.flow.owner != nullptr);
	++frames;
}

void ParticleGraph::Impl::CommitDye(const ParticleSim::Block& a_block, float a_deltaTime, bool a_flow)
{
	const auto& wanted = a_block.dye;
	if (!wanted.active) {
		dyeActive = false;
		return;
	}
	if (!dyeActive) {
		dyeActive = true;
		dyeCentre = wanted.centre;
		gate->OpenDispatch(kClearDye, 1);
	}
	if (a_deltaTime <= 0.0f)
		return;

	DyeFrame data{};
	data.Centre = wanted.centre;
	data.PreviousCentre = dyeCentre;
	data.Extent = kDyeExtent;
	data.TexelSize = kDyeExtent / static_cast<float>(kDyeSize);
	data.Diffusion = std::clamp(a_deltaTime * kDyeDiffusionRate, 0.0f, 0.5f);
	data.Decay = std::exp(-a_deltaTime * 0.6931472f / kDyeHalfLife);
	if (a_flow && !(a_block.frame.FrameFlags & ParticleSim::kFrameFlagInterior) &&
		globals::features::unifiedWater.GetFlowmapMapping(data.FlowOffset.x, data.FlowOffset.y, data.FlowSize.x, data.FlowSize.y))
		data.FlowStep = kDyeFlowSpeed * a_deltaTime;
	data.BlobCount = wanted.leakCount;
	for (std::uint32_t i = 0; i < wanted.leakCount; ++i) {
		data.Blobs[i] = wanted.leaks[i];
		data.Blobs[i].w *= a_deltaTime;
	}
	latch->WriteValue(RenderGraph::RunGate::Current(), kDyeOffset, data);
	gate->OpenDispatch(kCopyDye, 1);
	gate->OpenDispatch(kDyeStep, kDyeSize / kDyeGroup, kDyeSize / kDyeGroup);
	dyeCentre = wanted.centre;
}
