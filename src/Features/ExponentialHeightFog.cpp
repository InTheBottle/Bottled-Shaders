// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "ExponentialHeightFog.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "Features/DynamicCubemaps.h"
#include "Features/ExponentialHeightFog/ORGExponentialHeightFog.h"
#include "Features/IBL.h"
#include "Features/InteriorSun.h"
#include "Features/LightLimitFix.h"
#include "Features/LinearLighting.h"
#include "Features/TerrainShadows.h"
#include "Features/ViewAtmosphere.h"
#include "Features/ViewAtmosphere/ORGViewAtmosphere.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "State.h"
#include "TerrainHeightMap.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "Utils/GpuBlock.h"

#include <Render/LatchBlock.h>

#include <numbers>

#define I18N_KEY_PREFIX "feature.exp_height_fog."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ExponentialHeightFog::Settings,
	enabled,
	useDynamicCubemaps,
	startDistance,
	fogHeight,
	fogHeightFalloff,
	fogDensity,
	fogHeight2,
	fogHeightFalloff2,
	fogDensity2,
	directionalInscatteringMultiplier,
	directionalInscatteringAnisotropy,
	useSkyIBL,
	inscatteringTint,
	cubemapMipLevel,
	sunlightAttenuationAmount,
	respectVanillaFogFade,
	disableVanillaFog,
	fogInscatteringColor,
	originalFogColorAmount,
	originalFogColorOverride,
	volumetricFogEnabled,
	volumetricFogStartDistance,
	volumetricFogNearFadeInDistance,
	volumetricFogExtinctionScale,
	volumetricFogScatteringDistribution,
	volumetricFogAlbedo,
	volumetricFogEmissive,
	volumetricDirectionalScatteringIntensity,
	volumetricSkyLightingIntensity,
	volumetricFogNoiseScale,
	volumetricFogNoiseThreshold,
	volumetricFogNoiseVelocity,
	volumetricLocalLightScatteringIntensity,
	useVanillaFogSettings,
	vanillaFogStrength,
	fogLightingInfluence,
	distanceHazeMaxOpacity,
	distanceHazeStartDistance,
	distanceHazeFadeDistance,
	interiorFogStrength,
	interiorFogBrightness,
	interiorFogTint)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ExponentialHeightFog::MapFogSettings,
	enabled,
	strength,
	weatherInfluence,
	hazeHeight,
	mistHeight,
	mistAmount,
	sunScattering,
	horizonHaze,
	brightness,
	weatherDesaturation,
	weatherTint,
	weatherDarkening)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ExponentialHeightFog::ValleyMistSettings,
	enabled,
	amount,
	thickness,
	afterRain)

namespace
{
	constexpr float kMinimumFogRange = 1.0f;
	constexpr float kMinimumFogPower = 0.01f;
	constexpr float kMinimumFogTransmittance = 0.0001f;
	constexpr float kReferenceOpacityFraction = 0.5f;
	constexpr float kAnalyticalExtinctionScale = 0.001f * std::numbers::ln2_v<float> * std::numbers::ln2_v<float>;
	constexpr float4 kFallbackFogColor{ 0.85f, 0.88f, 0.92f, 1.0f };

	constexpr float kMinDistanceHazeFadeDistance = 1.0f;
	constexpr float kMaxDistanceHazeDistance = 200000.0f;

	constexpr float kMaxValleyMistThickness = 6000.0f;
	constexpr float kValleyMistDensity = 0.6f;
	constexpr float kValleyMistDepth = 1500.0f;
	constexpr float kValleyMistResponseSeconds = 60.0f;
	constexpr float kValleyMistRainHours = 3.0f;

	constexpr float kMaximumWeatherHistoryChange = 0.1f;

	constexpr const char* kMapGradeClientId = "cs.exp-height-fog.map-grade";

	// MapWeatherGradeCS.hlsl's push block.
	struct MapGradeBlock
	{
		SharedConstants::Handles shared;
		ShaderBindings::Handle scene;
		ShaderBindings::Latch grade;
	};

	constexpr float kMapHeightLimit = 60000.0f;
	constexpr float kMapHazeFalloff = 0.15f;
	constexpr float kMapHazeDensity = 0.08f;
	constexpr float kMapWeatherHazeBoost = 3.0f;
	constexpr float kMapMistFalloff = 0.6f;
	constexpr float kMapMistDensity = 0.6f;
	constexpr float kMapClearMist = 0.15f;
	constexpr float kMapSunAnisotropy = 0.3f;
	constexpr float kMapHorizonHazeStart = 60000.0f;
	constexpr float kMapHorizonHazeFade = 140000.0f;
	constexpr float kMapHorizonColorBlend = 0.35f;
	constexpr float kMapClearFogFar = 40000.0f;
	constexpr float kMapDenseFogFar = 6000.0f;

	float4 SanitizeColor(const RE::NiColor& a_color, const float4& a_fallback)
	{
		return float4{
			std::max(std::isfinite(a_color.red) ? a_color.red : a_fallback.x, 0.0f),
			std::max(std::isfinite(a_color.green) ? a_color.green : a_fallback.y, 0.0f),
			std::max(std::isfinite(a_color.blue) ? a_color.blue : a_fallback.z, 0.0f), 1.0f
		};
	}

	float ClampFinite(float a_value, float a_min, float a_max, float a_default)
	{
		return std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_default;
	}

	template <class T>
	void ClampFollowAndHazeSettings(T& a_settings)
	{
		const ExponentialHeightFog::Settings defaults{};
		a_settings.vanillaFogStrength = ClampFinite(a_settings.vanillaFogStrength, 0.0f, 4.0f, defaults.vanillaFogStrength);
		a_settings.fogLightingInfluence = ClampFinite(a_settings.fogLightingInfluence, 0.0f, 1.0f, defaults.fogLightingInfluence);
		a_settings.distanceHazeMaxOpacity = ClampFinite(a_settings.distanceHazeMaxOpacity, 0.0f, 1.0f, defaults.distanceHazeMaxOpacity);
		a_settings.distanceHazeStartDistance = ClampFinite(a_settings.distanceHazeStartDistance, 0.0f, kMaxDistanceHazeDistance, defaults.distanceHazeStartDistance);
		a_settings.distanceHazeFadeDistance = ClampFinite(a_settings.distanceHazeFadeDistance, kMinDistanceHazeFadeDistance, kMaxDistanceHazeDistance, defaults.distanceHazeFadeDistance);
		a_settings.interiorFogStrength = ClampFinite(a_settings.interiorFogStrength, 0.0f, 4.0f, defaults.interiorFogStrength);
		a_settings.interiorFogBrightness = ClampFinite(a_settings.interiorFogBrightness, 0.0f, 4.0f, defaults.interiorFogBrightness);
		for (int i = 0; i < 4; ++i)
			(&a_settings.interiorFogTint.x)[i] = ClampFinite((&a_settings.interiorFogTint.x)[i], 0.0f, 1.0f, (&defaults.interiorFogTint.x)[i]);
	}

	void ClampMapFogSettings(ExponentialHeightFog::MapFogSettings& a_map)
	{
		const ExponentialHeightFog::MapFogSettings defaults{};
		a_map.strength = ClampFinite(a_map.strength, 0.0f, 4.0f, defaults.strength);
		a_map.weatherInfluence = ClampFinite(a_map.weatherInfluence, 0.0f, 2.0f, defaults.weatherInfluence);
		a_map.hazeHeight = ClampFinite(a_map.hazeHeight, -kMapHeightLimit, kMapHeightLimit, defaults.hazeHeight);
		a_map.mistHeight = ClampFinite(a_map.mistHeight, -kMapHeightLimit, kMapHeightLimit, defaults.mistHeight);
		a_map.mistAmount = ClampFinite(a_map.mistAmount, 0.0f, 2.0f, defaults.mistAmount);
		a_map.sunScattering = ClampFinite(a_map.sunScattering, 0.0f, 4.0f, defaults.sunScattering);
		a_map.horizonHaze = ClampFinite(a_map.horizonHaze, 0.0f, 1.0f, defaults.horizonHaze);
		a_map.brightness = ClampFinite(a_map.brightness, 0.0f, 4.0f, defaults.brightness);
		a_map.weatherDesaturation = ClampFinite(a_map.weatherDesaturation, 0.0f, 1.0f, defaults.weatherDesaturation);
		a_map.weatherTint = ClampFinite(a_map.weatherTint, 0.0f, 1.0f, defaults.weatherTint);
		a_map.weatherDarkening = ClampFinite(a_map.weatherDarkening, 0.0f, 1.0f, defaults.weatherDarkening);
	}

	float WeatherFogginess(const RE::TESWeather* a_weather)
	{
		if (!a_weather)
			return 0.0f;
		using Flag = RE::TESWeather::WeatherDataFlag;
		const auto& flags = a_weather->data.flags;
		float score = 0.0f;
		if (flags.any(Flag::kRainy))
			score = 0.65f;
		else if (flags.any(Flag::kSnow))
			score = 0.55f;
		else if (flags.any(Flag::kCloudy))
			score = 0.3f;
		const float fogFar = a_weather->fogData.dayFar;
		if (std::isfinite(fogFar) && fogFar > 0.0f)
			score = std::max(score, std::clamp(std::log2(kMapClearFogFar / fogFar) / std::log2(kMapClearFogFar / kMapDenseFogFar), 0.0f, 1.0f));
		return score;
	}

	float MapWeatherFogginess(const RE::Sky* a_sky)
	{
		const float current = WeatherFogginess(a_sky->currentWeather);
		if (!a_sky->lastWeather)
			return current;
		const float pct = std::clamp(std::isfinite(a_sky->currentWeatherPct) ? a_sky->currentWeatherPct : 1.0f, 0.0f, 1.0f);
		return std::lerp(WeatherFogginess(a_sky->lastWeather), current, pct);
	}

	float4 MapFogColor(const ExponentialHeightFog::Block& a_sky)
	{
		return float4{ std::lerp(a_sky.fogFarColor.x, a_sky.horizonColor.x, kMapHorizonColorBlend), std::lerp(a_sky.fogFarColor.y, a_sky.horizonColor.y, kMapHorizonColorBlend),
			std::lerp(a_sky.fogFarColor.z, a_sky.horizonColor.z, kMapHorizonColorBlend), 1.0f };
	}

	void ApplyMapFog(ExponentialHeightFog::GpuSettings& a_data, ExponentialHeightFog::MapFogSettings a_map, const ExponentialHeightFog::Block& a_sky)
	{
		ClampMapFogSettings(a_map);
		const float weather = a_sky.weatherFogginess * a_map.weatherInfluence;

		a_data.useVanillaFogSettings = 0;
		a_data.disableVanillaFog = 1;
		a_data.startDistance = 0.0f;
		a_data.volumetricFogEnabled = 0;
		a_data.useSkyIBL = 0;
		a_data.originalFogColorAmount = 0.0f;
		a_data.sunlightAttenuationAmount = 0.0f;
		a_data.vanillaFogDensity = 0.0f;

		a_data.fogHeight = a_map.hazeHeight;
		a_data.fogHeightFalloff = kMapHazeFalloff;
		a_data.fogDensity = kMapHazeDensity * a_map.strength * (1.0f + kMapWeatherHazeBoost * weather);
		a_data.fogHeight2 = a_map.mistHeight;
		a_data.fogHeightFalloff2 = kMapMistFalloff;
		a_data.fogDensity2 = kMapMistDensity * a_map.strength * a_map.mistAmount * std::lerp(kMapClearMist, 1.0f, weather);

		a_data.directionalInscatteringMultiplier = a_map.sunScattering;
		a_data.directionalInscatteringAnisotropy = kMapSunAnisotropy;
		a_data.distanceHazeMaxOpacity = a_map.horizonHaze;
		a_data.distanceHazeStartDistance = kMapHorizonHazeStart;
		a_data.distanceHazeFadeDistance = kMapHorizonHazeFade;

		float4 color = MapFogColor(a_sky);
		color.x *= a_map.brightness;
		color.y *= a_map.brightness;
		color.z *= a_map.brightness;
		globals::features::linearLighting.SRGBToWorking(&color.x);
		a_data.fogInscatteringColor = color;
	}

	void ApplyInteriorFog(ExponentialHeightFog::GpuSettings& a_data)
	{
		if (!Util::IsInterior())
			return;
		a_data.vanillaFogStrength *= a_data.interiorFogStrength;
		a_data.fogDensity *= a_data.interiorFogStrength;
		a_data.fogDensity2 *= a_data.interiorFogStrength;

		const float tintAmount = a_data.interiorFogTint.w;
		float4 color{
			a_data.interiorFogBrightness * std::lerp(1.0f, a_data.interiorFogTint.x, tintAmount),
			a_data.interiorFogBrightness * std::lerp(1.0f, a_data.interiorFogTint.y, tintAmount),
			a_data.interiorFogBrightness * std::lerp(1.0f, a_data.interiorFogTint.z, tintAmount), 1.0f
		};
		for (auto* target : { &a_data.vanillaFogNearColor, &a_data.vanillaFogFarColor }) {
			target->x *= color.x;
			target->y *= color.y;
			target->z *= color.z;
		}
		globals::features::linearLighting.SRGBToWorking(&color.x);
		for (auto* target : { &a_data.inscatteringTint, &a_data.fogInscatteringColor }) {
			target->x *= color.x;
			target->y *= color.y;
			target->z *= color.z;
		}
	}

	float Halton(uint32_t a_index, uint32_t a_base)
	{
		float result = 0.0f;
		float invBase = 1.0f / static_cast<float>(a_base);
		float fraction = invBase;
		while (a_index > 0) {
			result += static_cast<float>(a_index % a_base) * fraction;
			a_index /= a_base;
			fraction *= invBase;
		}
		return result;
	}
}

ExponentialHeightFog::ExponentialHeightFog()
{
	settings.enabled.Bind(CS::SettingRegistry::Declare("ExponentialHeightFog.enabled"));
	settings.volumetricFogEnabled.Bind(CS::SettingRegistry::Declare("ExponentialHeightFog.volumetricFogEnabled"));
	settings.useSkyIBL.Bind(CS::SettingRegistry::Declare("ExponentialHeightFog.useSkyIBL"));
	settings.useDynamicCubemaps.Bind(CS::SettingRegistry::Declare("ExponentialHeightFog.useDynamicCubemaps"));
	settings.fogDensity.Bind(CS::SettingRegistry::Declare("ExponentialHeightFog.fogDensity"));
	settings.fogDensity2.Bind(CS::SettingRegistry::Declare("ExponentialHeightFog.fogDensity2"));
	settings.useVanillaFogSettings.Bind(CS::SettingRegistry::Declare("ExponentialHeightFog.useVanillaFogSettings"));
	settings.volumetricFogExtinctionScale.Bind(CS::SettingRegistry::Declare("ExponentialHeightFog.volumetricFogExtinctionScale"));
	valleyMist.enabled.Bind(CS::SettingRegistry::Declare("ExponentialHeightFog.valleyMist.enabled"));
}

void ExponentialHeightFog::PostPostLoad()
{
	Snapshot::RegisterCapture(&ExponentialHeightFog::Capture);
}

void ExponentialHeightFog::Capture(Snapshot::Builder& a_builder)
{
	if (!globals::features::exponentialHeightFog.loaded)
		return;
	Block block{};
	const auto* sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky);
	globals::features::exponentialHeightFog.UpdateValleyMist(block, sky, a_builder.Built().interior);
	if (sky) {
		const bool unbounded = sky->fogNear == std::numeric_limits<float>::infinity() || sky->fogFar == std::numeric_limits<float>::infinity();
		block.fogNear = std::max(std::isfinite(sky->fogNear) ? sky->fogNear : 0.0f, 0.0f);
		block.fogFar = std::max(std::isfinite(sky->fogFar) ? sky->fogFar : block.fogNear + kMinimumFogRange, block.fogNear + kMinimumFogRange);
		block.fogPower = std::max(std::isfinite(sky->fogPower) ? sky->fogPower : 1.0f, kMinimumFogPower);
		block.fogClamp = unbounded ? 0.0f : std::clamp(std::isfinite(sky->fogClamp) ? sky->fogClamp : 0.0f, 0.0f, 1.0f - kMinimumFogTransmittance);
		block.fogNearColor = SanitizeColor(sky->skyColor[static_cast<uint32_t>(RE::TESWeather::ColorTypes::kFogNear)], kFallbackFogColor);
		block.fogFarColor = SanitizeColor(sky->skyColor[static_cast<uint32_t>(RE::TESWeather::ColorTypes::kFogFar)], kFallbackFogColor);
		block.horizonColor = SanitizeColor(sky->skyColor[static_cast<uint32_t>(RE::TESWeather::ColorTypes::kHorizon)], kFallbackFogColor);
		block.weatherFogginess = MapWeatherFogginess(sky);
	}
	a_builder.Set(block);
}

void ExponentialHeightFog::RestoreDefaultSettings()
{
	settings = {};
	mapFog = {};
	valleyMist = {};
}

void ExponentialHeightFog::LoadSettings(json& o_json)
{
	settings = o_json;
	ClampFollowAndHazeSettings(settings);
	mapFog = {};
	if (const auto it = o_json.find("WorldMap"); it != o_json.end() && it->is_object())
		mapFog = *it;
	ClampMapFogSettings(mapFog);
	valleyMist = {};
	if (const auto it = o_json.find("ValleyMist"); it != o_json.end() && it->is_object())
		valleyMist = *it;
	const ValleyMistSettings defaults{};
	valleyMist.amount = ClampFinite(valleyMist.amount, 0.0f, 4.0f, defaults.amount);
	valleyMist.thickness = ClampFinite(valleyMist.thickness, 100.0f, kMaxValleyMistThickness, defaults.thickness);
	valleyMist.afterRain = ClampFinite(valleyMist.afterRain, 0.0f, 2.0f, defaults.afterRain);
}

void ExponentialHeightFog::SaveSettings(json& o_json)
{
	o_json = settings;
	o_json["WorldMap"] = mapFog;
	o_json["ValleyMist"] = valleyMist;
}

void ExponentialHeightFog::MigrateLegacySettings(json& o_json)
{
	// Community Shaders' "Disable in World Map" is World Map fog switched off here.
	const auto legacy = o_json.find("disableInWorldMap");
	if (legacy == o_json.end())
		return;
	if (legacy->is_boolean() && legacy->get<bool>()) {
		auto& worldMap = o_json["WorldMap"];
		if (!worldMap.is_object())
			worldMap = json::object();
		worldMap["enabled"] = false;
	}
	o_json.erase("disableInWorldMap");
}

namespace
{
	using FogCpu = ExponentialHeightFog::Settings;
	using FogGpu = ExponentialHeightFog::GpuSettings;

	// Every GPU field comes from the setting of the same name.
	using FogGpuBlock = CS::GpuBlock<FogGpu,
		CS::GpuField<&FogCpu::enabled, &FogGpu::enabled>,
		CS::GpuField<&FogCpu::useDynamicCubemaps, &FogGpu::useDynamicCubemaps>,
		CS::GpuField<&FogCpu::startDistance, &FogGpu::startDistance>,
		CS::GpuField<&FogCpu::fogHeight, &FogGpu::fogHeight>,
		CS::GpuField<&FogCpu::fogHeightFalloff, &FogGpu::fogHeightFalloff>,
		CS::GpuField<&FogCpu::fogDensity, &FogGpu::fogDensity>,
		CS::GpuField<&FogCpu::fogHeight2, &FogGpu::fogHeight2>,
		CS::GpuField<&FogCpu::fogHeightFalloff2, &FogGpu::fogHeightFalloff2>,
		CS::GpuField<&FogCpu::fogDensity2, &FogGpu::fogDensity2>,
		CS::GpuField<&FogCpu::directionalInscatteringMultiplier, &FogGpu::directionalInscatteringMultiplier>,
		CS::GpuField<&FogCpu::directionalInscatteringAnisotropy, &FogGpu::directionalInscatteringAnisotropy>,
		CS::GpuField<&FogCpu::useSkyIBL, &FogGpu::useSkyIBL>,
		CS::GpuColour<&FogCpu::inscatteringTint, &FogGpu::inscatteringTint>,
		CS::GpuField<&FogCpu::cubemapMipLevel, &FogGpu::cubemapMipLevel>,
		CS::GpuField<&FogCpu::sunlightAttenuationAmount, &FogGpu::sunlightAttenuationAmount>,
		CS::GpuField<&FogCpu::respectVanillaFogFade, &FogGpu::respectVanillaFogFade>,
		CS::GpuField<&FogCpu::disableVanillaFog, &FogGpu::disableVanillaFog>,
		CS::GpuColour<&FogCpu::fogInscatteringColor, &FogGpu::fogInscatteringColor>,
		CS::GpuField<&FogCpu::originalFogColorAmount, &FogGpu::originalFogColorAmount>,
		CS::GpuField<&FogCpu::volumetricFogEnabled, &FogGpu::volumetricFogEnabled>,
		CS::GpuField<&FogCpu::volumetricFogStartDistance, &FogGpu::volumetricFogStartDistance>,
		CS::GpuField<&FogCpu::volumetricFogNearFadeInDistance, &FogGpu::volumetricFogNearFadeInDistance>,
		CS::GpuColour<&FogCpu::volumetricFogAlbedo, &FogGpu::volumetricFogAlbedo>,
		CS::GpuColour<&FogCpu::volumetricFogEmissive, &FogGpu::volumetricFogEmissive>,
		CS::GpuField<&FogCpu::volumetricDirectionalScatteringIntensity, &FogGpu::volumetricDirectionalScatteringIntensity>,
		CS::GpuField<&FogCpu::volumetricSkyLightingIntensity, &FogGpu::volumetricSkyLightingIntensity>,
		CS::GpuField<&FogCpu::volumetricFogScatteringDistribution, &FogGpu::volumetricFogScatteringDistribution>,
		CS::GpuField<&FogCpu::volumetricFogExtinctionScale, &FogGpu::volumetricFogExtinctionScale>,
		CS::GpuField<&FogCpu::volumetricLocalLightScatteringIntensity, &FogGpu::volumetricLocalLightScatteringIntensity>,
		CS::GpuField<&FogCpu::volumetricFogNoiseScale, &FogGpu::volumetricFogNoiseScale>,
		CS::GpuField<&FogCpu::volumetricFogNoiseThreshold, &FogGpu::volumetricFogNoiseThreshold>,
		CS::GpuField<&FogCpu::volumetricFogNoiseVelocity, &FogGpu::volumetricFogNoiseVelocity>,
		CS::GpuColour<&FogCpu::originalFogColorOverride, &FogGpu::originalFogColorOverride>,
		CS::GpuField<&FogCpu::useVanillaFogSettings, &FogGpu::useVanillaFogSettings>,
		CS::GpuField<&FogCpu::vanillaFogStrength, &FogGpu::vanillaFogStrength>,
		CS::GpuField<&FogCpu::fogLightingInfluence, &FogGpu::fogLightingInfluence>,
		CS::GpuField<&FogCpu::distanceHazeMaxOpacity, &FogGpu::distanceHazeMaxOpacity>,
		CS::GpuField<&FogCpu::distanceHazeStartDistance, &FogGpu::distanceHazeStartDistance>,
		CS::GpuField<&FogCpu::distanceHazeFadeDistance, &FogGpu::distanceHazeFadeDistance>,
		CS::GpuField<&FogCpu::interiorFogStrength, &FogGpu::interiorFogStrength>,
		CS::GpuField<&FogCpu::interiorFogBrightness, &FogGpu::interiorFogBrightness>,
		CS::GpuField<&FogCpu::interiorFogTint, &FogGpu::interiorFogTint>>;
}

ExponentialHeightFog::GpuSettings ExponentialHeightFog::GetCommonBufferData() const
{
	GpuSettings data = FogGpuBlock::Fill(settings, [](float* a_colour) { globals::features::linearLighting.SRGBToWorking(a_colour); });
	data.volumetricDirectionalScatteringIntensity *= globals::features::interiorSun.GetVolumetricIntensity();
	ClampFollowAndHazeSettings(data);

	const auto& orgFog = ORGExponentialHeightFog::Get();
	if (orgFog.IsActive() && !orgFog.Readable() && !ORGViewAtmosphere::Get().SharedVolumeActive())
		data.volumetricFogEnabled = 0;

	if (IsSuppressed()) {
		data.enabled = 0;
		data.disableVanillaFog = 0;
		return data;
	}
	const auto* captured = Snapshot::CurrentBlock<Block>();
	const Block sky = captured ? *captured : Block{};
	if (globals::state->isMapMenuOpen) {
		ApplyMapFog(data, mapFog, sky);
		return data;
	}
	data.useVanillaFogSettings = FollowsVanillaFog();

	data.vanillaFogNear = sky.fogNear;
	data.vanillaFogFar = sky.fogFar;
	data.vanillaFogMaxOpacity = sky.fogClamp;
	data.vanillaFogPower = sky.fogPower;
	data.vanillaFogNearColor = sky.fogNearColor;
	data.vanillaFogFarColor = sky.fogFarColor;
	const auto& tint = settings.originalFogColorOverride;
	const float tintLuminance = 0.2126f * tint.x + 0.7152f * tint.y + 0.0722f * tint.z;
	if (data.useVanillaFogSettings && tint.w > 0.0f && tintLuminance > 0.0f) {
		for (auto* target : { &data.vanillaFogNearColor, &data.vanillaFogFarColor }) {
			const float scale = (0.2126f * target->x + 0.7152f * target->y + 0.0722f * target->z) / tintLuminance;
			target->x = std::lerp(target->x, tint.x * scale, tint.w);
			target->y = std::lerp(target->y, tint.y * scale, tint.w);
			target->z = std::lerp(target->z, tint.z * scale, tint.w);
		}
	}
	ApplyInteriorFog(data);
	FillValleyMist(data, sky);
	if (!data.useVanillaFogSettings)
		return data;

	data.disableVanillaFog = 1;
	data.startDistance = sky.fogNear;
	const float targetOpacity = data.vanillaFogMaxOpacity * kReferenceOpacityFraction;
	const float normalizedReference = std::pow(targetOpacity, 1.0f / sky.fogPower);
	const float referenceDistance = std::max((sky.fogFar - sky.fogNear) * normalizedReference, kMinimumFogRange);
	data.vanillaFogDensity = -std::log(std::max(1.0f - targetOpacity, kMinimumFogTransmittance)) / (referenceDistance * kAnalyticalExtinctionScale);
	return data;
}

bool ExponentialHeightFog::HasValleyMistMap() const
{
	return globals::features::terrainShadows.loaded && globals::features::terrainShadows.IsShadowMapReady() && !Util::IsInterior();
}

void ExponentialHeightFog::FillValleyMist(GpuSettings& a_data, const Block& a_block) const
{
	if (a_block.valleyMistLevel <= 0.0f || !valleyMist.enabled.Adopted() || !HasValleyMistMap())
		return;
	a_data.valleyMistDensity = kValleyMistDensity * a_block.valleyMistLevel;
	a_data.valleyMistThickness = valleyMist.thickness;
	a_data.valleyMistDepth = kValleyMistDepth;
	a_data.valleyMistHeightRange = globals::terrainHeightMap->GetPosRange();
}

void ExponentialHeightFog::UpdateValleyMist(Block& a_block, const RE::Sky* a_sky, bool a_interior)
{
	const auto* calendar = CS_ENGINE_READ(Calendar, CapturePoint, RE::Calendar::GetSingleton());
	if (!settings.enabled || !settings.volumetricFogEnabled || !valleyMist.enabled || !valleyMistMap.load(std::memory_order_relaxed) || a_interior || !a_sky || !calendar ||
		a_sky->mode.get() != RE::Sky::Mode::kFull) {
		valleyMistLevel = 0.0f;
		valleyMistRecentRain = 0.0f;
		valleyMistLastHours = -1.0f;
		return;
	}

	auto smoothstep = [](float a_edge0, float a_edge1, float a_value) {
		const float t = std::clamp((a_value - a_edge0) / (a_edge1 - a_edge0), 0.0f, 1.0f);
		return t * t * (3.0f - 2.0f * t);
	};
	using Flag = RE::TESWeather::WeatherDataFlag;
	const bool raining = a_sky->currentWeather && a_sky->currentWeather->data.flags.any(Flag::kRainy);
	const float rainNow = raining ? std::clamp(a_sky->currentWeatherPct, 0.0f, 1.0f) : 0.0f;

	// Game time drives the drying, so a wait or fast travel jumps it; a clock jump of over a day starts dry.
	const float hours = calendar->GetHoursPassed();
	const float elapsed = valleyMistLastHours < 0.0f ? 0.0f : hours - valleyMistLastHours;
	valleyMistLastHours = hours;
	if (elapsed < 0.0f || elapsed > 24.0f)
		valleyMistRecentRain = 0.0f;
	valleyMistRecentRain = std::max(rainNow, valleyMistRecentRain * std::exp(-std::max(elapsed, 0.0f) / kValleyMistRainHours));

	// Cold still air pools in hollows overnight and lingers past sunrise; wet ground after rain feeds it.
	const float hour = calendar->GetHour();
	const float dawn = smoothstep(3.0f, 5.0f, hour) * (1.0f - smoothstep(8.0f, 10.5f, hour));
	const float night = 0.4f * std::max(smoothstep(21.0f, 24.0f, hour), 1.0f - smoothstep(0.0f, 3.0f, hour));
	const float afterRain = valleyMist.afterRain * 0.6f * valleyMistRecentRain * (1.0f - rainNow);
	const float calm = 1.0f - smoothstep(0.3f, 0.8f, std::clamp(a_sky->windSpeed, 0.0f, 1.0f));
	const float target = valleyMist.amount * std::min(std::max(dawn, night) + afterRain, 1.5f) * calm;

	const float deltaTime = std::clamp(CS_ENGINE_READ(Timer, CapturePoint, RE::GetSecondsSinceLastFrame()), 0.0f, 0.1f);
	valleyMistLevel += (target - valleyMistLevel) * (elapsed > 1.0f ? 1.0f : 1.0f - std::exp(-deltaTime / kValleyMistResponseSeconds));
	if (valleyMistLevel < 1e-4f && target <= 0.0f)
		valleyMistLevel = 0.0f;
	a_block.valleyMistLevel = valleyMistLevel;
	a_block.valleyMistTarget = target;
}

bool ExponentialHeightFog::CanReuseHistory(const GpuSettings& current, const GpuSettings& previous)
{
	using Settings = GpuSettings;
	if (current.useVanillaFogSettings != previous.useVanillaFogSettings)
		return false;
	for (const auto field : {
			 &Settings::vanillaFogStrength, &Settings::fogLightingInfluence,
			 &Settings::fogDensity, &Settings::fogHeight, &Settings::fogHeightFalloff,
			 &Settings::fogDensity2, &Settings::fogHeight2, &Settings::fogHeightFalloff2,
			 &Settings::volumetricFogStartDistance,
			 &Settings::volumetricFogNearFadeInDistance, &Settings::volumetricFogExtinctionScale }) {
		const float value = current.*field;
		const float previousValue = previous.*field;
		if (std::abs(value - previousValue) > kMaximumWeatherHistoryChange * std::max(std::abs(value), std::abs(previousValue)))
			return false;
	}
	if (current.useVanillaFogSettings) {
		if (std::abs(current.vanillaFogDensity - previous.vanillaFogDensity) >
			kMaximumWeatherHistoryChange * std::max(current.vanillaFogDensity, previous.vanillaFogDensity))
			return false;
		auto weatherHistoryMatches = [](float value, float previousValue) {
			return std::abs(value - previousValue) <= kMaximumWeatherHistoryChange * std::max({ 1.0f, std::abs(value), std::abs(previousValue) });
		};
		for (const auto field : { &Settings::vanillaFogNear, &Settings::vanillaFogFar, &Settings::vanillaFogMaxOpacity, &Settings::vanillaFogPower }) {
			if (!weatherHistoryMatches(current.*field, previous.*field))
				return false;
		}
		for (const auto field : { &Settings::vanillaFogNearColor, &Settings::vanillaFogFarColor }) {
			const auto& color = current.*field;
			const auto& previousColor = previous.*field;
			if (!weatherHistoryMatches(color.x, previousColor.x) ||
				!weatherHistoryMatches(color.y, previousColor.y) ||
				!weatherHistoryMatches(color.z, previousColor.z))
				return false;
		}
	}
	return true;
}

bool ExponentialHeightFog::IsSuppressed() const
{
	return globals::state->isMapMenuOpen && (!mapFog.enabled || globals::state->IsFlatWorldMapOpen());
}

bool ExponentialHeightFog::FollowsVanillaFog() const
{
	return settings.useVanillaFogSettings.Adopted() && !Util::IsInterior();
}

void ExponentialHeightFog::DrawSettings()
{
	Util::Checkbox(T(TKEY("enable_exp_height_fog"), "Enable Exponential Height Fog"), settings.enabled);
	if (!ImGui::BeginTabBar("##ExponentialHeightFogTabs"))
		return;

	if (ImGui::BeginTabItem(T(TKEY("tab_general"), "General"))) {
		ImGui::BeginDisabled(settings.enabled == 0);
		DrawHeightFogSettings();
		ImGui::EndDisabled();
		ImGui::EndTabItem();
	}
	if (ImGui::BeginTabItem(T(TKEY("volumetric_fog"), "Volumetric Fog"))) {
		ImGui::BeginDisabled(settings.enabled == 0);
		DrawVolumetricSettings();
		ImGui::EndDisabled();
		ImGui::EndTabItem();
	}
	if (ImGui::BeginTabItem(T(TKEY("tab_world_map"), "World Map"))) {
		ImGui::BeginDisabled(settings.enabled == 0);
		DrawMapFogSettings();
		ImGui::EndDisabled();
		ImGui::EndTabItem();
	}
	ImGui::EndTabBar();
}

void ExponentialHeightFog::DrawMapFogSettings()
{
	ImGui::Checkbox(T(TKEY("map_fog_enabled"), "Enable World Map Fog"), &mapFog.enabled);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("map_fog_enabled_tooltip"), "Replaces the map's vanilla fog with low ground haze and valley mist that follow the current weather."));
	}
	auto _ = Util::DisableGuard(!mapFog.enabled);
	ImGui::SliderFloat(T(TKEY("map_fog_strength"), "Fog Strength"), &mapFog.strength, 0.0f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("map_fog_weather_influence"), "Weather Influence"), &mapFog.weatherInfluence, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("map_fog_weather_influence_tooltip"), "How much cloudy, rainy, snowy and foggy weather thickens the haze and mist."));
	}
	ImGui::SliderFloat(T(TKEY("map_fog_haze_height"), "Ground Haze Height"), &mapFog.hazeHeight, -kMapHeightLimit, kMapHeightLimit, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("map_fog_mist_height"), "Valley Mist Height"), &mapFog.mistHeight, -kMapHeightLimit, kMapHeightLimit, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("map_fog_mist_height_tooltip"), "World height the mist fills up to. Sea level is about -14000."));
	}
	ImGui::SliderFloat(T(TKEY("map_fog_mist_amount"), "Valley Mist Amount"), &mapFog.mistAmount, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("map_fog_sun_scattering"), "Sun Scattering"), &mapFog.sunScattering, 0.0f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("map_fog_horizon_haze"), "Horizon Haze"), &mapFog.horizonHaze, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("map_fog_brightness"), "Fog Brightness"), &mapFog.brightness, 0.0f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);

	ImGui::SeparatorText(T(TKEY("map_weather_colour"), "Weather Colour"));
	ImGui::TextWrapped("%s", T("feature.no_render_graph_port", "Not available in the Vulkan renderer yet. Your settings are kept."));
	Util::DisableGuard noPort(true);
	ImGui::SliderFloat(T(TKEY("map_weather_desaturation"), "Desaturation"), &mapFog.weatherDesaturation, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("map_weather_desaturation_tooltip"), "Drains colour from the map in overcast, rainy, snowy and foggy weather. Clear weather is untouched."));
	}
	ImGui::SliderFloat(T(TKEY("map_weather_tint"), "Fog Tint"), &mapFog.weatherTint, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("map_weather_tint_tooltip"), "Shifts the map toward the weather's fog colour in bad weather."));
	}
	ImGui::SliderFloat(T(TKEY("map_weather_darkening"), "Darkening"), &mapFog.weatherDarkening, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
}

void ExponentialHeightFog::DrawHeightFogSettings()
{
	Util::Checkbox(T(TKEY("use_vanilla_fog_settings"), "Follow Vanilla Fog"), settings.useVanillaFogSettings);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("use_vanilla_fog_settings_tooltip"), "Derives fog density, start distance, and colors from the active weather while keeping exponential height falloff. Weather Fog Strength scales density. Replaces vanilla distance fog. Exteriors only: interiors always use the manual height fog."));
	}
	ImGui::BeginDisabled(settings.useVanillaFogSettings == 0);
	ImGui::SliderFloat(T(TKEY("vanilla_strength"), "Weather Fog Strength"), &settings.vanillaFogStrength, 0.0f, 4.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("lighting_influence"), "Weather Lighting Influence"), &settings.fogLightingInfluence, 0.0f, 1.0f, "%.2f");
	ImGui::EndDisabled();

	ImGui::SeparatorText(T(TKEY("interiors"), "Interiors"));
	ImGui::SliderFloat(T(TKEY("interior_fog_strength"), "Interior Fog Strength"), &settings.interiorFogStrength, 0.0f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("interior_fog_strength_tooltip"), "Scales fog density inside interiors only. Below 1 thins the fog a cell's lighting template asks for."));
	}
	ImGui::SliderFloat(T(TKEY("interior_fog_brightness"), "Interior Fog Brightness"), &settings.interiorFogBrightness, 0.0f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("interior_fog_brightness_tooltip"), "Scales the fog color inside interiors only. Below 1 darkens fog that washes out dim rooms."));
	}
	ImGui::ColorEdit4(T(TKEY("interior_fog_tint"), "Interior Fog Tint"), (float*)&settings.interiorFogTint);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("interior_fog_tint_tooltip"), "Tints the fog color inside interiors. Alpha is how much of the tint applies."));
	}

	ImGui::SeparatorText(T(TKEY("density_height"), "Density and Height"));
	ImGui::BeginDisabled(settings.useVanillaFogSettings != 0);
	Util::SliderFloat(T(TKEY("fog_density"), "Fog Density"), settings.fogDensity, 0.0f, 1.0f, "%.3f");
	ImGui::SliderFloat(T(TKEY("start_distance"), "Start Distance"), &settings.startDistance, 0.0f, 100000.0f, "%.1f");
	ImGui::EndDisabled();
	ImGui::SliderFloat(T(TKEY("fog_height"), "Fog Height"), &settings.fogHeight, -22000.0f, 22000.0f, "%.1f");
	Util::HoverTip(T(TKEY("fog_height_tooltip"), "World height, in game units, where the fog has its full Fog Density. It thins out above this height and stays at full density below it."));
	ImGui::SliderFloat(T(TKEY("fog_height_falloff"), "Fog Height Falloff"), &settings.fogHeightFalloff, 0.001f, 2.0f, "%.3f");
	if (ImGui::TreeNode(T(TKEY("second_fog_layer"), "Second Fog Layer"))) {
		const auto secondLayerTip = [] {
			Util::HoverTip(T(TKEY("second_fog_layer_tooltip"),
				"Adds a second stacked exponential height fog layer with its own base height, density and height falloff.\n"
				"The two line integrals are summed.\n"
				"Use it for high-altitude haze above the ground layer or a distinct low-lying ground fog."));
		};
		ImGui::SliderFloat(T(TKEY("fog_height_2"), "Fog Height 2"), &settings.fogHeight2, -22000.0f, 22000.0f, "%.1f");
		secondLayerTip();
		ImGui::SliderFloat(T(TKEY("fog_height_falloff_2"), "Fog Height Falloff 2"), &settings.fogHeightFalloff2, 0.001f, 2.0f, "%.3f");
		secondLayerTip();
		Util::SliderFloat(T(TKEY("fog_density_2"), "Fog Density 2"), settings.fogDensity2, 0.0f, 1.0f, "%.3f");
		secondLayerTip();
		ImGui::TreePop();
	}
	ImGui::BeginDisabled(settings.useVanillaFogSettings == 0 && settings.volumetricFogEnabled == 0);
	Util::SliderFloat(T(TKEY("volumetric_extinction_scale"), "Extinction Scale"), settings.volumetricFogExtinctionScale, 0.0f, 10.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("volumetric_extinction_scale_tooltip"), "Scales fog density when following vanilla fog, including when volumetric fog is off. In manual mode, affects only volumetric fog."));
	}
	ImGui::EndDisabled();

	ImGui::SeparatorText(T(TKEY("color_lighting"), "Color and Lighting"));
	ImGui::ColorEdit4(T(TKEY("fog_inscattering_color"), "Fog Inscattering Color"), (float*)&settings.fogInscatteringColor);
	ImGui::BeginDisabled(settings.useVanillaFogSettings != 0);
	ImGui::SliderFloat(T(TKEY("original_fog_color_amount"), "Original Fog Color Amount"), &settings.originalFogColorAmount, 0.0f, 1.0f, "%.2f");
	ImGui::EndDisabled();
	ImGui::ColorEdit4(T(TKEY("original_fog_color_override"), "Original Fog Color Override"), (float*)&settings.originalFogColorOverride);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("original_fog_color_override_tooltip"),
							  "Replaces the weather's fog colour. Alpha blends from the weather colour (0) to this colour (1).\n"
							  "With weather fog settings, outdoors, only the hue changes: the weather fog keeps its brightness."));
	}
	ImGui::BeginDisabled(settings.useVanillaFogSettings != 0 && settings.fogLightingInfluence <= 0.0f);
	ImGui::SliderFloat(T(TKEY("dir_inscattering_mul"), "Directional Light Inscattering Multiplier"), &settings.directionalInscatteringMultiplier, 0.0f, 10.0f, "%.2f");
	ImGui::BeginDisabled(settings.directionalInscatteringMultiplier <= 0.0f);
	ImGui::SliderFloat(T(TKEY("dir_inscattering_anisotropy"), "Directional Light Inscattering Anisotropy"), &settings.directionalInscatteringAnisotropy, -0.99f, 0.99f, "%.3f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("dir_inscattering_anisotropy_tooltip"),
							  "Controls the asymmetry of inscattering via the Henyey-Greenstein phase function.\n"
							  "Positive values produce forward scattering (glow around sun).\n"
							  "Zero is isotropic. Negative values produce back scattering."));
	}
	ImGui::EndDisabled();
	ImGui::SliderFloat(T(TKEY("sunlight_attenuation"), "Sunlight Attenuation Amount"), &settings.sunlightAttenuationAmount, 0.0f, 1.0f, "%.2f");
	ImGui::EndDisabled();

	ImGui::SeparatorText(T(TKEY("vanilla_fog"), "Vanilla Fog"));
	ImGui::BeginDisabled(settings.useVanillaFogSettings != 0);
	ImGui::Checkbox(T(TKEY("disable_vanilla_fog"), "Disable Vanilla Fog"), (bool*)&settings.disableVanillaFog);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("disable_vanilla_fog_tooltip"), "Disables the vanilla fog entirely. Only exponential height fog will be applied."));
	}
	ImGui::EndDisabled();
	ImGui::Checkbox(T(TKEY("apply_vanilla_fade"), "Apply Vanilla Fade"), (bool*)&settings.respectVanillaFogFade);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("apply_vanilla_fade_tooltip"), "Applies vanilla fade brightness to exponential height fog."));
	}

	ImGui::SeparatorText(T(TKEY("inscattering_cubemap"), "Inscattering Cubemap"));
	ImGui::BeginDisabled(settings.useVanillaFogSettings != 0);
	ImGui::BeginDisabled(!globals::features::ibl.loaded);
	Util::Checkbox(T(TKEY("use_sky_ibl"), "Use Sky IBL for Exterior Inscattering"), settings.useSkyIBL);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("use_sky_ibl_tooltip"), "Adds the sky IBL color to the fog inscattering in exteriors. Requires the Image Based Lighting feature."));
	}
	ImGui::EndDisabled();
	ImGui::BeginDisabled(!globals::features::dynamicCubemaps.loaded);
	Util::Checkbox(T(TKEY("use_dynamic_cubemaps"), "Use Dynamic Cubemaps for Interior Inscattering"), settings.useDynamicCubemaps);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("use_dynamic_cubemaps_tooltip"), "Adds the dynamic environment cubemap color to the fog inscattering in interiors."));
	}
	ImGui::EndDisabled();
	const bool hasCubemapInscattering = (settings.useSkyIBL != 0 && globals::features::ibl.loaded) ||
	                                    (settings.useDynamicCubemaps != 0 && globals::features::dynamicCubemaps.loaded);
	ImGui::BeginDisabled(!hasCubemapInscattering);
	ImGui::ColorEdit4(T(TKEY("inscattering_cubemap_tint"), "Inscattering Cubemap Tint"), (float*)&settings.inscatteringTint);
	ImGui::BeginDisabled(settings.inscatteringTint.w <= 0.0f);
	ImGui::SliderFloat(T(TKEY("cubemap_mip_level"), "Cubemap Mip Level"), &settings.cubemapMipLevel, 1.0f, 8.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::EndDisabled();
	ImGui::EndDisabled();
	ImGui::EndDisabled();

	ImGui::SeparatorText(T(TKEY("distance_haze"), "Distance Haze"));
	ImGui::SliderFloat(T(TKEY("distance_haze_max_opacity"), "Haze Maximum Opacity"), &settings.distanceHazeMaxOpacity, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("distance_haze_max_opacity_tooltip"), "Adds haze at all heights using the fog colors above, while preserving dense height fog. Zero disables distance haze."));
	}
	ImGui::SliderFloat(T(TKEY("distance_haze_start_distance"), "Haze Start Distance"), &settings.distanceHazeStartDistance, 0.0f, kMaxDistanceHazeDistance, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("distance_haze_start_distance_tooltip"), "Horizontal distance from the camera where haze begins, in game units. Independent of height fog Start Distance."));
	}
	ImGui::SliderFloat(T(TKEY("distance_haze_fade_distance"), "Haze Fade Distance"), &settings.distanceHazeFadeDistance, kMinDistanceHazeFadeDistance, kMaxDistanceHazeDistance, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("distance_haze_fade_distance_tooltip"), "Horizontal distance beyond Haze Start Distance over which haze smoothly reaches its maximum opacity, in game units."));
	}
}

void ExponentialHeightFog::DrawVolumetricSettings()
{
	Util::Checkbox(T(TKEY("enable_volumetric_fog"), "Enable Volumetric Fog"), settings.volumetricFogEnabled);
	ImGui::BeginDisabled(settings.volumetricFogEnabled == 0);
	ImGui::BeginDisabled(settings.useVanillaFogSettings != 0);
	ImGui::SliderFloat(T(TKEY("volumetric_start_distance"), "Volumetric Start Distance"), &settings.volumetricFogStartDistance, 0.0f, 20000.0f, "%.0f");
	ImGui::SliderFloat(T(TKEY("near_fade_in_distance"), "Near Fade In Distance"), &settings.volumetricFogNearFadeInDistance, 0.0f, 20000.0f, "%.0f");
	ImGui::EndDisabled();
	if (ImGui::TreeNode(T(TKEY("volumetric_noise"), "Volumetric Noise"))) {
		ImGui::SliderFloat(T(TKEY("volumetric_noise_scale"), "Noise Scale"), &settings.volumetricFogNoiseScale, 0.0f, 0.01f, "%.6f");
		ImGui::SliderFloat(T(TKEY("volumetric_noise_threshold"), "Noise Threshold"), &settings.volumetricFogNoiseThreshold, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat3(T(TKEY("volumetric_noise_velocity"), "Noise Velocity"), &settings.volumetricFogNoiseVelocity.x, -1.0f, 1.0f, "%.3f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("volumetric_noise_tooltip"),
								  "Modulates the volumetric fog density with a 3D value noise field.\n"
								  "Noise Scale: spatial frequency of the fog clumps (0 = disabled).\n"
								  "Noise Threshold: soft cutoff that carves clumps out of the noise.\n"
								  "Noise Velocity: animation drift of the noise field, scaled by time."));
		}
		ImGui::TreePop();
	}

	ImGui::SeparatorText(T(TKEY("color_lighting"), "Color and Lighting"));
	ImGui::ColorEdit4(T(TKEY("volumetric_albedo"), "Volumetric Albedo"), (float*)&settings.volumetricFogAlbedo);
	ImGui::ColorEdit4(T(TKEY("volumetric_emissive"), "Volumetric Emissive"), (float*)&settings.volumetricFogEmissive);
	ImGui::BeginDisabled(settings.useVanillaFogSettings != 0 && settings.fogLightingInfluence <= 0.0f);
	ImGui::SliderFloat(T(TKEY("directional_scattering_intensity"), "Directional Scattering Intensity"), &settings.volumetricDirectionalScatteringIntensity, 0.0f, 10.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("sky_lighting_scattering_intensity"), "Sky Lighting Scattering Intensity"), &settings.volumetricSkyLightingIntensity, 0.0f, 10.0f, "%.2f");
	ImGui::BeginDisabled(!globals::features::lightLimitFix.loaded);
	ImGui::SliderFloat(T(TKEY("local_light_scattering_intensity"), "Local Light Scattering Intensity"), &settings.volumetricLocalLightScatteringIntensity, 0.0f, 10.0f, "%.2f");
	ImGui::EndDisabled();
	const bool hasScattering = settings.volumetricDirectionalScatteringIntensity > 0.0f || settings.volumetricSkyLightingIntensity > 0.0f ||
	                           (globals::features::lightLimitFix.loaded && settings.volumetricLocalLightScatteringIntensity > 0.0f);
	ImGui::BeginDisabled(!hasScattering);
	ImGui::SliderFloat(T(TKEY("volumetric_scattering_distribution"), "Volumetric Scattering Distribution"), &settings.volumetricFogScatteringDistribution, -0.9f, 0.9f, "%.2f");
	ImGui::EndDisabled();
	ImGui::EndDisabled();

	DrawValleyMistSettings();

	ImGui::TextWrapped("%s", T("feature.view_atmosphere.quality_location", "Grid quality and temporal sampling are configured in Atmosphere and Fog."));
	ImGui::EndDisabled();
}

void ExponentialHeightFog::DrawValleyMistSettings()
{
	ImGui::SeparatorText(T(TKEY("valley_mist"), "Valley Mist"));
	Util::Checkbox(T(TKEY("valley_mist_enabled"), "Enable Valley Mist"), valleyMist.enabled);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("valley_mist_enabled_tooltip"), "Mist pools in valleys, hollows and over lakes overnight and at dawn, and after rain, thinning as the day warms or the wind rises. Follows the land from Terrain Shadows' heightmap."));
	Util::DisableGuard disable(!valleyMist.enabled);
	ImGui::SliderFloat(T(TKEY("valley_mist_amount"), "Valley Mist Amount"), &valleyMist.amount, 0.0f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("valley_mist_thickness"), "Valley Mist Thickness"), &valleyMist.thickness, 100.0f, kMaxValleyMistThickness, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("valley_mist_thickness_tooltip"), "How high above the ground the mist reaches before thinning out, in game units (about 70 to a meter)."));
	ImGui::SliderFloat(T(TKEY("valley_mist_after_rain"), "Mist After Rain"), &valleyMist.afterRain, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("valley_mist_after_rain_tooltip"), "Extra mist rising from wet ground in the hours after rain stops."));
	if (valleyMist.enabled && !valleyMistMap.load(std::memory_order_relaxed))
		ImGui::TextWrapped("%s", T(TKEY("valley_mist_needs_heightmap"), "Valley mist needs Terrain Shadows and a heightmap for this worldspace."));
	const auto* captured = Snapshot::CurrentBlock<Block>();
	ImGui::Text("%s: %.2f / %.2f", T(TKEY("valley_mist_level"), "Mist now / building toward"), captured ? captured->valleyMistLevel : 0.0f, captured ? captured->valleyMistTarget : 0.0f);
}

D3D11_SAMPLER_DESC ExponentialHeightFog::SamplerDesc(bool a_comparison)
{
	D3D11_SAMPLER_DESC samplerDesc = {};
	samplerDesc.Filter = a_comparison ? D3D11_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.MaxAnisotropy = 1;
	samplerDesc.MinLOD = 0;
	samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
	if (a_comparison)
		samplerDesc.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
	return samplerDesc;
}

void ExponentialHeightFog::SetupResources()
{
	ORGExponentialHeightFog::Get().Setup();
	DeclareMapGrade();
}

std::optional<ExponentialHeightFog::MapGrade> ExponentialHeightFog::CurrentMapGrade() const
{
	const auto* captured = Snapshot::CurrentBlock<Block>();
	if (!loaded || !settings.enabled || !captured || !globals::state->isMapMenuOpen || IsSuppressed())
		return std::nullopt;

	auto map = mapFog;
	ClampMapFogSettings(map);
	const float weather = captured->weatherFogginess * map.weatherInfluence;
	const float saturation = std::max(1.0f - map.weatherDesaturation * weather, 0.0f);
	const float tintAmount = std::clamp(map.weatherTint * weather, 0.0f, 1.0f);
	const float brightness = std::max(1.0f - map.weatherDarkening * weather, 0.0f);
	if (saturation > 0.999f && tintAmount < 0.001f && brightness > 0.999f)
		return std::nullopt;

	MapGrade grade{ .tintColor = MapFogColor(*captured) };
	globals::features::linearLighting.SRGBToWorking(&grade.tintColor.x);
	grade.tintColor.w = tintAmount;
	const auto size = Util::RenderSize();
	grade.gradeParams = float4{ saturation, brightness, std::round(size.x), std::round(size.y) };
	return grade;
}

void ExponentialHeightFog::DeclareMapGrade()
{
	using namespace RenderGraph::Frame;
	const auto program = RenderGraph::Programs::Queue("ExponentialHeightFog",
		ComputeProgram::Desc{ .source = "ExponentialHeightFog/MapWeatherGradeCS.hlsl", .constantWords = ShaderBindings::Words<MapGradeBlock>() });
	const auto latch = RenderGraph::MakeLatch("cs.exp-height-fog.map-grade.latch", sizeof(MapGrade));
	const auto gate = RenderGraph::RunGate::Create("cs.exp-height-fog.map-grade.gate", 1);
	mapGradeClient = DeclareClient<bool>(
		kMapGradeClientId, DependsOn(settings.enabled), [this](const Inputs& a_in) { return a_in.Get(settings.enabled) ? std::optional(true) : std::nullopt; },
		[this, program, latch, gate](const bool&, FrameAnchors::ClientDesc& a_client) {
			using namespace RenderGraph::AnchorPasses;
			Builder builder(FrameAnchors::Anchor::PostProcessing, kMapGradeClientId, 0, latch, gate);
			builder.Add(Dispatch{ .name = "grade",
				.program = program.Get(),
				.bindings = { Bind::Shared(), Bind::Uav(FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGETS::kMAIN))), Bind::Latch(0) },
				.gate = 0 });
			a_client.id = kMapGradeClientId;
			a_client.sharedConstants = true;
			a_client.passes = builder.TakeOrFatal("Exponential Height Fog");
			a_client.gates = { gate };
			a_client.active = [this] { return CurrentMapGrade().has_value(); };
			a_client.commit = [this, latch, gate](const FrameAnchors::Point&) {
				const auto grade = CurrentMapGrade();
				if (!grade)
					return;
				latch->WriteValue(RenderGraph::RunGate::Current(), 0, *grade);
				gate->OpenDispatch(0, (static_cast<std::uint32_t>(grade->gradeParams.z) + 7u) / 8u, (static_cast<std::uint32_t>(grade->gradeParams.w) + 7u) / 8u);
			};
			return true;
		});
}

bool ExponentialHeightFog::VolumesOn(uint32_t a_enabled, uint32_t a_volumetricFogEnabled, float a_extinctionScale, float a_fogDensity, float a_fogDensity2,
	uint32_t a_useVanillaFogSettings, bool a_valleyMist)
{
	return a_enabled && a_volumetricFogEnabled && a_extinctionScale > 0.0f &&
	       (a_fogDensity > 0.0f || a_fogDensity2 > 0.0f || a_useVanillaFogSettings || (a_valleyMist && globals::features::terrainShadows.loaded));
}

ExponentialHeightFog::GridSizes ExponentialHeightFog::GridSizesFor(float2 a_size, uint32_t a_nearPixelSize, uint32_t a_nearSlices, uint32_t a_middlePixelSize,
	uint32_t a_middleSlices)
{
	uint32_t pixelSize = std::clamp(a_nearPixelSize, 4u, 64u);
	const uint32_t gridZ = std::clamp(a_nearSlices, 16u, 160u);
	uint32_t farPixelSize = std::clamp(a_middlePixelSize, 4u, 64u);
	const uint32_t farGridZ = std::clamp(a_middleSlices, 16u, 160u);
	const float2 renderSize = a_size;

	auto getGridSize = [&renderSize](uint32_t a_pixelSize, uint32_t a_gridZ) {
		return DirectX::XMUINT4{
			std::max(1u, static_cast<uint32_t>(std::ceil(renderSize.x / static_cast<float>(a_pixelSize)))),
			std::max(1u, static_cast<uint32_t>(std::ceil(renderSize.y / static_cast<float>(a_pixelSize)))),
			a_gridZ,
			0u
		};
	};
	DirectX::XMUINT4 gridSize = getGridSize(pixelSize, gridZ);

	constexpr uint64_t maxVolumeVoxels = 16ull * 1024ull * 1024ull;
	while (pixelSize < 64u &&
		   static_cast<uint64_t>(gridSize.x) * gridSize.y * gridSize.z > maxVolumeVoxels) {
		pixelSize++;
		gridSize = getGridSize(pixelSize, gridZ);
	}

	// The far volume must be coarser than the near volume.
	farPixelSize = std::max(farPixelSize, pixelSize);
	DirectX::XMUINT4 farGridSize = getGridSize(farPixelSize, farGridZ);
	while (farPixelSize < 64u &&
		   static_cast<uint64_t>(farGridSize.x) * farGridSize.y * farGridSize.z > maxVolumeVoxels / 4ull) {
		farPixelSize++;
		farGridSize = getGridSize(farPixelSize, farGridZ);
	}

	GridSizes sizes;
	sizes.nearSize = gridSize;
	sizes.farSize = farGridSize;
	// From 8-pixel cells up, one thread group per cell reduces the cell's depth footprint in parallel.
	sizes.nearGroupReduce = std::clamp(a_nearPixelSize, 4u, 64u) >= 8;
	sizes.farGroupReduce = sizes.nearGroupReduce || std::clamp(a_middlePixelSize, 4u, 64u) >= 8;
	return sizes;
}

ID3D11ShaderResourceView* ExponentialHeightFog::BuildEngineLocalShadowData(EngineLocalShadows& a_shadows) const
{
	auto* renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
	if (!renderer)
		return nullptr;
	auto& depthStencil = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS];
	if (!depthStencil.texture || !depthStencil.depthSRV)
		return nullptr;
	// The render side: the casters gave every light's maps back on the game side (the light set's capture). No light holds a slice, so no entry is written, and no light is read.
	if (DCLF::Features::Shadows::Native::RenderSet() && !Snapshot::EngineReads::InCapture())
		return REX::W32::AsReal(depthStencil.depthSRV);
	auto* smState = CS_ENGINE_READ(ShaderManagerState, RecordTime, globals::game::smState);
	if (!smState || !smState->shadowSceneNode[0])
		return nullptr;
	auto* shadowSceneNode = smState->shadowSceneNode[0];

	D3D11_TEXTURE2D_DESC textureDesc{};
	REX::W32::AsReal(depthStencil.texture)->GetDesc(&textureDesc);
	D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
	REX::W32::AsReal(depthStencil.depthSRV)->GetDesc(&viewDesc);
	if (viewDesc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2DARRAY || textureDesc.Width != textureDesc.Height)
		return nullptr;
	const uint32_t firstSlice = viewDesc.Texture2DArray.FirstArraySlice;
	const uint32_t sliceCount = std::min(textureDesc.ArraySize, LightLimitFix::ENGINE_SHADOW_MAP_SLICES);
	const float texel = 1.0f / static_cast<float>(std::max(textureDesc.Width >> viewDesc.Texture2DArray.MostDetailedMip, 1u));
	std::array<RE::BSShadowLight*, LightLimitFix::SHADOW_MASK_CHANNEL_COUNT> shadowLights{};
	std::array<uint32_t, LightLimitFix::SHADOW_MASK_CHANNEL_COUNT> maskClaims{};
	std::array<uint32_t, LightLimitFix::ENGINE_SHADOW_MAP_SLICES> sliceClaims{};
	const auto& runtimeData = shadowSceneNode->GetRuntimeData();
	for (const auto& entry : runtimeData.activeShadowLights) {
		auto* light = entry.get();
		if (!light || light == runtimeData.sunShadowDirLight || !light->light || !LightLimitFix::IsShadowMapRendered(shadowSceneNode, light))
			continue;
		const auto& lightData = light->GetRuntimeData();
		if (lightData.shadowmapDescriptors.empty())
			continue;
		const auto& descriptor = lightData.shadowmapDescriptors[0];
		const uint32_t slice = descriptor.shadowmapIndex;
		if (descriptor.renderTarget != RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS || slice >= sliceCount ||
			slice < firstSlice || slice - firstSlice >= viewDesc.Texture2DArray.ArraySize)
			continue;
		shadowLights[lightData.maskIndex] = light;
		maskClaims[lightData.maskIndex]++;
		sliceClaims[slice]++;
	}

	auto& shadows = a_shadows;
	const auto& eye = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
	for (uint32_t i = 0; i < shadows.size(); i++) {
		auto* light = shadowLights[i];
		if (!light || maskClaims[i] != 1)
			continue;
		const auto& lightData = light->GetRuntimeData();
		const auto& descriptor = lightData.shadowmapDescriptors[0];
		if (sliceClaims[descriptor.shadowmapIndex] != 1)
			continue;
		uint32_t type = LightLimitFix::LOCAL_SHADOW_TYPE_SPOT;
		float falloff = LightLimitFix::LOCAL_SHADOW_DEFAULT_SPOT_FALLOFF;
		if (light->GetIsParabolicLight()) {
			type = light->shadowMapCount == 2 ? LightLimitFix::LOCAL_SHADOW_TYPE_OMNI : LightLimitFix::LOCAL_SHADOW_TYPE_HEMISPHERE;
		} else if (light->GetIsFrustumLight()) {
			const float spotFalloff = static_cast<RE::BSShadowFrustumLight*>(light)->GetShadowFrustumLightRuntimeData().falloff;
			if (std::isfinite(spotFalloff) && spotFalloff > 0.0f)
				falloff = spotFalloff;
		} else {
			continue;
		}
		auto& data = shadows[i];
		static_assert(sizeof(data.ShadowProj) == sizeof(descriptor.lightTransform));
		std::memcpy(&data.ShadowProj, &descriptor.lightTransform, sizeof(data.ShadowProj));
		for (int column = 0; column < 4; column++)
			data.ShadowProj.m[3][column] = static_cast<float>(static_cast<double>(eye.x) * data.ShadowProj.m[0][column] + static_cast<double>(eye.y) * data.ShadowProj.m[1][column] + static_cast<double>(eye.z) * data.ShadowProj.m[2][column] + static_cast<double>(data.ShadowProj.m[3][column]));
		data.Params = float4{ static_cast<float>(type), light->light->GetLightRuntimeData().radius.x, lightData.shadowBiasScale * LightLimitFix::LOCAL_SHADOW_DEPTH_BIAS, 1.0f };
		data.Params2 = float4{ falloff, 0.0f, static_cast<float>(descriptor.shadowmapIndex - firstSlice), texel };
		data.Origin = float4{ eye.x, eye.y, eye.z, 0.0f };
	}
	return REX::W32::AsReal(depthStencil.depthSRV);
}

ExponentialHeightFog::VolumetricFogCB ExponentialHeightFog::BuildConstants(const ConstantInputs& a_inputs, bool& a_farGridEnabled) const
{
	const auto& quality = globals::features::viewAtmosphere.settings;
	const auto& gridSize = a_inputs.sizes.nearSize;
	const auto& farGridSize = a_inputs.sizes.farSize;

	// - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
	// Depth ranges. The near volume spans [nearPlane, nearEndDepth] at full resolution;
	// the far volume continues [nearEndDepth, totalFarPlane] at quarter lattice.
	// - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
	const auto cameraData = Util::GetCameraData();
	const float volumeStart = FollowsVanillaFog() ? 0.0f : std::max(settings.volumetricFogStartDistance, 0.0f);
	const float nearFadeInDistanceInv = !FollowsVanillaFog() && settings.volumetricFogNearFadeInDistance > 0.0f ? 1.0f / settings.volumetricFogNearFadeInDistance : 100000000.0f;
	const double nearPlane = std::max(static_cast<double>(cameraData.y), static_cast<double>(volumeStart));
	const double totalFarPlane = std::max(nearPlane + 1.0, static_cast<double>(std::max(quality.localRange, volumeStart + 1.0f)));
	const double nearEndDepth = std::min(
		std::max(static_cast<double>(std::max(quality.nearRange, 0.0f)), nearPlane + 1.0),
		totalFarPlane);
	a_farGridEnabled = nearEndDepth + 1.0 < totalFarPlane;

	auto computeGridZParams = [](double a_nearPlane, double a_farPlane, uint32_t a_gridZ, float a_distributionScale) {
		constexpr double kNearOffset = 0.095 * 100.0;
		// The offset must stay inside the slab: a fog start at or past Near Grid End leaves a 1-unit near slab.
		const double nearWithOffset = a_nearPlane + std::min(kNearOffset, 0.5 * (a_farPlane - a_nearPlane));
		const double depthDistributionScale = std::max(static_cast<double>(a_distributionScale), static_cast<double>(a_gridZ) / 120.0);
		const double farExp = std::exp2(std::min(static_cast<double>(a_gridZ) / depthDistributionScale, 120.0));
		const double gridZOffset = (a_farPlane - nearWithOffset * farExp) / (a_farPlane - nearWithOffset);
		const double gridZScale = (1.0 - gridZOffset) / nearWithOffset;
		return DirectX::XMFLOAT4{
			static_cast<float>(gridZScale),
			static_cast<float>(gridZOffset),
			static_cast<float>(depthDistributionScale),
			0.0f
		};
	};

	const uint32_t sharedFlags =
		(a_inputs.directionalShadow ? 1u : 0u) |
		(a_inputs.depth ? 2u : 0u) |
		(a_inputs.ibl ? 4u : 0u) |
		(a_inputs.skylighting ? 8u : 0u) |
		(a_inputs.terrainShadows ? 256u : 0u) |
		(a_inputs.cloudShadows ? 512u : 0u) |
		(a_inputs.physSkyTransmittance ? 1024u : 0u) |
		(a_inputs.physSkyShadowVolume ? 2048u : 0u) |
		(a_inputs.valleyMist ? 4096u : 0u);

	VolumetricFogCB cb{};
	cb.gridSizeAndFlags = {
		gridSize.x,
		gridSize.y,
		gridSize.z,
		sharedFlags |
			(a_inputs.depth && a_inputs.historyValid && a_inputs.depthHistory ? 16u : 0u) |
			(a_inputs.localLights ? 32u : 0u) |
			(a_inputs.localShadows ? 64u : 0u) |
			(a_inputs.engineLocalShadows ? 128u : 0u)
	};
	cb.invGridSizeAndNearFade = float4{
		1.0f / static_cast<float>(gridSize.x),
		1.0f / static_cast<float>(gridSize.y),
		1.0f / static_cast<float>(gridSize.z),
		nearFadeInDistanceInv
	};
	cb.gridZParams = computeGridZParams(nearPlane, nearEndDepth, gridSize.z, quality.depthDistribution);

	cb.farGridSizeAndFlags = {
		farGridSize.x,
		farGridSize.y,
		farGridSize.z,
		sharedFlags |
			(a_inputs.depth && a_inputs.historyValidFar && a_inputs.depthHistoryFar ? 16u : 0u)
	};
	cb.farInvGridSizeAndNearFade = float4{
		1.0f / static_cast<float>(farGridSize.x),
		1.0f / static_cast<float>(farGridSize.y),
		1.0f / static_cast<float>(farGridSize.z),
		nearFadeInDistanceInv
	};
	cb.farGridZParams = computeGridZParams(nearEndDepth, totalFarPlane, farGridSize.z, quality.depthDistribution);
	cb.farRange = float4{ static_cast<float>(nearEndDepth), static_cast<float>(totalFarPlane), 0.0f, 0.0f };

	cb.clipToWorld = Snapshot::FrameCamera::Main().GetCameraViewProjUnjittered().Invert();

	for (uint32_t i = 0; i < std::size(cb.frameJitterOffsets); i++) {
		const uint32_t temporalFrame = (globals::state->frameCount - i) & 1023u;
		cb.frameJitterOffsets[i] = float4{
			a_inputs.temporal ? Halton(temporalFrame, 2) : 0.5f,
			a_inputs.temporal ? Halton(temporalFrame, 3) : 0.5f,
			a_inputs.temporal ? Halton(temporalFrame, 5) : 0.5f,
			0.0f
		};
	}
	cb.historyParameters = float4{
		a_inputs.historyValid ? std::clamp(quality.historyWeight, 0.0f, 0.99f) : 0.0f,
		static_cast<float>(std::clamp(quality.historyMissSamples, 1u, 16u)),
		a_inputs.historyValidFar ? std::clamp(quality.historyWeight, 0.0f, 0.99f) : 0.0f,
		0.0f
	};
	cb.jitterParameters = float4{
		a_inputs.temporal ? std::max(quality.sampleJitter, 0.0f) : 0.0f,
		static_cast<float>(globals::state->frameCount % 8u),
		0.0f,
		0.0f
	};
	return cb;
}

void ExponentialHeightFog::Prepass()
{
	valleyMistMap.store(HasValleyMistMap(), std::memory_order_relaxed);
	if (!IsSuppressed())
		ORGExponentialHeightFog::Get().Prepass();
}

#undef I18N_KEY_PREFIX
