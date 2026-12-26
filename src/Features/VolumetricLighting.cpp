#include "VolumetricLighting.h"

#include "CSEditor/SceneManager/WeatherTransition.h"
#include "Effects11.h"
#include "I18n/I18n.h"
#include "InteriorSun.h"
#include "SkySync.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "Utils/MathUtils.h"
#include "Utils/ThreadSide.h"
#include "Utils/UI.h"
#include "VolumetricLighting/ORGVolumetricLighting.h"

#define I18N_KEY_PREFIX "feature.volumetric_lighting."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	VolumetricLighting::TextureSize,
	Width,
	Height,
	Depth);

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	VolumetricLighting::Settings,
	ExteriorEnabled,
	ExteriorQuality,
	ExteriorCustomSize,
	ExteriorStrength,
	ExteriorSunFocus,
	ExteriorShaftDefinition,
	InteriorEnabled,
	InteriorQuality,
	InteriorCustomSize,
	InteriorStrength,
	InteriorSunFocus,
	InteriorShaftDefinition,
	Effects11Priority,
	SunRays,
	MoonRays,
	SunRaysIntensity,
	MoonRaysIntensity,
	RaysSkyColorAmount,
	RaysQuality,
	SunRaysShape,
	MoonRaysShape,
	RaysLinearColor);

VolumetricLighting::VolumetricLighting()
{
	settings.ExteriorEnabled.Bind(CS::SettingRegistry::Declare("VolumetricLighting.ExteriorEnabled"));
	settings.ExteriorQuality.Bind(CS::SettingRegistry::Declare("VolumetricLighting.ExteriorQuality"));
	settings.ExteriorCustomSize.Bind(CS::SettingRegistry::Declare("VolumetricLighting.ExteriorCustomSize"));
	settings.InteriorEnabled.Bind(CS::SettingRegistry::Declare("VolumetricLighting.InteriorEnabled"));
	settings.InteriorQuality.Bind(CS::SettingRegistry::Declare("VolumetricLighting.InteriorQuality"));
	settings.InteriorCustomSize.Bind(CS::SettingRegistry::Declare("VolumetricLighting.InteriorCustomSize"));
	settings.ExteriorStrength.Bind(CS::SettingRegistry::Declare("VolumetricLighting.ExteriorStrength"));
	settings.ExteriorSunFocus.Bind(CS::SettingRegistry::Declare("VolumetricLighting.ExteriorSunFocus"));
	settings.ExteriorShaftDefinition.Bind(CS::SettingRegistry::Declare("VolumetricLighting.ExteriorShaftDefinition"));
	settings.InteriorStrength.Bind(CS::SettingRegistry::Declare("VolumetricLighting.InteriorStrength"));
	settings.InteriorSunFocus.Bind(CS::SettingRegistry::Declare("VolumetricLighting.InteriorSunFocus"));
	settings.InteriorShaftDefinition.Bind(CS::SettingRegistry::Declare("VolumetricLighting.InteriorShaftDefinition"));
	settings.Effects11Priority.Bind(CS::SettingRegistry::Declare("VolumetricLighting.Effects11Priority"));
}

void VolumetricLighting::DrawSettings()
{
	Util::Checkbox(T(TKEY("enable_exteriors"), "Enable Volumetric Lighting in Exteriors"), settings.ExteriorEnabled);

	if (settings.ExteriorEnabled) {
		DrawVolumetricLightingSettings(settings.ExteriorQuality, settings.ExteriorCustomSize, false);
		DrawGodRaySettings(settings.ExteriorStrength, settings.ExteriorSunFocus, settings.ExteriorShaftDefinition, false);
	}

	Util::Checkbox(T(TKEY("enable_interiors"), "Enable Volumetric Lighting in Interiors"), settings.InteriorEnabled);

	if (settings.InteriorEnabled) {
		DrawVolumetricLightingSettings(settings.InteriorQuality, settings.InteriorCustomSize, true);
		DrawGodRaySettings(settings.InteriorStrength, settings.InteriorSunFocus, settings.InteriorShaftDefinition, true);
	}

	DrawEffects11PrioritySetting();

	ImGui::SeparatorText(T(TKEY("sun_rays_header"), "Sun and Moon Rays"));
	Util::DisableGuard notPorted(true);
	if (globals::features::effects11.loaded && globals::features::effects11.enableEffect)
		ImGui::TextDisabled("%s", T(TKEY("sun_rays_effects11_note"), "An Effects 11 preset is active and draws its own rays."));

	ImGui::Checkbox(T(TKEY("sun_rays"), "Sun Rays"), &settings.SunRays);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("sun_rays_tooltip"), "Screen-space rays from the sun, cut by clouds and anything in front of it."));
	ImGui::Checkbox(T(TKEY("moon_rays"), "Moon Rays"), &settings.MoonRays);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("moon_rays_tooltip"), "Rays from the moon that lights the night, following Sky Sync's moon light source."));

	ImGui::SliderFloat(T(TKEY("sun_rays_intensity"), "Sun Rays Intensity"), &settings.SunRaysIntensity, 0.0f, 10.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("moon_rays_intensity"), "Moon Rays Intensity"), &settings.MoonRaysIntensity, 0.0f, 10.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("rays_sky_color_amount"), "Rays Sky Colour Amount"), &settings.RaysSkyColorAmount, 0.0f, 10.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("rays_sky_color_amount_tooltip"), "Adds the horizon sky colour to the sun rays."));

	const char* raysQualityNames[] = {
		T(TKEY("rays_quality_low"), "Low"),
		T(TKEY("rays_quality_medium"), "Medium"),
		T(TKEY("rays_quality_high"), "High"),
		T(TKEY("rays_quality_very_high"), "Very High"),
		T(TKEY("rays_quality_extreme"), "Extreme")
	};
	ImGui::Combo(T(TKEY("rays_quality"), "Rays Quality"), &settings.RaysQuality, raysQualityNames, IM_ARRAYSIZE(raysQualityNames));

	const char* raysShapeNames[] = {
		T(TKEY("rays_shape_short"), "Short"),
		T(TKEY("rays_shape_medium"), "Medium"),
		T(TKEY("rays_shape_even"), "Even"),
		T(TKEY("rays_shape_long"), "Long"),
		T(TKEY("rays_shape_wide"), "Wide")
	};
	ImGui::Combo(T(TKEY("sun_rays_shape"), "Sun Rays Shape"), &settings.SunRaysShape, raysShapeNames, IM_ARRAYSIZE(raysShapeNames));
	ImGui::Combo(T(TKEY("moon_rays_shape"), "Moon Rays Shape"), &settings.MoonRaysShape, raysShapeNames, IM_ARRAYSIZE(raysShapeNames));

	ImGui::Checkbox(T(TKEY("rays_linear_color"), "Rays Linear Colour"), &settings.RaysLinearColor);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("rays_linear_color_tooltip"), "Colours the sun rays by the sun's hue alone, without its brightness."));
}

void VolumetricLighting::DrawGodRaySettings(CS::Setting<float>& strength, CS::Setting<float>& sunFocus, CS::Setting<float>& shaftDefinition, const bool isInterior)
{
	Util::SliderFloat(isInterior ? T(TKEY("interior_strength"), "Interior God Ray Strength") : T(TKEY("exterior_strength"), "Exterior God Ray Strength"),
		strength, 0.0f, MaxGodRayStrength, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("strength_tooltip"), "Brightness of the rays looking straight at the sun or moon, relative to the weather's own Volumetric Lighting record.\nA weather with no volumetric lighting stays dark at any strength."));

	Util::SliderFloat(isInterior ? T(TKEY("interior_sun_focus"), "Interior Sun Focus") : T(TKEY("exterior_sun_focus"), "Exterior Sun Focus"),
		sunFocus, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("sun_focus_tooltip"), "Where God Ray Strength is spent.\n0.00 scales the whole scene evenly, 1.00 scales only the rays around the sun or moon and leaves the rest of the sky at the weather's own level."));

	Util::SliderFloat(isInterior ? T(TKEY("interior_shaft_definition"), "Interior Shaft Definition") : T(TKEY("exterior_shaft_definition"), "Exterior Shaft Definition"),
		shaftDefinition, -1.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("shaft_definition_tooltip"), "How tightly the focused rays hug the sun or moon, plus a bias on the weather's scattering phase function.\nPositive values tighten them into defined shafts, negative values spread them into a wide glow."));
}

void VolumetricLighting::DrawEffects11PrioritySetting()
{
	if (!globals::features::effects11.loaded)
		return;

	const char* priorityNames[] = {
		T(TKEY("priority_effects11"), "Effects 11 Preset"),
		T(TKEY("priority_community_shaders"), "Strength Sliders"),
		T(TKEY("priority_combined"), "Both Combined")
	};

	Util::Combo(T(TKEY("priority"), "God Ray Intensity Source"), settings.Effects11Priority, priorityNames, IM_ARRAYSIZE(priorityNames));
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("priority_tooltip"), "Effects 11 presets set god ray intensity through the ENB [GAMEVOLUMETRICRAYS] Intensity key.\nThis chooses which one applies when both are active. The sliders take over on their own whenever the Effects 11 preset is switched off.\nShaft Definition is always applied, as Effects 11 does not control it."));
}

void VolumetricLighting::DrawVolumetricLightingSettings(CS::Setting<int32_t>& quality, CS::Setting<TextureSize>& customSize, const bool isInterior)
{
	auto& [Width, Height, Depth] = FetchCurrentSizeInUnits(isInterior);
	const char* qualityNames[] = {
		T(TKEY("quality_low"), "Low"),
		T(TKEY("quality_medium"), "Medium"),
		T(TKEY("quality_high"), "High"),
		T(TKEY("quality_custom"), "Custom")
	};

	Util::SliderInt(isInterior ? T(TKEY("interior_quality"), "Interior Quality") : T(TKEY("exterior_quality"), "Exterior Quality"), quality, 0,
		static_cast<uint8_t>(Quality::Count) - 1, qualityNames[std::clamp(quality.Get(), 0, static_cast<int32_t>(Quality::Count) - 1)], ImGuiSliderFlags_AlwaysClamp);

	const bool isCustomQuality = static_cast<Quality>(quality.Get()) == Quality::Custom;
	if (!isCustomQuality)
		ImGui::BeginDisabled();

	if (ImGui::SliderInt(isInterior ? T(TKEY("interior_width"), "Interior Width") : T(TKEY("exterior_width"), "Exterior Width"), &Width, 1, 20, FromUnits(Width, 32), ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput)) {
		auto size = customSize.Get();
		size.Width = Width * 32;
		customSize = size;
	}

	if (ImGui::SliderInt(isInterior ? T(TKEY("interior_height"), "Interior Height") : T(TKEY("exterior_height"), "Exterior Height"), &Height, 1, 20, FromUnits(Height, 32), ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput)) {
		auto size = customSize.Get();
		size.Height = Height * 32;
		customSize = size;
	}

	if (ImGui::SliderInt(isInterior ? T(TKEY("interior_depth"), "Interior Depth") : T(TKEY("exterior_depth"), "Exterior Depth"), &Depth, 1, 64, FromUnits(Depth, 10), ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput)) {
		auto size = customSize.Get();
		size.Depth = Depth * 10;
		customSize = size;
	}

	if (!isCustomQuality)
		ImGui::EndDisabled();
}

inline const char* VolumetricLighting::FromUnits(const int32_t value, const int32_t unitScale)
{
	static std::string s;
	s = std::to_string(value * unitScale);
	return s.c_str();
}

VolumetricLighting::TextureSize& VolumetricLighting::FetchCurrentSizeInUnits(const bool interior)
{
	auto& size = interior ? interiorSizeInUnits : exteriorSizeInUnits;
	size = interior ? VolumeSizeFor(settings.InteriorQuality, settings.InteriorCustomSize) : VolumeSizeFor(settings.ExteriorQuality, settings.ExteriorCustomSize);

	size.Height /= 32;
	size.Width /= 32;
	size.Depth /= 10;

	return size;
}

void VolumetricLighting::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.ExteriorQuality = std::clamp(settings.ExteriorQuality.Get(), 0, static_cast<int32_t>(Quality::Count) - 1);
	settings.InteriorQuality = std::clamp(settings.InteriorQuality.Get(), 0, static_cast<int32_t>(Quality::Count) - 1);
	const Settings defaults{};
	const auto sanitize = [](CS::Setting<float>& a_setting, const float a_default, const float a_min, const float a_max) {
		a_setting = Util::ClampFinite(a_setting.Get(), a_default, a_min, a_max);
	};
	sanitize(settings.ExteriorStrength, defaults.ExteriorStrength.Get(), 0.0f, MaxGodRayStrength);
	sanitize(settings.InteriorStrength, defaults.InteriorStrength.Get(), 0.0f, MaxGodRayStrength);
	sanitize(settings.ExteriorSunFocus, defaults.ExteriorSunFocus.Get(), 0.0f, 1.0f);
	sanitize(settings.InteriorSunFocus, defaults.InteriorSunFocus.Get(), 0.0f, 1.0f);
	sanitize(settings.ExteriorShaftDefinition, defaults.ExteriorShaftDefinition.Get(), -1.0f, 1.0f);
	sanitize(settings.InteriorShaftDefinition, defaults.InteriorShaftDefinition.Get(), -1.0f, 1.0f);
	settings.Effects11Priority = std::clamp(settings.Effects11Priority.Get(), 0, static_cast<int32_t>(GodRayPriority::Count) - 1);
	settings.SunRaysIntensity = Util::ClampFinite(settings.SunRaysIntensity, defaults.SunRaysIntensity, 0.0f, 10.0f);
	settings.MoonRaysIntensity = Util::ClampFinite(settings.MoonRaysIntensity, defaults.MoonRaysIntensity, 0.0f, 10.0f);
	settings.RaysSkyColorAmount = Util::ClampFinite(settings.RaysSkyColorAmount, defaults.RaysSkyColorAmount, 0.0f, 10.0f);
	settings.RaysQuality = std::clamp(settings.RaysQuality, 0, SunRaysQualityCount - 1);
	settings.SunRaysShape = std::clamp(settings.SunRaysShape, 0, SunRaysShapeCount - 1);
	settings.MoonRaysShape = std::clamp(settings.MoonRaysShape, 0, SunRaysShapeCount - 1);
	// Custom sizes are stored in texels, in whole 32/32/10 texel steps as the sliders offer them: the volume's passes run in groups of
	// 32x32, so other sizes would leave texels unwritten
	for (auto* setting : { &settings.ExteriorCustomSize, &settings.InteriorCustomSize }) {
		auto size = setting->Get();
		size.Width = std::clamp(size.Width, 32, 640) / 32 * 32;
		size.Height = std::clamp(size.Height, 32, 640) / 32 * 32;
		size.Depth = std::clamp(size.Depth, 10, 640) / 10 * 10;
		*setting = size;
	}
}

void VolumetricLighting::SaveSettings(json& o_json)
{
	o_json = settings;
}

void VolumetricLighting::RestoreDefaultSettings()
{
	settings = {};
}

void VolumetricLighting::DataLoaded()
{
}

void VolumetricLighting::PostPostLoad()
{
	gVolumetricLightingSizeLow = reinterpret_cast<TextureSize*>(REL::RelocationID(527970, 414916).address());
	gVolumetricLightingSizeMedium = reinterpret_cast<TextureSize*>(REL::RelocationID(527973, 414919).address());
	gVolumetricLightingSizeHigh = reinterpret_cast<TextureSize*>(REL::RelocationID(527976, 414922).address());
	defaultSizeHigh = *gVolumetricLightingSizeHigh;
}

VolumetricLighting::TextureSize VolumetricLighting::VolumeSizeFor(const int32_t a_quality, const TextureSize& a_custom) const
{
	// The presets are the engine's.
	switch (static_cast<Quality>(a_quality)) {
	case Quality::Low:
		return *gVolumetricLightingSizeLow;
	case Quality::Medium:
		return *gVolumetricLightingSizeMedium;
	case Quality::Custom:
		return a_custom;
	default:
		return defaultSizeHigh;
	}
}

bool VolumetricLighting::NativeEnabled(bool a_interior, bool a_cellHasSun) const
{
	ThreadSide::ExpectGame("Volumetric Lighting's native on/off");
	return a_interior ? settings.InteriorEnabled.Adopted() && InteriorSun::IsInteriorWithSun(true, a_cellHasSun) : settings.ExteriorEnabled.Adopted();
}

VolumetricLighting::GodRayBufferData VolumetricLighting::GetCommonBufferData() const
{
	const auto* block = Snapshot::CurrentBlock<ORGVolumetricLighting::Block>();
	return block ? GodRayBufferData{ block->godRay[0], block->godRay[1] } : GodRayBufferData{};
}

RE::BSVolumetricLightingRenderData& VolumetricLighting::GetRenderData()
{
	static auto& renderData = *reinterpret_cast<RE::BSVolumetricLightingRenderData*>(
		REL::RelocationID(527719, 414629).address() - offsetof(RE::BSVolumetricLightingRenderData, color));
	return renderData;
}

bool VolumetricLighting::ClaimEffects11Intensity()
{
	if (!loaded)
		return true;

	effects11DroveIntensity = static_cast<GodRayPriority>(settings.Effects11Priority.Adopted()) != GodRayPriority::CommunityShaders;
	return effects11DroveIntensity;
}

void VolumetricLighting::ApplyGodRaySettings()
{
	const bool effects11Claimed = std::exchange(effects11DroveIntensity, false);
	const auto priority = static_cast<GodRayPriority>(settings.Effects11Priority.Adopted());
	const auto* tes = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton());
	const bool inInterior = tes && tes->interiorCell;

	const float strength = inInterior ? settings.InteriorStrength.Adopted() : settings.ExteriorStrength.Adopted();
	const float sunFocus = inInterior ? settings.InteriorSunFocus.Adopted() : settings.ExteriorSunFocus.Adopted();
	const float shaftDefinition = inInterior ? settings.InteriorShaftDefinition.Adopted() : settings.ExteriorShaftDefinition.Adopted();

	auto& renderData = GetRenderData();

	godRayBufferData.GodRayGain = 0.0f;
	godRayBufferData.GodRayExponent = std::exp2(std::lerp(MinGodRayLobeExponentLog2, MaxGodRayLobeExponentLog2, (shaftDefinition + 1.0f) * 0.5f));

	// Under GodRayPriority::Effects11 the slider still applies whenever the preset is switched
	// off, since nothing claimed the intensity that tick.
	if (!(effects11Claimed && priority == GodRayPriority::Effects11)) {
		const float uniformStrength = std::lerp(strength, 1.0f, sunFocus);
		renderData.intensity *= uniformStrength;
		if (uniformStrength > 1e-4f)
			godRayBufferData.GodRayGain = strength / uniformStrength - 1.0f;
	}

	if (shaftDefinition != 0.0f) {
		const float target = shaftDefinition > 0.0f ? MaxForwardScattering : 0.0f;
		const float biased = std::lerp(renderData.phaseFunction.scattering, target, std::abs(shaftDefinition));
		renderData.phaseFunction.scattering = std::clamp(biased, -ScatteringLimit, ScatteringLimit);
	}
}

namespace
{
	constexpr size_t RenderDataFloatCount = sizeof(RE::BSVolumetricLightingRenderData) / sizeof(float);
	static_assert(RenderDataFloatCount * sizeof(float) == sizeof(RE::BSVolumetricLightingRenderData));

	constexpr float MeanDensityFactor = 0.5f;
	constexpr float MaxTransitionCorrection = 8.0f;

	void AccumulateRenderData(RE::BSVolumetricLightingRenderData& a_target, const RE::BSVolumetricLightingRenderData& a_source, float a_weight)
	{
		const auto source = reinterpret_cast<const float*>(&a_source);
		const auto target = reinterpret_cast<float*>(&a_target);
		for (size_t i = 0; i < RenderDataFloatCount; ++i)
			target[i] += source[i] * a_weight;
	}

	struct WeatherTimeBlend
	{
		RE::TESWeather::ColorTime first = RE::TESWeather::ColorTime::kDay;
		RE::TESWeather::ColorTime second = RE::TESWeather::ColorTime::kDay;
		float firstWeight = 1.0f;
	};

	WeatherTimeBlend GetWeatherTimeBlend(RE::Sky* a_sky)
	{
		WeatherTimeBlend result;
		RE::Sky::COLOR_BLEND blend{};
		a_sky->FillColorBlend(blend, a_sky->currentWeather, a_sky->currentWeatherPct, result.first, result.second);
		result.firstWeight = std::clamp(blend.blend[0] + blend.blend[2], 0.0f, 1.0f);
		return result;
	}

	RE::BSVolumetricLightingRenderData GetDefaultRenderData()
	{
		static const auto intensity = RE::GetINISetting("fVolumetricLightingIntensity:Display");
		static const auto customColorContribution = RE::GetINISetting("fVolumetricLightingCustomColorContribution:Display");
		static const auto densityContribution = RE::GetINISetting("fVolumetricLightingDensityContribution:Display");
		static const auto densityScale = RE::GetINISetting("fVolumetricLightingDensityScale:Display");
		static const auto windSpeedScale = RE::GetINISetting("fVolumetricLightingWindSpeedScale:Display");
		static const auto windFallingSpeed = RE::GetINISetting("fVolumetricLightingWindFallingSpeed:Display");
		static const auto phaseContribution = RE::GetINISetting("fVolumetricLightingPhaseContribution:Display");
		static const auto phaseScattering = RE::GetINISetting("fVolumetricLightingPhaseScattering:Display");
		static const auto rangeFactor = RE::GetINISetting("fVolumetricLightingRangeFactor:Display");

		auto value = [](const RE::Setting* setting) { return setting ? setting->GetFloat() : 0.0f; };
		return {
			value(intensity),
			{ value(customColorContribution) },
			{ 1.0f, 1.0f, 1.0f },
			{ value(densityContribution), value(densityScale), value(windSpeedScale), value(windFallingSpeed) },
			{ value(phaseContribution), value(phaseScattering) },
			{ value(rangeFactor) }
		};
	}

	RE::BSVolumetricLightingRenderData GetWeatherVolumetricLighting(const RE::TESWeather* a_weather, const WeatherTimeBlend& a_time, bool a_night)
	{
		auto record = [a_weather](RE::TESWeather::ColorTime a_colorTime) {
			const auto form = a_weather ? a_weather->volumetricLighting[a_colorTime] : nullptr;
			return form ? static_cast<const RE::BSVolumetricLightingRenderData&>(*form) : GetDefaultRenderData();
		};

		if (a_night)
			return record(RE::TESWeather::ColorTime::kNight);

		RE::BSVolumetricLightingRenderData result{};
		AccumulateRenderData(result, record(a_time.first), a_time.firstWeight);
		if (a_time.firstWeight < 1.0f)
			AccumulateRenderData(result, record(a_time.second), 1.0f - a_time.firstWeight);
		return result;
	}

	RE::NiColor GetWeatherSunlight(RE::Sky* a_sky, const RE::TESWeather* a_weather, const WeatherTimeBlend& a_time, bool a_night)
	{
		RE::NiColor result{};
		if (!a_weather)
			return result;

		constexpr auto sunlight = RE::TESWeather::ColorTypes::kSunlight;
		RE::Sky::COLOR_BLEND blend{};
		if (a_night) {
			blend.RGBVal[0] = a_weather->colorData[sunlight][RE::TESWeather::ColorTime::kNight];
			blend.blend[0] = 1.0f;
		} else {
			blend.RGBVal[0] = a_weather->colorData[sunlight][a_time.first];
			blend.RGBVal[1] = a_weather->colorData[sunlight][a_time.second];
			blend.blend[0] = a_time.firstWeight;
			blend.blend[1] = 1.0f - a_time.firstWeight;
		}
		a_sky->SetColor(result, &blend, 0.0f);
		return result;
	}

	float GetVolumetricBrightness(const RE::BSVolumetricLightingRenderData& a_data, const RE::NiColor& a_sunlight, float a_intensityScale)
	{
		const float customContribution = std::clamp(a_data.customColor.contribution, 0.0f, 1.0f);
		const RE::NiColor color = a_sunlight + (a_data.color - a_sunlight) * customContribution;
		const float colorMean = std::max((color.red + color.green + color.blue) / 3.0f, 0.0f);

		const float scattering = std::clamp(a_data.phaseFunction.scattering, -0.999f, 0.999f);
		const float meanPhase = std::abs(scattering) > 1e-3f ?
		                            (1.0f - scattering * scattering) / (8.0f * RE::NI_PI * scattering) * std::log((1.0f + scattering) / (1.0f - scattering)) :
		                            1.0f / (4.0f * RE::NI_PI);
		const float phase = std::max(std::lerp(1.0f, meanPhase, a_data.phaseFunction.contribution), 0.0f);
		const float density = std::max(std::lerp(1.0f, MeanDensityFactor, a_data.density.contribution), 0.0f);

		return std::max(a_data.intensity * a_intensityScale, 0.0f) * phase * density * colorMean;
	}
}

void VolumetricLighting::BeginSkyUpdate()
{
	auto& renderData = GetRenderData();
	if (hasWrittenRenderData && std::memcmp(&renderData, &writtenRenderData, sizeof(renderData)) == 0)
		renderData = engineRenderData;
	else
		engineRenderData = renderData;
}

void VolumetricLighting::DetectNightRenderData()
{
	nightRenderData = std::memcmp(&GetRenderData(), &engineRenderData, sizeof(RE::BSVolumetricLightingRenderData)) != 0;
}

void VolumetricLighting::FinishSkyUpdate(RE::Sky* a_sky)
{
	auto& renderData = GetRenderData();

	const float weatherPct = a_sky ? a_sky->currentWeatherPct : 1.0f;
	if (a_sky && a_sky->mode.get() == RE::Sky::Mode::kFull && a_sky->currentClimate && a_sky->currentWeather && a_sky->lastWeather &&
		weatherPct > 0.0f && weatherPct < 1.0f) {
		const bool nightVolumetricLighting = nightRenderData;
		const bool nightSunlight = globals::features::skySync.GetLightNightWeight() >= 1.0f;
		const auto time = GetWeatherTimeBlend(a_sky);

		float intensityLast = 1.0f;
		float intensityCurrent = 1.0f;
		if (globals::features::effects11.loaded)
			globals::features::effects11.GetGameVolumetricRaysIntensityEndpoints(intensityLast, intensityCurrent);

		const auto lastData = GetWeatherVolumetricLighting(a_sky->lastWeather, time, nightVolumetricLighting);
		const auto currentData = GetWeatherVolumetricLighting(a_sky->currentWeather, time, nightVolumetricLighting);
		const auto lastSunlight = GetWeatherSunlight(a_sky, a_sky->lastWeather, time, nightSunlight);
		const auto currentSunlight = GetWeatherSunlight(a_sky, a_sky->currentWeather, time, nightSunlight);

		const float volumetricPct = nightVolumetricLighting ? weatherPct : WeatherTransition::GetRawPct();
		RE::BSVolumetricLightingRenderData blendedData{};
		AccumulateRenderData(blendedData, lastData, 1.0f - volumetricPct);
		AccumulateRenderData(blendedData, currentData, volumetricPct);
		const RE::NiColor blendedSunlight = lastSunlight * (1.0f - weatherPct) + currentSunlight * weatherPct;

		const float blendedBrightness = GetVolumetricBrightness(blendedData, blendedSunlight, std::lerp(intensityLast, intensityCurrent, weatherPct));
		if (blendedBrightness > 1e-6f) {
			const float lastBrightness = GetVolumetricBrightness(lastData, lastSunlight, intensityLast);
			const float currentBrightness = GetVolumetricBrightness(currentData, currentSunlight, intensityCurrent);
			const float targetBrightness = std::lerp(lastBrightness, currentBrightness, weatherPct);
			renderData.intensity *= std::clamp(targetBrightness / blendedBrightness, 0.0f, MaxTransitionCorrection);
		}
	}

	writtenRenderData = renderData;
	hasWrittenRenderData = true;
}

#undef I18N_KEY_PREFIX
