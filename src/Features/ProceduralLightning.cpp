// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "ProceduralLightning.h"

#include "Deferred.h"
#include "Features/Skylighting.h"
#include "Features/Skylighting/ORGSkylighting.h"
#include "Features/WorldOverlays.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "Utils/DebugSection.h"
#include "Utils/UI.h"

#include <Render/LatchBlock.h>

#define I18N_KEY_PREFIX "feature.procedural_lightning."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ProceduralLightning::Settings,
	Enabled,
	UseWeatherColor,
	Color,
	Intensity,
	Width,
	CloudGlow,
	GroundLight,
	FogAbsorption,
	Duration,
	MaxBoltsPerFlash,
	MaxRestrikes,
	MinDistance,
	MaxDistance,
	CloudHeight,
	ViewBias,
	Alpha,
	Beta,
	Gamma,
	MaxDepth,
	MaxBranchDepth)

namespace
{
	constexpr size_t kMaxSegments = 16384;
	constexpr size_t kMaxSegmentsPerBolt = 8192;
	constexpr size_t kMinSegmentBudget = 256;

	constexpr float kMaxDeltaTime = 0.1f;
	constexpr float kPausedPreviewStep = 1.0f / 60.0f;
	constexpr float kBaseWidth = 60.0f;
	constexpr float kBranchWidthFalloff = 0.7f;
	constexpr float kCloudFadeArrival = 0.12f;
	constexpr float kGlowRadiusScale = 0.55f;
	constexpr float kGlowDrop = 0.12f;
	constexpr float kCloudGlowScale = 0.05f;
	// Peak flash irradiance on open ground under the strike, relative to a white directional light of 1.
	constexpr float kGroundFlashScale = 3.0f;
	constexpr float kMaxGroundLight = 4.0f;
	constexpr float kBoltLean = 0.08f;
	constexpr float kViewSpread = 0.7f;
	constexpr float kWidthToGlow = 4.0f;
	constexpr float kMinSigma = 0.75f;
	constexpr float kMaxSigmaAt1080p = 5.0f;
	constexpr float kReferenceHeight = 1080.0f;

	constexpr float kLeaderTime = 0.045f;
	constexpr float kLeaderBrightness = 0.16f;
	constexpr float kLeaderBranchScale = 0.6f;
	constexpr float kStrokeDecay = 0.045f;
	constexpr float kGlowDecay = 0.09f;
	constexpr float kRestrikeGapMin = 0.045f;
	constexpr float kRestrikeGapMax = 0.13f;
	constexpr float kRestrikeBranch = 0.15f;
	constexpr float kBoltStagger = 0.14f;
	constexpr float kFullyRevealed = 8.0f;

	constexpr uint32_t kBranchDepthShift = 8;

	struct ShapePreset
	{
		float Alpha;
		float Beta;
		float Gamma;
		uint MaxDepth;
		uint MaxBranchDepth;
	};

	constexpr std::array<ShapePreset, 6> kShapePresets{ {
		{ 0.5f, 0.4f, 0.3f, 8, 3 },
		{ 0.3f, 0.3f, 0.5f, 10, 4 },
		{ 0.7f, 0.5f, 0.2f, 6, 2 },
		{ 0.4f, 0.6f, 0.6f, 12, 5 },
		{ 0.6f, 0.2f, 0.15f, 7, 2 },
		{ 0.35f, 0.45f, 0.55f, 9, 4 },
	} };

	float Smoothstep(float a_edge, float a_value)
	{
		const float t = std::clamp(a_value / a_edge, 0.0f, 1.0f);
		return t * t * (3.0f - 2.0f * t);
	}

	constexpr const char* kClientId = "cs.lightning";

	// The latch: the bolts' constants, the flash's, then the segments
	constexpr std::uint32_t kFlashOffset = 256;
	constexpr std::uint32_t kSegmentsOffset = 512;

	// LIGHTNING_BOLT_RESOURCES order. A latch takes an index and an offset.
	struct BoltBlock
	{
		SharedConstants::Handles shared;
		ShaderBindings::Handle sceneDepth, frame;
		std::array<std::uint32_t, 2> segments;
	};

	// LIGHTNING_FLASH_RESOURCES order
	struct FlashBlock
	{
		SharedConstants::Handles shared;
		ShaderBindings::Handle sceneDepth, albedo, normalRoughness, probes, coverage, zenith, linearSampler, frame;
	};

	enum GateEntry : std::uint32_t
	{
		kFlashEntry,
		kBoltEntry,
		kGateEntries
	};

	struct ClientKey
	{
		std::shared_ptr<const RasterProgram> bolt, flash;

		bool operator==(const ClientKey&) const = default;
	};
}

void ProceduralLightning::PostPostLoad()
{
	Snapshot::RegisterCapture(&ProceduralLightning::Capture);
}

void ProceduralLightning::SetupResources()
{
	using namespace RenderGraph::Frame;
	boltProgram = WorldOverlays::DeclareRaster("ProceduralLightning::Bolt", [] {
		const rhi::BlendAttachment mask{ .enable = true,
			.srcColor = rhi::BlendFactor::One,
			.dstColor = rhi::BlendFactor::One,
			.colorOp = rhi::BlendOp::Max,
			.srcAlpha = rhi::BlendFactor::One,
			.dstAlpha = rhi::BlendFactor::One,
			.alphaOp = rhi::BlendOp::Max,
			.writeMask = rhi::ColorWriteEnable::G };
		return RasterProgram::Desc{ .pixelSource = "ProceduralLightning/BoltPS.hlsl",
			.vertexSource = "ProceduralLightning/BoltVS.hlsl",
			.languageVersion = L"2018",
			.constantWords = ShaderBindings::Words<BoltBlock>(),
			.targets = { { .format = WorldOverlays::MainFormat(), .blend = WorldOverlays::AdditiveBlend() },
				{ .format = WorldOverlays::TemporalMaskFormat(), .blend = mask } } };
	});
	if (globals::features::skylighting.loaded) {
		flashProgram = WorldOverlays::DeclareRaster("ProceduralLightning::Flash", [] {
			return RasterProgram::Desc{ .pixelSource = "ProceduralLightning/FlashPS.hlsl",
				.languageVersion = L"2018",
				.constantWords = ShaderBindings::Words<FlashBlock>(),
				.targets = { { .format = WorldOverlays::MainFormat(), .blend = WorldOverlays::AdditiveBlend() } } };
		});
	}

	const auto sampler = std::make_shared<org::OwnedDescriptorBinding>(ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp));
	const auto latch = RenderGraph::MakeLatch("cs.lightning.latch", static_cast<std::uint32_t>(kSegmentsOffset + kMaxSegments * sizeof(Segment)));
	const auto gate = RenderGraph::RunGate::Create("cs.lightning.gate", kGateEntries);
	client = DeclareClient<ClientKey>(
		kClientId, DependsOn(Vars::RenderSize()),
		[this](const Inputs& a_in) -> std::optional<ClientKey> { return ClientKey{ boltProgram.For(a_in), flashProgram ? flashProgram.For(a_in) : nullptr }; },
		[sampler, latch, gate](const ClientKey& a_key, FrameAnchors::ClientDesc& a_client) {
			using namespace RenderGraph::AnchorPasses;
			const auto main = WorldOverlays::MainColour();
			Builder builder(FrameAnchors::Anchor::EngineDraws, kClientId, WorldOverlays::kLightning, latch, gate);
			if (a_key.flash) {
				builder.Add(Draw{ .name = "flash",
					.program = a_key.flash,
					.bindings = { Bind::Shared(), Bind::Srv(FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY))),
						Bind::Srv(FrameAnchors::EngineTexture(FrameAnchors::Colour(ALBEDO))), Bind::Srv(FrameAnchors::EngineTexture(FrameAnchors::Colour(NORMALROUGHNESS))),
						Bind::Published(ORGSkylighting::kProbeArrayId), Bind::Published(ORGSkylighting::kCoverageId), Bind::Published(ORGSkylighting::kZenithId),
						Bind::Handle(sampler->Index()), Bind::Constants(kFlashOffset) },
					.target = main,
					.gate = kFlashEntry });
			}
			builder.Add(Draw{ .name = "bolts",
				.program = a_key.bolt,
				.bindings = { Bind::Shared(), Bind::Srv(WorldOverlays::MainDepth()), Bind::Constants(0), Bind::Latch(kSegmentsOffset) },
				.target = main,
				.extraTargets = { WorldOverlays::TemporalMask() },
				.gate = kBoltEntry });
			a_client.id = kClientId;
			a_client.sharedConstants = true;
			a_client.passes = builder.TakeOrFatal("Procedural Lightning");
			a_client.gates = { gate };
			a_client.active = [] { return WorldOverlays::Running() && Snapshot::CurrentBlock<Block>(); };
			a_client.commit = [latch, gate, flash = a_key.flash != nullptr](const FrameAnchors::Point&) {
				const auto* block = Snapshot::CurrentBlock<Block>();
				if (!block || !block->segments)
					return;
				const auto run = RenderGraph::RunGate::Current();
				const auto size = Revision::Adopted().Get(Vars::RenderSize());
				auto frame = block->frame;
				frame.RenderSize = float2{ static_cast<float>(size.width), static_cast<float>(size.height) };
				frame.MaxSigma = std::max(kMaxSigmaAt1080p * frame.RenderSize.y / kReferenceHeight, kMinSigma);
				latch->WriteValue(run, 0, frame);
				if (!block->segments->empty())
					latch->Write(run, kSegmentsOffset, std::as_bytes(std::span(*block->segments)));
				gate->OpenDraw(kBoltEntry, 6, frame.SegmentCount + kMaxStrikes);
				if (flash && block->flash.Count > 0) {
					latch->WriteValue(run, kFlashOffset, block->flash);
					gate->OpenDraw(kFlashEntry);
				}
				globals::features::proceduralLightning.renderedFrames.fetch_add(1, std::memory_order_relaxed);
			};
			return true;
		});
}

float ProceduralLightning::Uniform(float a_min, float a_max)
{
	return std::uniform_real_distribution<float>(a_min, a_max)(rng);
}

float ProceduralLightning::GetViewYaw()
{
	if (auto camera = CS_ENGINE_READ(Camera, CapturePoint, RE::Main::WorldRootCamera())) {
		const auto& worldToCam = camera->GetRuntimeData().worldToCam;
		return std::atan2(worldToCam[3][1], worldToCam[3][0]);
	}
	return Uniform(0.0f, Lightning::kTau);
}

float ProceduralLightning::GetStrikeFloor(float a_cameraZ) const
{
	constexpr float kFallbackDrop = 40000.0f;
	constexpr float kMaxDrop = 200000.0f;

	auto player = CS_ENGINE_READ(Player, CapturePoint, globals::game::player);
	auto world = player ? player->GetWorldspace() : nullptr;
	if (world) {
		const float waterHeight = world->GetDefaultWaterHeight();
		if (std::isfinite(waterHeight) && waterHeight < a_cameraZ && waterHeight > a_cameraZ - kMaxDrop)
			return waterHeight;
	}
	return a_cameraZ - kFallbackDrop;
}

float4 ProceduralLightning::GetBoltColor(const RE::Sky* a_sky) const
{
	if (settings.UseWeatherColor) {
		const auto* weather = a_sky->lastWeather && a_sky->currentWeatherPct < 0.5f ? a_sky->lastWeather : a_sky->currentWeather;
		if (weather) {
			const auto& color = weather->data.lightningColor;
			if (color.red || color.green || color.blue)
				return { color.red / 255.0f, color.green / 255.0f, color.blue / 255.0f, 1.0f };
		}
	}
	return { settings.Color[0], settings.Color[1], settings.Color[2], 1.0f };
}

bool ProceduralLightning::SpawnStrike(const RE::Sky* a_sky, bool a_preview)
{
	const auto slot = std::find_if(strikes.begin(), strikes.end(), [](const Strike& a_strike) { return !a_strike.Active; });
	if (slot == strikes.end() || segments.size() + kMinSegmentBudget > kMaxSegments)
		return false;

	const RE::NiPoint3& camera = eye;
	const float yaw = Uniform(0.0f, 1.0f) < settings.ViewBias ? GetViewYaw() + Uniform(-kViewSpread, kViewSpread) : Uniform(0.0f, Lightning::kTau);
	const float distance = Uniform(settings.MinDistance, settings.MaxDistance);
	const float floorZ = GetStrikeFloor(camera.z);
	const float topZ = camera.z + settings.CloudHeight;
	const float height = topZ - floorZ;

	const float3 end{ camera.x + std::cos(yaw) * distance, camera.y + std::sin(yaw) * distance, floorZ };
	const float3 start{ end.x + Uniform(-kBoltLean, kBoltLean) * height, end.y + Uniform(-kBoltLean, kBoltLean) * height, topZ };

	const Lightning::BoltConfig config{ settings.Alpha, settings.Beta, settings.Gamma, settings.MaxDepth, settings.MaxBranchDepth };
	generated.clear();
	Lightning::GenerateBolt(start, end, config, std::min(kMaxSegmentsPerBolt, kMaxSegments - segments.size()), rng, generated);
	if (generated.empty())
		return false;

	const uint32_t index = static_cast<uint32_t>(std::distance(strikes.begin(), slot));
	const float widthScale = kBaseWidth * settings.Width;
	segments.reserve(segments.size() + generated.size());
	for (const auto& bolt : generated) {
		const float width = widthScale * (0.35f + 0.65f * std::max(bolt.Start.Energy, bolt.End.Energy)) * std::pow(kBranchWidthFalloff, static_cast<float>(bolt.BranchDepth));
		segments.push_back({ bolt.Start.Position,
			bolt.Start.Energy * Smoothstep(kCloudFadeArrival, bolt.Start.Arrival),
			bolt.End.Position,
			bolt.End.Energy * Smoothstep(kCloudFadeArrival, bolt.End.Arrival),
			bolt.Start.Arrival,
			bolt.End.Arrival,
			width,
			index | (bolt.BranchDepth << kBranchDepthShift) });
	}
	segmentsDirty = true;

	Strike& strike = *slot;
	strike = {};
	strike.Active = true;
	strike.Preview = a_preview;
	strike.Age = a_preview ? 0.0f : -Uniform(0.0f, kBoltStagger);
	strike.Color = GetBoltColor(a_sky);
	strike.Glow = float4{ start.x, start.y, start.z - height * kGlowDrop, height * kGlowRadiusScale };

	const uint32_t restrikes = std::uniform_int_distribution<uint32_t>(0, settings.MaxRestrikes)(rng);
	float time = kLeaderTime * settings.Duration;
	strike.Strokes[0] = { time, 1.0f };
	strike.StrokeCount = 1;
	for (uint32_t i = 0; i < restrikes && strike.StrokeCount < kMaxStrokes; ++i) {
		time += Uniform(kRestrikeGapMin, kRestrikeGapMax) * settings.Duration;
		strike.Strokes[strike.StrokeCount++] = { time, Uniform(0.45f, 0.85f) * std::pow(0.9f, static_cast<float>(i)) };
	}
	strike.Lifetime = time + kGlowDecay * 4.0f * settings.Duration;

	debug.strikes++;
	debug.lastSegments = static_cast<uint32_t>(generated.size());
	return true;
}

void ProceduralLightning::SpawnBolts(const RE::Sky* a_sky, bool a_preview)
{
	const uint32_t bolts = std::uniform_int_distribution<uint32_t>(1, std::max(settings.MaxBoltsPerFlash, 1u))(rng);
	for (uint32_t i = 0; i < bolts; ++i) {
		if (!SpawnStrike(a_sky, a_preview))
			return;
	}
}

void ProceduralLightning::PollEngineFlash(const RE::Sky* a_sky)
{
	const uint32_t flashStartTime = a_sky->pad1CC;
	if (flashStartTime == lastFlashStartTime)
		return;
	lastFlashStartTime = flashStartTime;
	if (a_sky->flash > 0.0f)
		SpawnBolts(a_sky, false);
}

void ProceduralLightning::UpdateStrikes(float a_deltaTime)
{
	frameStrikes = {};
	flashAmount = {};
	for (uint32_t i = 0; i < kMaxStrikes; ++i) {
		Strike& strike = strikes[i];
		if (!strike.Active)
			continue;

		const float previousAge = strike.Age;
		strike.Age += a_deltaTime;
		if (strike.Age >= strike.Lifetime) {
			strike.Active = false;
			std::erase_if(segments, [i](const Segment& a_segment) { return (a_segment.Packed & ((1u << kBranchDepthShift) - 1u)) == i; });
			segmentsDirty = true;
			continue;
		}
		if (strike.Age < 0.0f)
			continue;

		StrikeData& data = frameStrikes[i];
		data.Color = strike.Color;
		data.Glow = strike.Glow;

		const float returnStroke = strike.Strokes[0].Time;
		if (strike.Age < returnStroke) {
			data.Main = kLeaderBrightness;
			data.Branch = kLeaderBrightness * kLeaderBranchScale;
			data.Front = strike.Age / returnStroke;
			continue;
		}

		data.Front = kFullyRevealed;
		float glow = 0.0f;
		for (uint32_t stroke = 0; stroke < strike.StrokeCount; ++stroke) {
			const auto& current = strike.Strokes[stroke];
			if (strike.Age < current.Time)
				break;

			const float since = previousAge < current.Time ? 0.0f : strike.Age - current.Time;
			const float channel = current.Amplitude * std::exp(-since / (kStrokeDecay * settings.Duration));
			data.Main = std::max(data.Main, channel);
			data.Branch = std::max(data.Branch, stroke == 0 ? channel : channel * kRestrikeBranch);
			glow = std::max(glow, current.Amplitude * std::exp(-since / (kGlowDecay * settings.Duration)));
		}
		data.CloudGlow = glow * settings.CloudGlow * kCloudGlowScale;
		flashAmount[i] = glow;
	}
}

void ProceduralLightning::ClearStrikes()
{
	strikes = {};
	segments.clear();
	segmentsDirty = false;
}

void ProceduralLightning::Capture(Snapshot::Builder& a_builder)
{
	auto& self = globals::features::proceduralLightning;
	if (!self.loaded)
		return;
	const std::scoped_lock lock(self.settingsLock);
	self.eye = a_builder.GameCamera().position;

	auto sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky);
	const bool exterior = sky && sky->mode.get() == RE::Sky::Mode::kFull;
	const bool enabled = self.settings.Enabled && exterior && !a_builder.Built().menus.loading;
	if (enabled) {
		self.PollEngineFlash(sky);
		if (self.testStrikeQueued)
			self.SpawnBolts(sky, true);
	} else {
		self.ClearStrikes();
	}
	self.testStrikeQueued = false;

	const bool previewing = std::ranges::any_of(self.strikes, [](const Strike& a_strike) { return a_strike.Active && a_strike.Preview; });
	const float seconds = std::clamp(CS_ENGINE_READ(Timer, CapturePoint, RE::GetSecondsSinceLastFrame()), 0.0f, kMaxDeltaTime);
	self.UpdateStrikes(a_builder.Built().menus.paused ? (previewing ? kPausedPreviewStep : 0.0f) : seconds);
	if (std::ranges::any_of(self.strikes, &Strike::Active))
		a_builder.Set(self.BuildBlock());
}

ProceduralLightning::Block ProceduralLightning::BuildBlock()
{
	if (std::exchange(segmentsDirty, false) || !publishedSegments)
		publishedSegments = std::make_shared<const std::vector<Segment>>(segments);

	Block block{ .segments = publishedSegments };
	std::ranges::copy(frameStrikes, block.frame.Strikes.begin());
	block.frame.FogParams = WorldOverlays::CaptureFog();
	block.frame.Intensity = settings.Intensity;
	block.frame.FogAbsorption = settings.FogAbsorption;
	block.frame.MinSigma = kMinSigma;
	block.frame.SegmentCount = static_cast<uint32_t>(segments.size());
	block.frame.WidthToGlow = kWidthToGlow;

	if (settings.GroundLight <= 0.0f)
		return block;
	for (uint32_t i = 0; i < kMaxStrikes; ++i) {
		if (!strikes[i].Active || flashAmount[i] <= 0.0f)
			continue;
		const float scale = flashAmount[i] * settings.GroundLight * kGroundFlashScale;
		const auto& color = strikes[i].Color;
		auto& flash = block.flash;
		flash.Source[flash.Count] = strikes[i].Glow;
		flash.Color[flash.Count] = float4{ std::pow(color.x, 2.2f) * scale, std::pow(color.y, 2.2f) * scale, std::pow(color.z, 2.2f) * scale, 0.0f };
		flash.Count++;
	}
	return block;
}

int ProceduralLightning::GetActiveShapePreset() const
{
	for (size_t i = 0; i < kShapePresets.size(); ++i) {
		const auto& preset = kShapePresets[i];
		if (preset.Alpha == settings.Alpha && preset.Beta == settings.Beta && preset.Gamma == settings.Gamma && preset.MaxDepth == settings.MaxDepth && preset.MaxBranchDepth == settings.MaxBranchDepth)
			return static_cast<int>(i);
	}
	return -1;
}

void ProceduralLightning::ApplyShapePreset(int a_preset)
{
	const auto& preset = kShapePresets[static_cast<size_t>(a_preset)];
	settings.Alpha = preset.Alpha;
	settings.Beta = preset.Beta;
	settings.Gamma = preset.Gamma;
	settings.MaxDepth = preset.MaxDepth;
	settings.MaxBranchDepth = preset.MaxBranchDepth;
}

void ProceduralLightning::DrawSettings()
{
	const std::scoped_lock lock(settingsLock);
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("enabled_tooltip"), "Bolts appear with the game's lightning flashes, so only in thunderstorm weathers and outdoors."));

	if (ImGui::TreeNodeEx(T(TKEY("appearance"), "Appearance"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::SliderFloat(T(TKEY("intensity"), "Brightness"), &settings.Intensity, 1.0f, 64.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("width"), "Width"), &settings.Width, 0.25f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("cloud_glow"), "Cloud Glow"), &settings.CloudGlow, 0.0f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_glow_tooltip"), "Soft light in the clouds around the top of each bolt. 0 turns it off."));
		ImGui::SliderFloat(T(TKEY("ground_light"), "Ground Light"), &settings.GroundLight, 0.0f, kMaxGroundLight, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("ground_light_tooltip"), "How brightly each flash lights the land, buildings and people from the side the bolt struck, fading with distance from it. Places under roofs and overhangs stay dark. Needs Skylighting. 0 turns it off."));
		ImGui::SliderFloat(T(TKEY("fog_absorption"), "Fog Absorption"), &settings.FogAbsorption, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("fog_absorption_tooltip"), "How much weather fog dims distant bolts."));
		ImGui::SliderFloat(T(TKEY("duration"), "Duration"), &settings.Duration, 0.5f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);

		ImGui::Checkbox(T(TKEY("use_weather_color"), "Use Weather Lightning Color"), &settings.UseWeatherColor);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("use_weather_color_tooltip"), "Tints bolts with the current weather's lightning color. Falls back to the color below if the weather has none."));
		ImGui::ColorEdit3(T(TKEY("color"), "Bolt Color"), settings.Color.data());
		ImGui::TreePop();
	}

	if (ImGui::TreeNodeEx(T(TKEY("strikes"), "Strikes"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::SliderInt(T(TKEY("max_bolts"), "Max Bolts per Flash"), reinterpret_cast<int*>(&settings.MaxBoltsPerFlash), 1, static_cast<int>(kMaxStrikes), "%d", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderInt(T(TKEY("max_restrikes"), "Max Re-strikes"), reinterpret_cast<int*>(&settings.MaxRestrikes), 0, static_cast<int>(kMaxStrokes) - 1, "%d", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("max_restrikes_tooltip"), "Extra pulses down the same channel, which makes the bolt flicker."));

		ImGui::SliderFloat(T(TKEY("min_distance"), "Min Distance"), &settings.MinDistance, 10000.0f, 300000.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("max_distance"), "Max Distance"), &settings.MaxDistance, 10000.0f, 300000.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		settings.MaxDistance = std::max(settings.MaxDistance, settings.MinDistance);
		ImGui::SliderFloat(T(TKEY("cloud_height"), "Cloud Height"), &settings.CloudHeight, 20000.0f, 150000.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_height_tooltip"), "How far above the camera bolts start, in game units."));
		ImGui::SliderFloat(T(TKEY("view_bias"), "Strike in View"), &settings.ViewBias, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("view_bias_tooltip"), "Chance a bolt lands in the direction you are looking instead of anywhere around you."));
		ImGui::TreePop();
	}

	if (ImGui::TreeNodeEx(T(TKEY("shape"), "Shape"))) {
		const char* presetNames[] = {
			T(TKEY("preset_classic"), "Classic"),
			T(TKEY("preset_dense"), "Dense"),
			T(TKEY("preset_sparse"), "Sparse"),
			T(TKEY("preset_chaotic"), "Chaotic"),
			T(TKEY("preset_smooth"), "Smooth"),
			T(TKEY("preset_branchy"), "Branchy")
		};
		static_assert(sizeof(presetNames) / sizeof(presetNames[0]) == kShapePresets.size());

		const int activePreset = GetActiveShapePreset();
		if (ImGui::BeginCombo(T(TKEY("preset"), "Preset"), activePreset >= 0 ? presetNames[activePreset] : T(TKEY("preset_custom"), "Custom"))) {
			for (int i = 0; i < IM_ARRAYSIZE(presetNames); ++i) {
				if (ImGui::Selectable(presetNames[i], i == activePreset))
					ApplyShapePreset(i);
			}
			ImGui::EndCombo();
		}

		ImGui::SliderFloat(T(TKEY("beta"), "Jaggedness"), &settings.Beta, 0.05f, 0.8f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("gamma"), "Branching"), &settings.Gamma, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("alpha"), "Branch Decay"), &settings.Alpha, 0.1f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("alpha_tooltip"), "Higher values make forks rarer and shorter further down the bolt."));
		ImGui::SliderInt(T(TKEY("max_depth"), "Detail"), reinterpret_cast<int*>(&settings.MaxDepth), 4, 12, "%d", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderInt(T(TKEY("max_branch_depth"), "Fork Levels"), reinterpret_cast<int*>(&settings.MaxBranchDepth), 0, 5, "%d", ImGuiSliderFlags_AlwaysClamp);
		ImGui::TreePop();
	}
}

void ProceduralLightning::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;
	const std::scoped_lock lock(settingsLock);

	if (Util::Button(T(TKEY("test_strike"), "Trigger Test Strike")))
		testStrikeQueued = true;
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("test_strike_tooltip"), "Fires a bolt now, in any weather. Outdoors only."));

	ImGui::Text("%s: %llu", T(TKEY("total_strikes"), "Bolts drawn"), debug.strikes);
	ImGui::Text("%s: %u", T(TKEY("last_segments"), "Last bolt segments"), debug.lastSegments);
	ImGui::Text("%s: %llu", T(TKEY("rendered_frames"), "Rendered frames"), renderedFrames.load(std::memory_order_relaxed));
}

void ProceduralLightning::LoadSettings(json& o_json)
{
	const std::scoped_lock lock(settingsLock);
	settings = o_json;
	const Settings defaults{};
	auto sanitize = [](float& a_value, float a_default, float a_min, float a_max) {
		a_value = std::clamp(std::isfinite(a_value) ? a_value : a_default, a_min, a_max);
	};
	sanitize(settings.Intensity, defaults.Intensity, 1.0f, 64.0f);
	sanitize(settings.Width, defaults.Width, 0.25f, 4.0f);
	sanitize(settings.CloudGlow, defaults.CloudGlow, 0.0f, 3.0f);
	sanitize(settings.GroundLight, defaults.GroundLight, 0.0f, kMaxGroundLight);
	sanitize(settings.FogAbsorption, defaults.FogAbsorption, 0.0f, 1.0f);
	sanitize(settings.Duration, defaults.Duration, 0.5f, 3.0f);
	sanitize(settings.MinDistance, defaults.MinDistance, 10000.0f, 300000.0f);
	sanitize(settings.MaxDistance, defaults.MaxDistance, 10000.0f, 300000.0f);
	sanitize(settings.CloudHeight, defaults.CloudHeight, 20000.0f, 150000.0f);
	sanitize(settings.ViewBias, defaults.ViewBias, 0.0f, 1.0f);
	sanitize(settings.Alpha, defaults.Alpha, 0.1f, 1.0f);
	sanitize(settings.Beta, defaults.Beta, 0.05f, 0.8f);
	sanitize(settings.Gamma, defaults.Gamma, 0.0f, 1.0f);
	for (size_t i = 0; i < settings.Color.size(); ++i)
		sanitize(settings.Color[i], defaults.Color[i], 0.0f, 1.0f);
	settings.MaxDistance = std::max(settings.MaxDistance, settings.MinDistance);
	settings.MaxBoltsPerFlash = std::clamp<uint>(settings.MaxBoltsPerFlash, 1, kMaxStrikes);
	settings.MaxRestrikes = std::clamp<uint>(settings.MaxRestrikes, 0, kMaxStrokes - 1);
	settings.MaxDepth = std::clamp<uint>(settings.MaxDepth, 4, 12);
	settings.MaxBranchDepth = std::clamp<uint>(settings.MaxBranchDepth, 0, 5);
}

void ProceduralLightning::SaveSettings(json& o_json)
{
	o_json = settings;
}

void ProceduralLightning::RestoreDefaultSettings()
{
	const std::scoped_lock lock(settingsLock);
	settings = {};
}

#undef I18N_KEY_PREFIX
