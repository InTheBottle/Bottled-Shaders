// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/RadianceReflections.h"

#include "Deferred.h"
#include "Features/DynamicCubemaps.h"
#include "Features/RadianceCascades.h"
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
#include "Snapshot/FrameCamera.h"
#include "State.h"

#include <Render/LatchBlock.h>
#include <Render/OwnedDescriptorBinding.h>

namespace
{
	namespace Frame = RenderGraph::Frame;
	namespace Vars = RenderGraph::Frame::Vars;
	using namespace RenderGraph::AnchorPasses;
	using GraphResources::Lifetime;
	using ShaderBindings::Handle;

	constexpr const char* kClientId = "cs.radiance-reflections";
	constexpr const char* kCaptureId = "cs.radiance-reflections.capture";
	constexpr std::int32_t kOrder = 150;       // after Radiance Cascades, whose probes and light it reads
	constexpr std::int32_t kCaptureOrder = 0;  // ahead of Effects 11's rays

	constexpr uint kProbeFar = 1;  // Mirrors kProbe* in Probes.hlsli.
	constexpr uint kProbeRcLight = 2;
	constexpr uint kProbeRcCascade = 4;

	constexpr uint Groups(uint a_threads) { return (a_threads + 7) / 8; }

	/** @brief The entries every list but HiZCS's begins with: the shared buffers, RRPerPass and the two samplers. */
	struct FixedBlock
	{
		SharedConstants::Handles shared;
		Handle constants, pointSampler, linearSampler;
	};
	constexpr std::uint32_t kFixedWords = ShaderBindings::Words<FixedBlock>();

	/** @brief What the passes are made for, as the settings ask. */
	struct Shape
	{
		bool temporal = false;
		int spatialPasses = 0;
		std::uint32_t main = 0;

		bool operator==(const Shape&) const = default;
	};

	struct ClientKey
	{
		Shape shape;
		Vars::Extent2D render{};

		bool operator==(const ClientKey&) const = default;
	};

	Vars::Extent2D RenderSizeOf(const Frame::Inputs& a_in)
	{
		const auto size = a_in.Get(Vars::RenderSize());
		return { (std::max)(size.width, 1u), (std::max)(size.height, 1u) };
	}
	Vars::Extent2D Full(const Vars::Extent2D& a_render) { return a_render; }
	Vars::Extent2D Half(const Vars::Extent2D& a_render) { return { (std::max)(a_render.width / 2, 1u), (std::max)(a_render.height / 2, 1u) }; }

	Bind Engine(std::uint32_t a_target) { return Bind::Srv(FrameAnchors::EngineTexture(FrameAnchors::Colour(a_target))); }
}

struct RadianceReflections::Pass
{
	static constexpr std::uint32_t kRegionBytes = 256;
	static_assert(sizeof(PassCB) <= kRegionBytes);
	/** @brief One per a-trous step; the first serves every other pass. */
	static constexpr std::uint32_t Offset(std::uint32_t a_step) { return a_step * kRegionBytes; }

	enum GateEntry : std::uint32_t
	{
		kClearHiZ,
		kPrep,
		kHiZ,
		kTrace = kHiZ + kHiZMips - 1,
		kResolve,
		kTemporal,
		kSpatial,
		kPack = kSpatial + kMaxSpatialPasses,
		kEntries
	};

	enum Target : std::uint32_t
	{
		kDepth,
		kNormalWS,
		kReflection,
		kStats,
		kHistories
	};

	using Program = RenderGraph::Programs::Fixed<ComputeProgram>;

	// Half resolution. The current ones are copied into the histories once the frame is filtered.
	std::array<Frame::DeclaredTexture2D, kHistories> current, history;
	Frame::DeclaredTexture2D normalRough, radiance, hiZ, ray, rayInfo, resolved, hitDist, previousScene, packed;
	std::array<Frame::DeclaredTexture2D, 2> filtered;

	Program prep, buildHiZ, trace, resolve, temporal, spatial, pack, capture;
	org::OwnedDescriptorBinding pointSampler, linearSampler;
	std::shared_ptr<org::LatchBlock> latch, captureLatch;
	std::shared_ptr<RenderGraph::RunGate> gate, captureGate;

	Frame::Observed<std::optional<Shape>> shape{ "RadianceReflections.Shape" };
	Frame::DeclaredClient client, captureClient;
	const ClientKey* committed = nullptr;
	Vars::Extent2D traced{};
	bool hasHistory = false;
	bool sceneKept = false;
	bool drawn = false;

	Frame::DeclaredTexture2D Declare2D(std::string_view a_name, DXGI_FORMAT a_format, UINT a_mips, Lifetime a_lifetime, Frame::Birth a_birth, Vars::Extent2D (*a_size)(const Vars::Extent2D&) = Half)
	{
		return Frame::DeclareTexture2D(
			std::string(a_name), Frame::DependsOn(Vars::RenderSize(), shape.Var()),
			[this, a_format, a_mips, a_size](const Frame::Inputs& a_in) {
				const auto* value = shape.Get(a_in);
				const uint smallest = 1u << (a_mips - 1);
				Vars::Extent2D size{ smallest, smallest };
				if (value && *value) {
					size = a_size(RenderSizeOf(a_in));
					size = { (std::max)(size.width, smallest), (std::max)(size.height, smallest) };
				}
				return D3D11_TEXTURE2D_DESC{ .Width = size.width, .Height = size.height, .MipLevels = a_mips, .ArraySize = 1, .Format = a_format, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
			},
			GraphResources::Options{ .lifetime = a_lifetime, .birth = std::move(a_birth) });
	}

	void Setup();
	void SetupTextures();
	void SetupPrograms();
	std::optional<ClientKey> KeyFor(const Frame::Inputs& a_in) const;
	bool Make(const ClientKey& a_key, FrameAnchors::ClientDesc& a_client);
	bool MakeCapture(const ClientKey& a_key, FrameAnchors::ClientDesc& a_client);
	std::vector<Bind> Bindings(std::uint32_t a_step, std::vector<Bind> a_views) const;
	void Commit(const ClientKey& a_key);
	void CommitCapture(const ClientKey& a_key);
	PassCB Constants(const ClientKey& a_key) const;
};

void RadianceReflections::Pass::SetupTextures()
{
	const auto zero = Frame::Birth::Zero();
	const Frame::Birth none;
	const auto transient = [&](std::string_view a_name, DXGI_FORMAT a_format, UINT a_mips = 1) { return Declare2D(a_name, a_format, a_mips, Lifetime::Transient, none); };

	struct HistoryInfo
	{
		std::string_view name, historyName;
		DXGI_FORMAT format;
	};
	constexpr std::array<HistoryInfo, kHistories> histories{ {
		{ "RadianceReflections::Depth", "RadianceReflections::DepthHistory", DXGI_FORMAT_R32_FLOAT },
		{ "RadianceReflections::NormalWS", "RadianceReflections::NormalWSHistory", DXGI_FORMAT_R8G8B8A8_SNORM },
		{ "RadianceReflections::Accumulated", "RadianceReflections::AccumulatedHistory", DXGI_FORMAT_R16G16B16A16_FLOAT },
		{ "RadianceReflections::Stats", "RadianceReflections::StatsHistory", DXGI_FORMAT_R16G16B16A16_FLOAT },
	} };
	for (std::uint32_t i = 0; i < kHistories; ++i) {
		current[i] = transient(histories[i].name, histories[i].format);
		history[i] = Declare2D(histories[i].historyName, histories[i].format, 1, Lifetime::History, zero);
	}
	normalRough = transient("RadianceReflections::NormalRough", DXGI_FORMAT_R16G16B16A16_FLOAT);
	radiance = transient("RadianceReflections::Radiance", DXGI_FORMAT_R16G16B16A16_FLOAT);
	hiZ = transient("RadianceReflections::HiZ", DXGI_FORMAT_R32_FLOAT, kHiZMips);
	ray = transient("RadianceReflections::Ray", DXGI_FORMAT_R32G32B32A32_FLOAT);
	rayInfo = transient("RadianceReflections::RayInfo", DXGI_FORMAT_R16G16_FLOAT);
	resolved = transient("RadianceReflections::Reflection", DXGI_FORMAT_R16G16B16A16_FLOAT);
	hitDist = transient("RadianceReflections::HitDist", DXGI_FORMAT_R16_FLOAT);
	filtered[0] = transient("RadianceReflections::FilteredA", DXGI_FORMAT_R16G16B16A16_FLOAT);
	filtered[1] = transient("RadianceReflections::FilteredB", DXGI_FORMAT_R16G16B16A16_FLOAT);
	previousScene = Declare2D("RadianceReflections::PreviousScene", DXGI_FORMAT_R16G16B16A16_FLOAT, 1, Lifetime::History, zero);
	packed = Declare2D(kPackedId, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, Lifetime::Persistent, Frame::Birth::Value({ 0.0f, 0.0f, 0.0f, 1.0f }), Full);
	PublishedResources::Publish(*packed);
}

void RadianceReflections::Pass::SetupPrograms()
{
	const auto queue = [](const char* a_source, std::uint32_t a_words) {
		return RenderGraph::Programs::Queue("RadianceReflections", ComputeProgram::Desc{ .source = a_source, .constantWords = a_words });
	};
	prep = queue("RadianceReflections/PrepCS.hlsl", kFixedWords + 13);
	buildHiZ = queue("RadianceReflections/HiZCS.hlsl", 2);
	trace = queue("RadianceReflections/TraceCS.hlsl", kFixedWords + 5);
	resolve = queue("RadianceReflections/ResolveCS.hlsl", kFixedWords + 12);
	temporal = queue("RadianceReflections/TemporalCS.hlsl", kFixedWords + 12);
	spatial = queue("RadianceReflections/SpatialCS.hlsl", kFixedWords + 6);
	pack = queue("RadianceReflections/PackCS.hlsl", kFixedWords + 7);
	capture = queue("RadianceReflections/CaptureCS.hlsl", kFixedWords + 2);
}

std::optional<ClientKey> RadianceReflections::Pass::KeyFor(const Frame::Inputs& a_in) const
{
	const auto* value = shape.Get(a_in);
	if (!value || !*value)
		return std::nullopt;
	return ClientKey{ .shape = **value, .render = RenderSizeOf(a_in) };
}

void RadianceReflections::Pass::Setup()
{
	using ShaderBindings::SamplerPreset;
	pointSampler = ShaderBindings::Sampler(SamplerPreset::PointClamp);
	linearSampler = ShaderBindings::Sampler(SamplerPreset::LinearClamp);
	latch = RenderGraph::MakeLatch("cs.radiance-reflections.latch", Offset(kMaxSpatialPasses));
	gate = RenderGraph::RunGate::Create("cs.radiance-reflections.gate", kEntries);
	captureLatch = RenderGraph::MakeLatch("cs.radiance-reflections.capture.latch", kRegionBytes);
	captureGate = RenderGraph::RunGate::Create("cs.radiance-reflections.capture.gate", 1);
	SetupTextures();
	SetupPrograms();
	client = Frame::DeclareClient<ClientKey>(
		kClientId, Frame::DependsOn(Vars::RenderSize(), shape.Var()), [this](const Frame::Inputs& a_in) { return KeyFor(a_in); },
		[this](const ClientKey& a_key, FrameAnchors::ClientDesc& a_client) { return Make(a_key, a_client); });
	captureClient = Frame::DeclareClient<ClientKey>(
		kCaptureId, Frame::DependsOn(Vars::RenderSize(), shape.Var()), [this](const Frame::Inputs& a_in) { return KeyFor(a_in); },
		[this](const ClientKey& a_key, FrameAnchors::ClientDesc& a_client) { return MakeCapture(a_key, a_client); });
}

std::vector<Bind> RadianceReflections::Pass::Bindings(std::uint32_t a_step, std::vector<Bind> a_views) const
{
	std::vector<Bind> bindings{ Bind::Shared(), Bind::Constants(Offset(a_step)), Bind::Handle(pointSampler.Index()), Bind::Handle(linearSampler.Index()) };
	bindings.insert(bindings.end(), std::make_move_iterator(a_views.begin()), std::make_move_iterator(a_views.end()));
	return bindings;
}

bool RadianceReflections::Pass::Make(const ClientKey& a_key, FrameAnchors::ClientDesc& a_client)
{
	const auto depth = Bind::Srv(FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY)));
	const auto motion = Engine(RE::RENDER_TARGETS::kMOTION_VECTOR);
	Builder builder(FrameAnchors::Anchor::DeferredPasses, kClientId, kOrder, latch, gate);
	const auto add = [&](std::string a_name, const Program& a_program, std::uint32_t a_step, std::vector<Bind> a_views, std::uint32_t a_gate) {
		builder.Add(Dispatch{ .name = std::move(a_name), .program = a_program.Get(), .bindings = Bindings(a_step, std::move(a_views)), .gate = a_gate });
	};

	builder.Add(ClearOf("clear-hiz", *hiZ, { 1.0f, 1.0f, 1.0f, 1.0f }, kClearHiZ));
	add("prep", prep, 0,
		{ depth, Engine(NORMALROUGHNESS), Engine(a_key.shape.main), Bind::Srv(*previousScene), motion, Bind::Srv(*history[kDepth]), Bind::Srv(*history[kNormalWS]), Engine(REFLECTANCE),
			Bind::Uav(*current[kDepth]), Bind::Uav(*normalRough), Bind::Uav(*radiance), Bind::Uav(*hiZ, 0), Bind::Uav(*current[kNormalWS]) },
		kPrep);
	for (uint mip = 1; mip < kHiZMips; ++mip)
		builder.Add(Dispatch{ .name = std::format("hiz-{}", mip), .program = buildHiZ.Get(), .bindings = { Bind::Srv(*hiZ, mip - 1), Bind::Uav(*hiZ, mip) }, .gate = kHiZ + mip - 1 });
	add("trace", trace, 0, { Bind::Srv(*current[kDepth]), Bind::Srv(*normalRough), Bind::Srv(*hiZ), Bind::Uav(*ray), Bind::Uav(*rayInfo) }, kTrace);
	const auto probe = [](std::string_view a_id) { return globals::features::radianceCascades.loaded ? Bind::Published(a_id) : Bind::Unused(); };
	add("resolve", resolve, 0,
		{ Bind::Srv(*current[kDepth]), Bind::Srv(*normalRough), Bind::Srv(*radiance), Bind::Srv(*ray), Bind::Srv(*rayInfo), probe(RadianceCascades::kFarLayerId), probe(RadianceCascades::kPackedId),
			probe(RadianceCascades::kCascade1Id), probe(RadianceCascades::kCascade1OpenId), probe(RadianceCascades::kCascade1MomentId), Bind::Uav(*resolved), Bind::Uav(*hitDist) },
		kResolve);

	const auto* result = &resolved;
	if (a_key.shape.temporal) {
		add("temporal", temporal, 0,
			{ Bind::Srv(*resolved), Bind::Srv(*history[kReflection]), motion, Bind::Srv(*current[kDepth]), Bind::Srv(*history[kDepth]), Bind::Srv(*hitDist), Bind::Srv(*normalRough), Bind::Srv(*history[kStats]),
				Bind::Srv(*current[kNormalWS]), Bind::Srv(*history[kNormalWS]), Bind::Uav(*current[kReflection]), Bind::Uav(*current[kStats]) },
			kTemporal);
		result = &current[kReflection];
	} else {
		builder.Add(ClearOf("clear-stats", *current[kStats]));
	}
	for (int step = 0; step < a_key.shape.spatialPasses; ++step) {
		const auto& target = filtered[step & 1];
		add(std::format("spatial-{}", step), spatial, step,
			{ Bind::Srv(**result), Bind::Srv(*current[kDepth]), Bind::Srv(*normalRough), Bind::Srv(*hitDist), Bind::Srv(*current[kStats]), Bind::Uav(*target) }, kSpatial + step);
		result = &target;
	}
	add("pack", pack, 0, { depth, Bind::Srv(*current[kDepth]), Bind::Srv(**result), Bind::Srv(*normalRough), Bind::Srv(*hitDist), Engine(NORMALROUGHNESS), Bind::Uav(*packed) }, kPack);

	constexpr std::array<const char*, kHistories> names{ "keep-depth", "keep-normal", "keep-reflection", "keep-stats" };
	for (std::uint32_t i = 0; i < kHistories; ++i) {
		if (a_key.shape.temporal || i == kDepth || i == kNormalWS)
			builder.Add(CopyOf(names[i], *current[i], *history[i], 0, 0));
	}

	const auto key = std::make_shared<const ClientKey>(a_key);
	a_client.id = kClientId;
	a_client.passes = builder.TakeOrFatal("Radiance Reflections");
	a_client.sharedConstants = true;
	a_client.gates = { gate };
	a_client.registerResources = [this](org::RenderGraph& a_graph) {
		for (const auto* set : { &current, &history })
			for (const auto& texture : *set)
				texture->Register(a_graph);
		for (const auto* texture : { &normalRough, &radiance, &hiZ, &ray, &rayInfo, &resolved, &hitDist, &previousScene, &packed, &filtered[0], &filtered[1] })
			(*texture)->Register(a_graph);
	};
	a_client.commit = [this, key](const FrameAnchors::Point&) { Commit(*key); };
	a_client.active = [] { return true; };
	return true;
}

bool RadianceReflections::Pass::MakeCapture(const ClientKey& a_key, FrameAnchors::ClientDesc& a_client)
{
	Builder builder(FrameAnchors::Anchor::PostComposite, kCaptureId, kCaptureOrder, captureLatch, captureGate);
	builder.Add(Dispatch{ .name = "capture", .program = capture.Get(), .bindings = Bindings(0, { Engine(a_key.shape.main), Bind::Uav(*previousScene) }), .gate = 0 });
	const auto key = std::make_shared<const ClientKey>(a_key);
	a_client.id = kCaptureId;
	a_client.passes = builder.TakeOrFatal("Radiance Reflections");
	a_client.sharedConstants = true;
	a_client.gates = { captureGate };
	a_client.registerResources = [this](org::RenderGraph& a_graph) { previousScene->Register(a_graph); };
	a_client.commit = [this, key](const FrameAnchors::Point&) { CommitCapture(*key); };
	a_client.active = [] { return true; };
	return true;
}

RadianceReflections::PassCB RadianceReflections::Pass::Constants(const ClientKey& a_key) const
{
	const auto& settings = globals::features::radianceReflections.settings;
	const auto work = Half(a_key.render);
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
	cb.MaxDistance = settings.MaxDistance;
	cb.StepCount = static_cast<uint>(settings.StepCount);
	cb.Thickness = settings.Thickness;
	cb.RoughnessCutoff = settings.RoughnessCutoff;
	cb.EdgeFade = settings.EdgeFade;
	cb.Strength = settings.Strength;
	cb.OcclusionStrength = settings.Occlusion;
	cb.PrevSceneValid = sceneKept ? 1u : 0u;
	cb.HistoryWeight = hasHistory ? settings.Temporal : 0.0f;
	cb.FrameIndex = globals::state->frameCount;
	cb.SpatialStep = 1;

	const auto& rc = globals::features::radianceCascades;
	const auto probes = settings.WorldProbes && rc.loaded ? rc.GetProbeSources() : RadianceCascades::ProbeSources{};
	cb.RcStrength = rc.settings.Strength;
	cb.ProbeFlags = (probes.farDims[0] && probes.farSky > 0.0f ? kProbeFar : 0u) | (probes.lights ? kProbeRcLight : 0u) | (probes.lights && rc.settings.Strength > 0.0f ? kProbeRcCascade : 0u);
	std::ranges::copy(probes.farDims, cb.FarDims);
	cb.FarSky = probes.farSky;
	return cb;
}

void RadianceReflections::Pass::Commit(const ClientKey& a_key)
{
	const auto run = RenderGraph::RunGate::Current();
	// a client made anew follows new textures, born without a history
	if (std::exchange(committed, &a_key) != &a_key || globals::state->ShouldResetHistory())
		hasHistory = sceneKept = false;
	PassCB cb = Constants(a_key);
	latch->WriteValue(run, Offset(0), cb);
	const uint x = Groups(cb.WorkSize[0]);
	const uint y = Groups(cb.WorkSize[1]);

	const auto pyramid = Frame::Revision::Adopted().Extent(hiZ);
	if (cb.WorkSize[0] < pyramid[0] || cb.WorkSize[1] < pyramid[1])
		gate->OpenDispatch(kClearHiZ, 1);
	gate->OpenDispatch(kPrep, x, y);
	for (uint mip = 1; mip < kHiZMips; ++mip)
		gate->OpenDispatch(kHiZ + mip - 1, Groups((std::max)(pyramid[0] >> mip, 1u)), Groups((std::max)(pyramid[1] >> mip, 1u)));
	gate->OpenDispatch(kTrace, x, y);
	gate->OpenDispatch(kResolve, x, y);
	if (a_key.shape.temporal)
		gate->OpenDispatch(kTemporal, x, y);
	for (int step = 0; step < a_key.shape.spatialPasses; ++step) {
		if (step > 0) {
			cb.SpatialStep = 1u << step;
			latch->WriteValue(run, Offset(step), cb);
		}
		gate->OpenDispatch(kSpatial + step, x, y);
	}
	gate->OpenDispatch(kPack, Groups(cb.FullSize[0]), Groups(cb.FullSize[1]));
	hasHistory = a_key.shape.temporal;
	traced = { cb.WorkSize[0], cb.WorkSize[1] };
	drawn = true;
}

void RadianceReflections::Pass::CommitCapture(const ClientKey& a_key)
{
	// the scene is matched against this frame's depth, which only a traced frame keeps
	sceneKept = std::exchange(drawn, false);
	if (!sceneKept)
		return;
	const auto cb = Constants(a_key);
	captureLatch->WriteValue(RenderGraph::RunGate::Current(), 0, cb);
	captureGate->OpenDispatch(0, Groups(cb.WorkSize[0]), Groups(cb.WorkSize[1]));
}

RadianceReflections::RadianceReflections() = default;
RadianceReflections::~RadianceReflections() = default;

void RadianceReflections::SetupResources()
{
	pass = std::make_unique<Pass>();
	pass->Setup();
}

void RadianceReflections::ClearShaderCache()
{
	if (pass)
		pass->hasHistory = pass->sceneKept = false;
}

void RadianceReflections::Prepass()
{
	const auto main = globals::deferred ? static_cast<std::uint32_t>(globals::deferred->forwardRenderTargets[0]) : 0u;
	if (!pass || !main)
		return;
	if (!Reflects() || globals::state->isMapMenuOpen) {
		pass->shape.Observe(std::nullopt);
		pass->hasHistory = pass->sceneKept = false;
		return;
	}
	pass->shape.Observe(Shape{ .temporal = settings.Temporal > 0.0f, .spatialPasses = settings.SpatialPasses, .main = main });
}

std::array<std::uint32_t, 2> RadianceReflections::TraceSize() const
{
	return pass ? std::array{ pass->traced.width, pass->traced.height } : std::array<std::uint32_t, 2>{};
}
