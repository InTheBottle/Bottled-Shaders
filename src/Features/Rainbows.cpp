// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Rainbows.h"

#include "Features/Rainbows/RainbowOptics.h"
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

#define I18N_KEY_PREFIX "feature.rainbows."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	Rainbows::Settings,
	Enabled,
	Moonbows,
	Strength,
	SecondaryBow,
	InnerGlow,
	DropSize,
	Chance,
	Linger,
	FogAbsorption)

namespace
{
	constexpr float kMaxStrength = 4.0f;
	constexpr float kMinDropSize = 10.0f;
	constexpr float kMaxDropSize = 1500.0f;
	constexpr float kMaxLinger = 120.0f;

	// Peak bow radiance at Strength 1 through a full rain curtain, as the albedo of a sunlit Lambert surface.
	constexpr float kPeakAlbedo = 0.25f;
	// The shower: rain falls from a cloud base this far above the camera, out to this distance, and this much
	// rain path (1/units) scatters about 63% of what a full curtain would. Game units, 70 per meter.
	constexpr float kRainHeight = 70000.0f;
	constexpr float kRainExtent = 350000.0f;
	constexpr float kRainDensity = 1.0f / 105000.0f;
	constexpr float kDepartedRainStart = 35000.0f;

	constexpr float kShowerStart = 0.05f;
	constexpr float kShowerEnd = 0.01f;
	constexpr float kFadeSeconds = 2.0f;
	constexpr float kMaxGameHourJump = 1.0f;

	constexpr const char* kClientId = "cs.rainbows";
	constexpr std::uint32_t kLutBytes = Rainbows::kLutSize * sizeof(float4);

	// RAINBOWS_RESOURCES order. A latch takes an index and an offset.
	struct PushBlock
	{
		SharedConstants::Handles shared;
		ShaderBindings::Handle sceneDepth, linearSampler;
		std::array<std::uint32_t, 2> sky, frame;
	};

	struct ClientKey
	{
		std::shared_ptr<const RasterProgram> program;
		WorldOverlays::SkyReads reads;

		bool operator==(const ClientKey&) const = default;
	};

	float Linearstep(float a_edge0, float a_edge1, float a_x)
	{
		if (a_edge1 <= a_edge0)
			return a_x >= a_edge1 ? 1.0f : 0.0f;
		return std::clamp((a_x - a_edge0) / (a_edge1 - a_edge0), 0.0f, 1.0f);
	}

	/** Rain falling in a weather, 0 to 1: drizzle (particle density 1) is fainter than a downpour (2 and up). */
	float WeatherRain(const RE::TESWeather* a_weather)
	{
		if (!a_weather || !a_weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy))
			return 0.0f;
		float density = 0.0f;
		if (a_weather->precipitationData)
			density = a_weather->precipitationData->GetSettingValue(RE::BGSShaderParticleGeometryData::DataID::kParticleDensity).f;
		if (!std::isfinite(density) || density <= 0.0f)
			return 0.6f;
		return std::clamp(density * 0.5f, 0.4f, 1.0f);
	}

	/** How freely sunlight reaches the rain under a weather's own sky. */
	float WeatherSunshine(const RE::TESWeather* a_weather)
	{
		using Flag = RE::TESWeather::WeatherDataFlag;
		if (!a_weather)
			return 0.0f;
		const auto& flags = a_weather->data.flags;
		if (flags.any(Flag::kRainy, Flag::kSnow))
			return 0.0f;
		if (flags.any(Flag::kCloudy))
			return 0.6f;
		if (flags.any(Flag::kPleasant))
			return 1.0f;
		return 0.8f;
	}
}

namespace
{
	constexpr float kReferenceDrop = 500.0f;
	constexpr float kReferenceSecondary = 0.43f;
	constexpr float kReferenceGlow = 0.35f;

	/** Peak luminance of the default bow, so Brightness means the same whatever the drop size. */
	float ReferencePeak()
	{
		static const float peak = [] {
			std::vector<RainbowOptics::RGB> profile;
			const float value = RainbowOptics::BuildProfile(kReferenceDrop, kReferenceSecondary, kReferenceGlow, Rainbows::kLutSize, Rainbows::kLutMaxDegrees, profile);
			return std::max(value, 1e-6f);
		}();
		return peak;
	}
}

void Rainbows::PostPostLoad()
{
	Snapshot::RegisterCapture(&Rainbows::Capture);
}

void Rainbows::SetupResources()
{
	using namespace RenderGraph::Frame;
	program = WorldOverlays::DeclareRaster("Rainbows", [] {
		return RasterProgram::Desc{ .pixelSource = "Rainbows/RainbowsPS.hlsl",
			.vertexSource = "Rainbows/RainbowsVS.hlsl",
			.languageVersion = L"2018",
			.constantWords = ShaderBindings::Words<PushBlock>(),
			.defines = RenderGraph::AnchorPasses::Defines(WorldOverlays::SkyDefines()),
			.targets = { { .format = WorldOverlays::MainFormat(), .blend = WorldOverlays::AdditiveBlend() } } };
	});

	WorldOverlays::SetupSky();
	const auto sampler = std::make_shared<org::OwnedDescriptorBinding>(ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp));
	const auto latch = RenderGraph::MakeLatch("cs.rainbows.latch", sizeof(FrameData) + kLutBytes);
	const auto gate = RenderGraph::RunGate::Create("cs.rainbows.gate", 1);
	client = DeclareClient<ClientKey>(
		kClientId, WorldOverlays::SkyDependencies(),
		[this](const Inputs& a_in) -> std::optional<ClientKey> { return ClientKey{ program.For(a_in), WorldOverlays::SkyAt(a_in) }; },
		[sampler, latch, gate](const ClientKey& a_key, FrameAnchors::ClientDesc& a_client) {
			using namespace RenderGraph::AnchorPasses;
			Builder builder(FrameAnchors::Anchor::EngineDraws, kClientId, WorldOverlays::kRainbows, latch, gate);
			builder.Add(Draw{ .name = "draw",
				.program = a_key.program,
				.bindings = { Bind::Shared(), Bind::Srv(WorldOverlays::MainDepth()), Bind::Handle(sampler->Index()), Bind::Table(), Bind::Latch(0) },
				.target = WorldOverlays::MainColour(),
				.gate = 0,
				.table = WorldOverlays::SkyTable(a_key.reads) });
			a_client.id = kClientId;
			a_client.sharedConstants = true;
			a_client.passes = builder.TakeOrFatal("Rainbows");
			a_client.gates = { gate };
			a_client.active = [] { return WorldOverlays::Running() && Snapshot::CurrentBlock<Block>(); };
			a_client.commit = [latch, gate](const FrameAnchors::Point&) {
				const auto* block = Snapshot::CurrentBlock<Block>();
				if (!block || !block->lut)
					return;
				const auto run = RenderGraph::RunGate::Current();
				latch->WriteValue(run, 0, block->frame);
				latch->Write(run, sizeof(FrameData), std::as_bytes(std::span(*block->lut)));
				gate->OpenDraw(0);
				globals::features::rainbows.renderedFrames.fetch_add(1, std::memory_order_relaxed);
			};
			return true;
		});
}

void Rainbows::Prepass()
{
	WorldOverlays::ObserveSky();
}

void Rainbows::EndShower()
{
	showerActive = false;
	showerHasBow = false;
	showerRain = 0.0f;
}

void Rainbows::UpdateWeather(float a_deltaTime)
{
	auto* sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky);
	auto* calendar = CS_ENGINE_READ(Calendar, CapturePoint, RE::Calendar::GetSingleton());
	const bool exterior = sky && sky->mode.get() == RE::Sky::Mode::kFull && !sky->flags.any(RE::Sky::Flags::kHideSky);

	float rain = 0.0f;
	float sunshine = 0.0f;
	if (exterior) {
		const float pct = std::clamp(sky->currentWeatherPct, 0.0f, 1.0f);
		if (const auto* incoming = sky->currentWeather)
			rain += WeatherRain(incoming) * Linearstep(incoming->data.precipitationBeginFadeIn / 255.0f, 1.0f, pct);
		if (const auto* outgoing = sky->lastWeather; outgoing && outgoing != sky->currentWeather)
			rain += WeatherRain(outgoing) * (1.0f - Linearstep(0.0f, outgoing->data.precipitationEndFadeOut / 255.0f, pct));
		rain = std::min(rain, 1.0f);
		sunshine = sky->lastWeather ? std::lerp(WeatherSunshine(sky->lastWeather), WeatherSunshine(sky->currentWeather), pct) : WeatherSunshine(sky->currentWeather);
	}
	debug.rain = rain;
	debug.sunshine = sunshine;

	// Game time drives the lingering, so it keeps pace with the timescale. A load, wait, sleep or fast travel
	// jumps the clock, and any shower from before the jump is gone.
	const float hours = calendar ? calendar->GetHoursPassed() : 0.0f;
	const float elapsedHours = lastGameHours < 0.0f ? 0.0f : hours - lastGameHours;
	lastGameHours = hours;
	if (elapsedHours < 0.0f || elapsedHours > kMaxGameHourJump || !exterior)
		EndShower();

	// Once the rain stops falling here it keeps falling where the shower moved off to, thinning over Linger.
	const float decay = settings.Linger > 0.0f ? std::exp(-std::max(elapsedHours, 0.0f) * 60.0f * 3.0f / settings.Linger) : 0.0f;
	showerRain = std::max(rain, showerRain * decay);

	if (!showerActive && rain > kShowerStart) {
		showerActive = true;
		showerHasBow = std::uniform_real_distribution<float>(0.0f, 1.0f)(rng) < settings.Chance;
	}
	if (showerActive && showerRain < kShowerEnd)
		EndShower();

	const float rainHere = showerRain > 0.0f ? std::clamp(rain / showerRain, 0.0f, 1.0f) : 0.0f;
	rainStart = (1.0f - rainHere) * kDepartedRainStart;

	if (!exterior) {
		visibility = 0.0f;
		return;
	}
	if (preview) {
		visibility = 1.0f;
		return;
	}

	const float target = showerHasBow ? showerRain * sunshine : 0.0f;
	visibility += (target - visibility) * (1.0f - std::exp(-a_deltaTime / kFadeSeconds));
	if (visibility < 1e-4f && target <= 0.0f)
		visibility = 0.0f;
}

void Rainbows::Capture(Snapshot::Builder& a_builder)
{
	auto& self = globals::features::rainbows;
	if (!self.loaded)
		return;
	const std::scoped_lock lock(self.settingsLock);
	const auto& settings = self.settings;
	const auto& menus = a_builder.Built().menus;
	if (!settings.Enabled || menus.loading) {
		self.visibility = 0.0f;
		self.lastGameHours = -1.0f;
		self.EndShower();
		return;
	}
	// Built here rather than on the first frame that draws a bow, where the 5-20 ms would show as a hitch.
	self.BuildLut();
	self.UpdateWeather(std::clamp(CS_ENGINE_READ(Timer, CapturePoint, RE::GetSecondsSinceLastFrame()), 0.0f, 0.1f));

	if (settings.Strength <= 0.0f || self.visibility <= 0.0f || menus.map)
		return;
	if (auto water = CS_ENGINE_READ(Water, CapturePoint, RE::TESWaterSystem::GetSingleton()); water && water->playerUnderwater)
		return;

	Block block{ .lut = self.lut };
	block.frame.FogParams = WorldOverlays::CaptureFog();
	block.frame.Intensity = settings.Strength * kPeakAlbedo * self.visibility;
	block.frame.FogAbsorption = settings.FogAbsorption;
	block.frame.MoonIntensity = settings.Moonbows ? 1.0f : 0.0f;
	block.frame.AngleToLut = 180.0f / (kLutMaxDegrees * std::numbers::pi_v<float>);
	block.frame.RainHeight = kRainHeight;
	block.frame.RainExtent = kRainExtent;
	block.frame.RainDensity = kRainDensity;
	block.frame.RainStart = self.rainStart;
	a_builder.Set(std::move(block));
}

void Rainbows::BuildLut()
{
	const LutKey key{ settings.DropSize, settings.SecondaryBow, settings.InnerGlow };
	if (key == lutKey)
		return;

	std::vector<RainbowOptics::RGB> profile;
	RainbowOptics::BuildProfile(settings.DropSize, settings.SecondaryBow, settings.InnerGlow, kLutSize, kLutMaxDegrees, profile);
	const float scale = 1.0f / ReferencePeak();
	auto texels = std::make_shared<std::array<float4, kLutSize>>();
	for (size_t i = 0; i < std::min<size_t>(profile.size(), kLutSize); ++i)
		(*texels)[i] = float4{ profile[i].r * scale, profile[i].g * scale, profile[i].b * scale, 0.0f };
	lut = std::move(texels);
	lutKey = key;
}

void Rainbows::DrawSettings()
{
	const std::scoped_lock lock(settingsLock);
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	Util::HoverTip(T(TKEY("enabled_tooltip"), "Rainbows form when sunlight falls on rain: as a shower passes, opposite the sun, and only outdoors."));

	ImGui::SliderFloat(T(TKEY("strength"), "Brightness"), &settings.Strength, 0.0f, kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	Util::HoverTip(T(TKEY("strength_tooltip"), "How bright the bow is against the rain behind it."));

	ImGui::Checkbox(T(TKEY("moonbows"), "Moonbows"), &settings.Moonbows);
	Util::HoverTip(T(TKEY("moonbows_tooltip"), "At night, bright moonlight on rain makes a faint, nearly white bow, opposite the moon that lights the scene. Needs Sky Sync's moonlight to come from a moon."));

	if (ImGui::TreeNodeEx(T(TKEY("appearance"), "Appearance"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::SliderFloat(T(TKEY("drop_size"), "Drop Size"), &settings.DropSize, kMinDropSize, kMaxDropSize, "%.0f um", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
		Util::HoverTip(T(TKEY("drop_size_tooltip"), "Raindrop radius in micrometers. Large drops give a narrow, vivid bow. Small drops add pastel fringes inside it, and mist-sized drops below about 30 fade it to a broad, white fogbow."));

		ImGui::SliderFloat(T(TKEY("secondary_bow"), "Secondary Bow"), &settings.SecondaryBow, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("secondary_bow_tooltip"), "Brightness of the outer bow, whose colors run in reverse, relative to the main bow. Real ones are a little under half as bright. 0 turns it off."));

		ImGui::SliderFloat(T(TKEY("inner_glow"), "Inner Glow"), &settings.InnerGlow, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("inner_glow_tooltip"), "The sky inside a rainbow is brighter than outside it, leaving a dark band between the two bows. 1 is physically correct."));

		ImGui::SliderFloat(T(TKEY("fog_absorption"), "Fog Absorption"), &settings.FogAbsorption, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("fog_absorption_tooltip"), "How much weather fog dims the bow."));
		ImGui::TreePop();
	}

	if (ImGui::TreeNodeEx(T(TKEY("showers"), "Showers"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::SliderFloat(T(TKEY("chance"), "Chance per Shower"), &settings.Chance, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("chance_tooltip"), "Chance that a shower leaves a rainbow once the sun comes out. Rolled when the rain starts."));

		ImGui::SliderFloat(T(TKEY("linger"), "Linger"), &settings.Linger, 0.0f, kMaxLinger, "%.0f min", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("linger_tooltip"), "Game minutes the bow stays in the departing rain after it stops falling where you are. It fades out over this time."));
		ImGui::TreePop();
	}
}

void Rainbows::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;
	const std::scoped_lock lock(settingsLock);

	ImGui::Checkbox(T(TKEY("preview"), "Preview"), &preview);
	Util::HoverTip(T(TKEY("preview_tooltip"), "Shows the bow now, in any weather, while checked. Outdoors only, and only where the sun or moon is low enough for it to be in view."));

	if (Util::Button(T(TKEY("roll_again"), "Roll Shower Again")))
		showerHasBow = showerActive && std::uniform_real_distribution<float>(0.0f, 1.0f)(rng) < settings.Chance;

	ImGui::Text("%s: %.2f", T(TKEY("debug_rain"), "Rain here"), debug.rain);
	ImGui::Text("%s: %.2f", T(TKEY("debug_shower"), "Shower rain"), showerRain);
	ImGui::Text("%s: %.2f", T(TKEY("debug_sunshine"), "Sunshine"), debug.sunshine);
	ImGui::Text("%s: %s", T(TKEY("debug_has_bow"), "Shower has a bow"), showerActive ? (showerHasBow ? T(TKEY("yes"), "Yes") : T(TKEY("no"), "No")) : "-");
	ImGui::Text("%s: %.3f", T(TKEY("debug_visibility"), "Visibility"), visibility);
	ImGui::Text("%s: %llu", T(TKEY("rendered_frames"), "Rendered frames"), renderedFrames.load(std::memory_order_relaxed));
}

void Rainbows::LoadSettings(json& o_json)
{
	const std::scoped_lock lock(settingsLock);
	settings = o_json;
	const Settings defaults{};
	auto sanitize = [](float& a_value, float a_default, float a_min, float a_max) {
		a_value = std::clamp(std::isfinite(a_value) ? a_value : a_default, a_min, a_max);
	};
	sanitize(settings.Strength, defaults.Strength, 0.0f, kMaxStrength);
	sanitize(settings.SecondaryBow, defaults.SecondaryBow, 0.0f, 1.0f);
	sanitize(settings.InnerGlow, defaults.InnerGlow, 0.0f, 1.0f);
	sanitize(settings.DropSize, defaults.DropSize, kMinDropSize, kMaxDropSize);
	sanitize(settings.Chance, defaults.Chance, 0.0f, 1.0f);
	sanitize(settings.Linger, defaults.Linger, 0.0f, kMaxLinger);
	sanitize(settings.FogAbsorption, defaults.FogAbsorption, 0.0f, 1.0f);
}

void Rainbows::SaveSettings(json& o_json)
{
	o_json = settings;
}

void Rainbows::RestoreDefaultSettings()
{
	const std::scoped_lock lock(settingsLock);
	settings = {};
}

#undef I18N_KEY_PREFIX
