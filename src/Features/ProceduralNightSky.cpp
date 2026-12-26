// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "ProceduralNightSky.h"

#include "Features/LinearLighting.h"
#include "Features/WorldOverlays.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "Utils/ColorSpace.h"
#include "Utils/Moon.h"
#include "Utils/Sun.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.procedural_night_sky."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ProceduralNightSky::Settings,
	enabled,
	starIntensity,
	starTwinkle,
	auroraIntensity,
	auroraSpeed,
	auroraLighting,
	auroraDirectLight,
	auroraPalette,
	shootingStarRate,
	shootingStarIntensity,
	galaxySource,
	galaxyIntensity,
	galaxyDust,
	galaxyStyle,
	galaxyMoonWashout,
	showConstellations)

namespace
{
	constexpr std::string_view kAuroraModelPrefix = "Sky\\SkyrimAurora";

	constexpr const char* kClientId = "cs.night-sky";

	// AURORA_EVALUATE_RESOURCES order
	struct EvaluateBlock
	{
		SharedConstants::Handles shared;
		ShaderBindings::Handle sceneDepth;
	};

	// AURORA_COMPOSITE_RESOURCES order. The latch takes an index and an offset.
	struct CompositeBlock
	{
		SharedConstants::Handles shared;
		ShaderBindings::Handle sceneDepth, aurora, linearSampler;
		std::array<std::uint32_t, 2> sky;
	};

	enum GateEntry : std::uint32_t
	{
		kEvaluateEntry,
		kCompositeEntry,
		kGateEntries
	};

	struct ClientKey
	{
		std::shared_ptr<const RasterProgram> evaluate, composite;
		WorldOverlays::SkyReads reads;

		bool operator==(const ClientKey&) const = default;
	};

	struct AuroraPalette
	{
		float3 low;
		float3 high;
	};

	const AuroraPalette kAuroraDefault{ { 0.35f, 1.0f, 0.67f }, { 0.76f, 0.46f, 0.98f } };
	const AuroraPalette kAuroraGreenBlue{ { 0.35f, 1.0f, 0.76f }, { 0.35f, 0.62f, 1.0f } };
	const AuroraPalette kAuroraBlueViolet{ { 0.46f, 0.70f, 1.0f }, { 0.85f, 0.42f, 1.0f } };
	const AuroraPalette kAuroraRedYellow{ { 1.0f, 0.86f, 0.46f }, { 1.0f, 0.38f, 0.50f } };

	// The glow a full aurora adds to the directional light at the default setting, as a share of the moonlight it joins.
	// A thin or absent moon still counts as a quarter of this weather's full moon, so the glow never vanishes or takes over.
	constexpr float kAuroraLightShare = 0.12f;
	constexpr float kAuroraLightFloor = 0.25f;

	float Luminance(const float3& a_color)
	{
		return a_color.x * 0.2126f + a_color.y * 0.7152f + a_color.z * 0.0722f;
	}

	float AuroraLightStrength(float a_casterLuminance, float a_moonLuminance)
	{
		return kAuroraLightShare * std::clamp(a_casterLuminance, kAuroraLightFloor * a_moonLuminance, a_moonLuminance);
	}

	bool HasAurora(const RE::TESWeather* a_weather)
	{
		if (!a_weather)
			return false;
		const char* model = const_cast<RE::TESWeather*>(a_weather)->aurora.GetModel();
		return model && _strnicmp(model, kAuroraModelPrefix.data(), kAuroraModelPrefix.size()) == 0;
	}

	bool SameAurora(const RE::TESWeather* a_first, const RE::TESWeather* a_second)
	{
		return _stricmp(const_cast<RE::TESWeather*>(a_first)->aurora.GetModel(), const_cast<RE::TESWeather*>(a_second)->aurora.GetModel()) == 0;
	}

	const AuroraPalette& GetModelPalette(const RE::TESWeather* a_weather)
	{
		const char* variant = const_cast<RE::TESWeather*>(a_weather)->aurora.GetModel() + kAuroraModelPrefix.size();
		if (_strnicmp(variant, "GB", 2) == 0)
			return kAuroraGreenBlue;
		if (_strnicmp(variant, "BV", 2) == 0)
			return kAuroraBlueViolet;
		if (_strnicmp(variant, "RY", 2) == 0)
			return kAuroraRedYellow;
		return kAuroraDefault;
	}

	enum AuroraPaletteChoice : int
	{
		kPaletteAuto,
		kPaletteNightly,
		kPaletteGreen,
		kPaletteGreenBlue,
		kPaletteBlueViolet,
		kPaletteRedYellow,
		kPaletteCount
	};

	const AuroraPalette& GetNightlyPalette()
	{
		const auto* calendar = CS_ENGINE_READ(Calendar, CapturePoint, RE::Calendar::GetSingleton());
		const float days = calendar ? calendar->GetDaysPassed() : 0.0f;
		std::uint32_t hash = static_cast<std::uint32_t>(std::floor(days + 0.5f)) * 2654435761u;
		hash ^= hash >> 16;
		const std::uint32_t roll = hash % 20u;
		if (roll < 8u)
			return kAuroraDefault;
		if (roll < 13u)
			return kAuroraGreenBlue;
		if (roll < 17u)
			return kAuroraBlueViolet;
		return kAuroraRedYellow;
	}

	AuroraPalette GetAuroraPalette(const RE::Sky* a_sky, int a_choice)
	{
		switch (a_choice) {
		case kPaletteNightly:
			return GetNightlyPalette();
		case kPaletteGreen:
			return kAuroraDefault;
		case kPaletteGreenBlue:
			return kAuroraGreenBlue;
		case kPaletteBlueViolet:
			return kAuroraBlueViolet;
		case kPaletteRedYellow:
			return kAuroraRedYellow;
		default:
			break;
		}

		const auto* current = a_sky->currentWeather;
		const auto* previous = a_sky->lastWeather;
		if (!HasAurora(previous))
			return HasAurora(current) ? GetModelPalette(current) : kAuroraDefault;
		if (!HasAurora(current))
			return GetModelPalette(previous);

		const AuroraPalette& from = GetModelPalette(previous);
		const AuroraPalette& to = GetModelPalette(current);
		const float blend = a_sky->currentWeatherPct;
		return { float3::Lerp(from.low, to.low, blend), float3::Lerp(from.high, to.high, blend) };
	}

	enum GalaxySourceChoice : int
	{
		kGalaxyTexture,
		kGalaxyProcedural,
		kGalaxySourceCount
	};

	enum GalaxyStyleChoice : int
	{
		kGalaxyNatural,
		kGalaxyAstrophoto,
		kGalaxyNeighbour,
		kGalaxyStyleCount
	};

	constexpr float kMasserWashoutWeight = 1.0f;
	constexpr float kSecundaWashoutWeight = 0.5f;
	constexpr float kMaxMoonWashout = 0.85f;

	float GetMoonBrightness(const RE::Moon* a_moon)
	{
		if (!a_moon || !a_moon->root)
			return 0.0f;
		const auto flags = a_moon->root->GetFlags();
		if (flags.none(RE::NiAVObject::Flag::kDisplayObject) || flags.any(RE::NiAVObject::Flag::kHidden))
			return 0.0f;

		auto up = Util::Moon::GetFacingAxis(a_moon->root->local.rotate);
		if (up.Unitize() <= FLT_EPSILON)
			return 0.0f;
		const float elevation = std::clamp((up.z + 0.05f) / 0.25f, 0.0f, 1.0f);
		const float lit = Util::Moon::GetLightColor(a_moon, { .color = { 1.0f, 1.0f, 1.0f }, .intensity = 1.0f }).intensity;
		return lit * elevation * elevation * (3.0f - 2.0f * elevation);
	}

	bool ContainsNoCase(std::string_view a_text, std::string_view a_word)
	{
		return !std::ranges::search(a_text, a_word, [](char a_left, char a_right) {
			return std::tolower(static_cast<unsigned char>(a_left)) == std::tolower(static_cast<unsigned char>(a_right));
		}).empty();
	}

	std::optional<ProceduralNightSky::StarsLayer> ClassifyStarsShape(RE::BSGeometry* a_geometry)
	{
		std::string_view texture;
		if (const auto* property = skyrim_cast<RE::BSSkyShaderProperty*>(a_geometry->GetGeometryRuntimeData().shaderProperty.get()); property && property->pBaseTexture)
			texture = property->pBaseTexture->name.c_str();
		const std::string_view shape = a_geometry->name.c_str();
		auto matches = [&](std::string_view a_word) { return ContainsNoCase(texture, a_word) || ContainsNoCase(shape, a_word); };

		if (matches("constellation"))
			return ProceduralNightSky::StarsLayer::Constellations;
		if (matches("galaxy") || matches("nebula") || matches("milky"))
			return ProceduralNightSky::StarsLayer::Galaxy;
		if (matches("star"))
			return ProceduralNightSky::StarsLayer::StarField;
		return std::nullopt;
	}
}

float ProceduralNightSky::GetAuroraVisibility(const RE::Sky* a_sky)
{
	const auto* current = a_sky->currentWeather;
	const auto* previous = a_sky->lastWeather;
	const bool currentHasAurora = HasAurora(current);
	const bool previousHasAurora = HasAurora(previous);
	if (!current || (!currentHasAurora && !previousHasAurora))
		return 0.0f;

	float weatherWeight = 1.0f;
	if (previous) {
		if (!currentHasAurora)
			weatherWeight = 1.0f - a_sky->currentWeatherPct;
		else if (!previousHasAurora || !SameAurora(current, previous))
			weatherWeight = a_sky->currentWeatherPct;
	}

	float timeWeight = 1.0f;
	if (!current->data.flags.any(RE::TESWeather::WeatherDataFlag::kPermAurora)) {
		const float hour = a_sky->currentGameHour;
		const float inStart = a_sky->auroraInStart;
		const float inEnd = a_sky->auroraIn;
		const float outStart = a_sky->auroraOutStart;
		const float outEnd = a_sky->auroraOut;
		if (inStart > hour && hour > outEnd) {
			timeWeight = 0.0f;
		} else if (hour <= inEnd && hour >= outStart) {
			const float fade = (hour <= inStart || inEnd <= hour) ? (hour - outEnd) / (outStart - outEnd) : (hour - inStart) / (inEnd - inStart);
			timeWeight = std::isfinite(fade) ? std::clamp(fade, 0.0f, 1.0f) : 1.0f;
		}
	}

	return weatherWeight * timeWeight;
}

float ProceduralNightSky::GetMoonWashout(const RE::Sky* a_sky) const
{
	if (!a_sky || gameSettings.galaxyMoonWashout <= 0.0f)
		return 1.0f;
	const float moonlight = GetMoonBrightness(a_sky->masser) * kMasserWashoutWeight + GetMoonBrightness(a_sky->secunda) * kSecundaWashoutWeight;
	return 1.0f - gameSettings.galaxyMoonWashout * kMaxMoonWashout * std::min(moonlight, 1.0f);
}

ProceduralNightSky::PerFrameData ProceduralNightSky::GetCommonBufferData() const
{
	const auto* block = loaded ? Snapshot::CurrentBlock<Block>() : nullptr;
	PerFrameData data = block ? block->frame : PerFrameData{};
	data.radianceLimit = Util::Sun::GetMainTargetRadianceLimit();
	return data;
}

ProceduralNightSky::PerFrameData ProceduralNightSky::BuildFrame(const RE::Sky* sky) const
{
	PerFrameData data{};
	const auto& settings = gameSettings;
	if (!settings.enabled)
		return data;

	data.enabled = true;
	data.starIntensity = settings.starIntensity;
	data.starTwinkle = settings.starTwinkle;
	if (sky) {
		const AuroraPalette palette = GetAuroraPalette(sky, settings.auroraPalette);
		data.auroraLowColor = palette.low;
		data.auroraHighColor = palette.high;
		data.auroraIntensity = settings.auroraIntensity * GetAuroraVisibility(sky);
	}
	data.auroraTime = static_cast<float>(auroraClock);
	data.auroraLighting = settings.auroraLighting;
	data.galaxyIntensity = settings.galaxyIntensity * GetMoonWashout(sky);
	data.galaxyDust = settings.galaxyDust;
	data.galaxyProcedural = settings.galaxySource == kGalaxyProcedural;
	data.galaxyStyle = static_cast<uint>(settings.galaxyStyle);

	if (shootingStar.age < shootingStar.life) {
		const float headAngle = shootingStar.age * shootingStar.speed;
		const float tailAngle = std::max(headAngle - shootingStar.trail, 0.0f);
		const float progress = shootingStar.age / shootingStar.life;
		const float fadeIn = std::clamp(progress / 0.12f, 0.0f, 1.0f);
		const float fadeOut = std::clamp((1.0f - progress) / 0.3f, 0.0f, 1.0f);
		data.shootingStarHead = shootingStar.start * std::cos(headAngle) + shootingStar.direction * std::sin(headAngle);
		data.shootingStarTail = shootingStar.start * std::cos(tailAngle) + shootingStar.direction * std::sin(tailAngle);
		data.shootingStarIntensity = settings.shootingStarIntensity * shootingStar.brightness * fadeIn * fadeOut;
		data.shootingStarWidth = shootingStar.width;
	}
	return data;
}

float ProceduralNightSky::NextShootingStarRandom()
{
	shootingStarSeed ^= shootingStarSeed << 13;
	shootingStarSeed ^= shootingStarSeed >> 17;
	shootingStarSeed ^= shootingStarSeed << 5;
	return static_cast<float>(shootingStarSeed & 0xFFFFFFu) / 16777216.0f;
}

void ProceduralNightSky::SpawnShootingStar()
{
	constexpr float kTau = 6.2831853f;
	auto range = [this](float a_min, float a_max) { return a_min + (a_max - a_min) * NextShootingStarRandom(); };

	const float azimuth = NextShootingStarRandom() * kTau;
	const float elevation = range(0.35f, 1.2f);
	const float3 start{ std::cos(elevation) * std::cos(azimuth), std::cos(elevation) * std::sin(azimuth), std::sin(elevation) };
	const float3 east{ -std::sin(azimuth), std::cos(azimuth), 0.0f };
	const float3 north = start.Cross(east);

	const float heading = NextShootingStarRandom() * kTau;
	float3 direction = east * std::cos(heading) - north * (0.2f + 0.8f * std::abs(std::sin(heading)));
	direction.Normalize();

	const bool fireball = NextShootingStarRandom() < 0.08f;
	shootingStar.start = start;
	shootingStar.direction = direction;
	shootingStar.speed = range(0.45f, 1.1f);
	shootingStar.life = range(0.45f, 1.1f) * (fireball ? 1.5f : 1.0f);
	shootingStar.age = 0.0f;
	shootingStar.trail = range(0.1f, 0.28f);
	shootingStar.width = range(0.0011f, 0.002f) * (fireball ? 1.8f : 1.0f);
	shootingStar.brightness = range(4.0f, 10.0f) * (fireball ? 3.0f : 1.0f);
}

float3 ProceduralNightSky::GetAuroraLightColor(bool a_linear) const
{
	const auto sky = CS_ENGINE_READ(Sky, Other, globals::game::sky);
	if (!loaded || !sky || !gameSettings.enabled || gameSettings.auroraIntensity <= 0.0f || gameSettings.auroraDirectLight <= 0.0f)
		return {};
	const float visibility = GetAuroraVisibility(sky);
	if (visibility <= 0.0f)
		return {};
	// Most of the light comes from the bright lower border
	const AuroraPalette palette = GetAuroraPalette(sky, gameSettings.auroraPalette);
	float3 color = float3::Lerp(palette.low, palette.high, 0.25f);
	if (a_linear)
		Util::ColorSpace::SRGBToLinear(&color.x);
	const float luminance = Luminance(color);
	if (luminance <= 0.0f)
		return {};
	return color * (visibility * gameSettings.auroraDirectLight * std::min(gameSettings.auroraIntensity, 1.0f) / luminance);
}

void ProceduralNightSky::ApplyAuroraSunlight(RE::Sky* a_sky, const RE::NiColor& a_undimmed) const
{
	if (!a_sky)
		return;
	const bool linear = globals::features::linearLighting.IsLinearLightingActive();
	const float3 light = GetAuroraLightColor(linear);
	if (light == float3{})
		return;

	auto& sunlight = a_sky->skyColor[RE::TESWeather::ColorTypes::kSunlight];
	float3 current{ sunlight.red, sunlight.green, sunlight.blue };
	float3 undimmed{ a_undimmed.red, a_undimmed.green, a_undimmed.blue };
	if (linear) {
		Util::ColorSpace::SRGBToLinear(&current.x);
		Util::ColorSpace::SRGBToLinear(&undimmed.x);
	}
	current += light * AuroraLightStrength(Luminance(current), Luminance(undimmed));
	if (linear)
		Util::ColorSpace::LinearToSRGB(&current.x);
	sunlight = { current.x, current.y, current.z };
}

RE::NiColor ProceduralNightSky::GetAuroraWorkingLight(const RE::NiColor& a_casterLight, const RE::NiColor& a_moonlight) const
{
	const float3 light = GetAuroraLightColor(true);
	if (light == float3{})
		return {};
	const float strength = AuroraLightStrength(Luminance({ a_casterLight.red, a_casterLight.green, a_casterLight.blue }), Luminance({ a_moonlight.red, a_moonlight.green, a_moonlight.blue }));
	return { light.x * strength, light.y * strength, light.z * strength };
}

void ProceduralNightSky::UpdateShootingStar(float deltaTime)
{
	const auto& settings = gameSettings;
	if (shootingStar.age < shootingStar.life) {
		shootingStar.age += deltaTime;
		return;
	}

	if (!settings.enabled || settings.shootingStarRate <= 0.0f || settings.shootingStarIntensity <= 0.0f)
		return;

	shootingStarTimer -= deltaTime;
	if (shootingStarTimer > 0.0f)
		return;

	SpawnShootingStar();
	shootingStarTimer = -std::log(std::max(1.0f - NextShootingStarRandom(), 1e-4f)) * 60.0f / settings.shootingStarRate;
}

void ProceduralNightSky::PostPostLoad()
{
	Snapshot::RegisterCapture(&ProceduralNightSky::Capture);
}

void ProceduralNightSky::SetupResources()
{
	using namespace RenderGraph::Frame;
	auroraTexture = DeclareTexture2D("ProceduralNightSky::Aurora",
		RenderSized({ .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R16G16B16A16_FLOAT, .SampleDesc = { .Count = 1 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET }, 2),
		GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient });

	evaluateProgram = WorldOverlays::DeclareRaster("ProceduralNightSky::Evaluate", [] {
		return RasterProgram::Desc{ .pixelSource = "ProceduralNightSky/AuroraPS.hlsl",
			.languageVersion = L"2018",
			.constantWords = ShaderBindings::Words<EvaluateBlock>(),
			.defines = { { L"AURORA_EVALUATE", L"" } },
			.targets = { { .format = rhi::Format::R16G16B16A16_Float } } };
	});
	compositeProgram = WorldOverlays::DeclareRaster("ProceduralNightSky::Composite", [] {
		return RasterProgram::Desc{ .pixelSource = "ProceduralNightSky/AuroraPS.hlsl",
			.languageVersion = L"2018",
			.constantWords = ShaderBindings::Words<CompositeBlock>(),
			.defines = RenderGraph::AnchorPasses::Defines(WorldOverlays::SkyDefines()),
			.targets = { { .format = WorldOverlays::MainFormat(), .blend = WorldOverlays::AdditiveBlend() } } };
	});

	WorldOverlays::SetupSky();
	const auto sampler = std::make_shared<org::OwnedDescriptorBinding>(ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp));
	const auto gate = RenderGraph::RunGate::Create("cs.night-sky.gate", kGateEntries);
	client = DeclareClient<ClientKey>(
		kClientId, WorldOverlays::SkyDependencies(),
		[this](const Inputs& a_in) -> std::optional<ClientKey> { return ClientKey{ evaluateProgram.For(a_in), compositeProgram.For(a_in), WorldOverlays::SkyAt(a_in) }; },
		[this, sampler, gate](const ClientKey& a_key, FrameAnchors::ClientDesc& a_client) {
			using namespace RenderGraph::AnchorPasses;
			const auto depth = WorldOverlays::MainDepth();
			Builder builder(FrameAnchors::Anchor::EngineDraws, kClientId, WorldOverlays::kNightSky, {}, gate);
			builder.Add(Draw{ .name = "aurora.evaluate",
				.program = a_key.evaluate,
				.bindings = { Bind::Shared(), Bind::Srv(depth) },
				.target = TextureOf(*auroraTexture),
				.load = rhi::LoadOp::Clear,
				.gate = kEvaluateEntry });
			builder.Add(Draw{ .name = "aurora.composite",
				.program = a_key.composite,
				.bindings = { Bind::Shared(), Bind::Srv(depth), Bind::Srv(*auroraTexture), Bind::Handle(sampler->Index()), Bind::Table() },
				.target = WorldOverlays::MainColour(),
				.gate = kCompositeEntry,
				.table = WorldOverlays::SkyTable(a_key.reads) });
			a_client.id = kClientId;
			a_client.sharedConstants = true;
			a_client.passes = builder.TakeOrFatal("Procedural Night Sky");
			a_client.gates = { gate };
			a_client.registerResources = [aurora = auroraTexture](org::RenderGraph& a_graph) { aurora->Register(a_graph); };
			a_client.active = [] {
				const auto* block = WorldOverlays::Running() ? Snapshot::CurrentBlock<Block>() : nullptr;
				return block && block->drawAurora;
			};
			a_client.commit = [gate](const FrameAnchors::Point&) {
				gate->OpenDraw(kEvaluateEntry);
				gate->OpenDraw(kCompositeEntry);
			};
			return true;
		});
}

void ProceduralNightSky::Prepass()
{
	WorldOverlays::ObserveSky();
}

void ProceduralNightSky::UpdateStarsLayers(const RE::Sky* sky)
{
	const auto& settings = gameSettings;
	starsShapes.clear();
	auto* node = sky && sky->stars ? sky->stars->stars.get() : nullptr;
	if (node) {
		RE::BSGeometry* largest = nullptr;
		bool hasStarField = false;
		for (auto& child : node->GetChildren()) {
			auto* geometry = child ? child->AsGeometry() : nullptr;
			if (!geometry)
				continue;
			const auto layer = ClassifyStarsShape(geometry);
			hasStarField = hasStarField || layer == StarsLayer::StarField;
			if (layer != StarsLayer::Constellations && (!largest || geometry->worldBound.radius > largest->worldBound.radius))
				largest = geometry;
			starsShapes.push_back({ Snapshot::EngineRef(geometry), layer.value_or(StarsLayer::Galaxy) });
		}
		if (!hasStarField) {
			for (auto& shape : starsShapes) {
				if (shape.geometry.Names(largest))
					shape.layer = StarsLayer::StarField;
			}
		}
	}

	const bool active = settings.enabled;
	const bool hideGalaxy = active && (settings.galaxySource == kGalaxyProcedural || settings.galaxyIntensity <= 0.0f);
	const bool hideConstellations = active && !settings.showConstellations;

	auto wantsHidden = [&](const StarsShape& a_shape) {
		return a_shape.layer == StarsLayer::Constellations ? hideConstellations : a_shape.layer == StarsLayer::Galaxy && hideGalaxy;
	};
	if (!node)
		return;
	for (auto& child : node->GetChildren()) {
		auto* geometry = child ? child->AsGeometry() : nullptr;
		const auto shape = std::ranges::find_if(starsShapes, [&](const StarsShape& a_shape) { return a_shape.geometry.Names(geometry); });
		if (shape != starsShapes.end() && (starsCulled || wantsHidden(*shape)))
			geometry->SetAppCulled(wantsHidden(*shape));
	}
	starsCulled = std::ranges::any_of(starsShapes, wantsHidden);
}

std::optional<ProceduralNightSky::StarsLayer> ProceduralNightSky::GetStarsLayer(const void* a_geometry) const
{
	const auto* block = loaded ? Snapshot::CurrentBlock<Block>() : nullptr;
	if (!block)
		return std::nullopt;
	for (const auto& shape : block->stars) {
		if (shape.geometry.Names(a_geometry))
			return shape.layer;
	}
	return std::nullopt;
}

bool ProceduralNightSky::DrawsAurora() const
{
	return loaded && gameSettings.enabled && gameSettings.auroraIntensity > 0.0f;
}

void ProceduralNightSky::OnSkyUpdate(RE::Sky* a_sky)
{
	if (!loaded || !a_sky)
		return;
	{
		const std::scoped_lock lock(settingsLock);
		gameSettings = settings;
	}
	UpdateStarsLayers(a_sky);
	const bool weatherHasAurora = HasAurora(a_sky->currentWeather) || HasAurora(a_sky->lastWeather);
	if (const auto aurora = a_sky->auroraRoot.get())
		aurora->SetAppCulled(DrawsAurora() && weatherHasAurora);
}

void ProceduralNightSky::Capture(Snapshot::Builder& a_builder)
{
	auto& self = globals::features::proceduralNightSky;
	if (!self.loaded)
		return;
	const auto sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky);
	if (!a_builder.Built().menus.paused) {
		const float seconds = std::clamp(CS_ENGINE_READ(Timer, CapturePoint, RE::GetSecondsSinceLastFrame()), 0.0f, 0.1f);
		self.auroraClock += static_cast<double>(seconds) * self.gameSettings.auroraSpeed;
		self.UpdateShootingStar(seconds);
	}
	Block block{ .frame = self.BuildFrame(sky), .stars = self.starsShapes };
	block.drawAurora = block.frame.auroraIntensity > 0.0f && sky && sky->mode.get() == RE::Sky::Mode::kFull;
	a_builder.Set(std::move(block));
}

void ProceduralNightSky::DrawSettings()
{
	const std::scoped_lock lock(settingsLock);
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.enabled);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("enabled_tooltip"), "Replaces the vanilla stars and aurora. Each only shows when the weather and time of day would show it."));

	if (ImGui::TreeNodeEx(T(TKEY("stars"), "Stars"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::SliderFloat(T(TKEY("star_intensity"), "Brightness"), &settings.starIntensity, 0.0f, 16.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
		ImGui::SliderFloat(T(TKEY("star_twinkle"), "Twinkle"), &settings.starTwinkle, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("shooting_star_rate"), "Shooting Stars Per Minute"), &settings.shootingStarRate, 0.0f, 20.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("shooting_star_rate_tooltip"), "How often a shooting star crosses the sky. They only show where stars do, so clouds and daylight hide them. 0 turns them off."));
		ImGui::SliderFloat(T(TKEY("shooting_star_intensity"), "Shooting Star Brightness"), &settings.shootingStarIntensity, 0.0f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::Checkbox(T(TKEY("show_constellations"), "Show Constellations"), &settings.showConstellations);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("show_constellations_tooltip"), "Draws the game's constellation textures over the procedural stars."));
		ImGui::TreePop();
	}

	if (ImGui::TreeNodeEx(T(TKEY("galaxy"), "Milky Way"), ImGuiTreeNodeFlags_DefaultOpen)) {
		const char* galaxySourceNames[] = {
			T(TKEY("galaxy_source_texture"), "Sky Texture"),
			T(TKEY("galaxy_source_procedural"), "Procedural")
		};
		ImGui::Combo(T(TKEY("galaxy_source"), "Milky Way Source"), &settings.galaxySource, galaxySourceNames, IM_ARRAYSIZE(galaxySourceNames));
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("galaxy_source_tooltip"), "Sky Texture keeps the game's Milky Way, or a replacer's, behind the procedural stars. Procedural draws star clouds and dust lanes instead."));
		ImGui::SliderFloat(T(TKEY("galaxy_intensity"), "Milky Way Brightness"), &settings.galaxyIntensity, 0.0f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("galaxy_intensity_tooltip"), "0 hides it."));
		{
			auto _ = Util::DisableGuard(settings.galaxySource != kGalaxyProcedural);
			ImGui::SliderFloat(T(TKEY("galaxy_dust"), "Dust Lanes"), &settings.galaxyDust, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextWrapped("%s", T(TKEY("galaxy_dust_tooltip"), "How dark the procedural Milky Way's dust lanes are. They also dim the stars behind them."));
			const char* galaxyStyleNames[] = {
				T(TKEY("galaxy_style_natural"), "Natural"),
				T(TKEY("galaxy_style_astrophoto"), "Astrophoto"),
				T(TKEY("galaxy_style_neighbour"), "Neighbor Galaxy")
			};
			ImGui::Combo(T(TKEY("galaxy_style"), "Milky Way Style"), &settings.galaxyStyle, galaxyStyleNames, IM_ARRAYSIZE(galaxyStyleNames));
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextWrapped("%s", T(TKEY("galaxy_style_tooltip"), "Natural is a faint band as the eye sees it from a dark site. Astrophoto is a long-exposure look with a golden core, blue arms, pink nebulae and deep dust. Neighbor Galaxy is Natural with a large spiral galaxy of its own in the sky."));
		}
		ImGui::SliderFloat(T(TKEY("galaxy_moon_washout"), "Moonlight Washout"), &settings.galaxyMoonWashout, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("galaxy_moon_washout_tooltip"), "How much bright moons hide the Milky Way. A full moon high in the sky hides most of it; a new moon or a set moon hides almost none. 0 turns it off."));
		ImGui::TreePop();
	}

	if (ImGui::TreeNodeEx(T(TKEY("aurora"), "Aurora"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::SliderFloat(T(TKEY("aurora_intensity"), "Aurora Brightness"), &settings.auroraIntensity, 0.0f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("aurora_intensity_tooltip"), "Appears in weathers that have an aurora and replaces the vanilla one. 0 brings the vanilla aurora back."));
		ImGui::SliderFloat(T(TKEY("aurora_speed"), "Aurora Speed"), &settings.auroraSpeed, 0.0f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("aurora_lighting"), "Aurora Lighting"), &settings.auroraLighting, 0.0f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("aurora_lighting_tooltip"), "How strongly the aurora lights the world through Image Based Lighting. 0 turns it off."));
		ImGui::SliderFloat(T(TKEY("aurora_direct_light"), "Aurora Direct Light"), &settings.auroraDirectLight, 0.0f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("aurora_direct_light_tooltip"), "A faint glow in the aurora's color added to the moonlight. 0 turns it off."));
		const char* auroraPaletteNames[] = {
			T(TKEY("aurora_palette_auto"), "From Weather"),
			T(TKEY("aurora_palette_nightly"), "Vary Nightly"),
			T(TKEY("aurora_palette_green"), "Green and Violet"),
			T(TKEY("aurora_palette_green_blue"), "Green and Blue"),
			T(TKEY("aurora_palette_blue_violet"), "Blue and Violet"),
			T(TKEY("aurora_palette_red_yellow"), "Red and Yellow")
		};
		ImGui::Combo(T(TKEY("aurora_palette"), "Aurora Colors"), &settings.auroraPalette, auroraPaletteNames, IM_ARRAYSIZE(auroraPaletteNames));
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("aurora_palette_tooltip"), "From Weather follows the weather's aurora mesh; vanilla weathers only use green. Vary Nightly picks a palette for each night, mostly green."));
		ImGui::TreePop();
	}
}

void ProceduralNightSky::LoadSettings(json& o_json)
{
	const std::scoped_lock lock(settingsLock);
	settings = o_json;
	const Settings defaults{};
	auto sanitize = [](float& a_value, float a_default, float a_min, float a_max) {
		a_value = std::clamp(std::isfinite(a_value) ? a_value : a_default, a_min, a_max);
	};
	sanitize(settings.starIntensity, defaults.starIntensity, 0.0f, 16.0f);
	settings.auroraPalette = std::clamp(settings.auroraPalette, 0, static_cast<int>(kPaletteCount) - 1);
	sanitize(settings.starTwinkle, defaults.starTwinkle, 0.0f, 1.0f);
	sanitize(settings.auroraIntensity, defaults.auroraIntensity, 0.0f, 4.0f);
	sanitize(settings.auroraSpeed, defaults.auroraSpeed, 0.0f, 4.0f);
	sanitize(settings.auroraLighting, defaults.auroraLighting, 0.0f, 4.0f);
	sanitize(settings.auroraDirectLight, defaults.auroraDirectLight, 0.0f, 4.0f);
	sanitize(settings.shootingStarRate, defaults.shootingStarRate, 0.0f, 20.0f);
	sanitize(settings.shootingStarIntensity, defaults.shootingStarIntensity, 0.0f, 4.0f);
	settings.galaxySource = std::clamp(settings.galaxySource, 0, static_cast<int>(kGalaxySourceCount) - 1);
	sanitize(settings.galaxyIntensity, defaults.galaxyIntensity, 0.0f, 4.0f);
	sanitize(settings.galaxyDust, defaults.galaxyDust, 0.0f, 2.0f);
	settings.galaxyStyle = std::clamp(settings.galaxyStyle, 0, static_cast<int>(kGalaxyStyleCount) - 1);
	sanitize(settings.galaxyMoonWashout, defaults.galaxyMoonWashout, 0.0f, 1.0f);
}

void ProceduralNightSky::SaveSettings(json& o_json)
{
	o_json = settings;
}

void ProceduralNightSky::RestoreDefaultSettings()
{
	const std::scoped_lock lock(settingsLock);
	settings = {};
}

#undef I18N_KEY_PREFIX
