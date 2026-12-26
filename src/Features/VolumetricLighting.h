#pragma once

#include "RE/B/BSVolumetricLightingRenderData.h"
#include "Snapshot/FrameSnapshot.h"
#include "Utils/Setting.h"

/** @brief Adds configurable volumetric lighting with god rays and atmospheric scattering effects. */
struct VolumetricLighting : Feature
{
public:
	/** @brief Dimensions for the volumetric lighting 3D texture. */
	struct TextureSize
	{
		int32_t Width = 320;
		int32_t Height = 192;
		int32_t Depth = 90;
		friend bool operator==(const TextureSize&, const TextureSize&) = default;
	};

	/** @brief The volume's size and the engine's VL on/off follow these, so they are CS::Setting. */
	struct Settings
	{
		CS::Setting<bool> ExteriorEnabled = true;
		CS::Setting<int32_t> ExteriorQuality = 2;
		CS::Setting<TextureSize> ExteriorCustomSize;
		CS::Setting<bool> InteriorEnabled = true;
		CS::Setting<int32_t> InteriorQuality = 2;
		CS::Setting<TextureSize> InteriorCustomSize;
		CS::Setting<float> ExteriorStrength = 1.0f;
		CS::Setting<float> ExteriorSunFocus = 1.0f;
		CS::Setting<float> ExteriorShaftDefinition = 0.0f;
		CS::Setting<float> InteriorStrength = 1.0f;
		CS::Setting<float> InteriorSunFocus = 1.0f;
		CS::Setting<float> InteriorShaftDefinition = 0.0f;
		CS::Setting<int32_t> Effects11Priority = 0;
		bool SunRays = false;
		bool MoonRays = false;
		float SunRaysIntensity = 1.0f;
		float MoonRaysIntensity = 1.0f;
		float RaysSkyColorAmount = 0.0f;
		int32_t RaysQuality = 0;
		int32_t SunRaysShape = 0;
		int32_t MoonRaysShape = 0;
		bool RaysLinearColor = false;
	};

	/** @brief Binds the settings to their frame variables. The global is the only instance. */
	VolumetricLighting();

	Settings settings;

	struct GodRayBufferData
	{
		float GodRayGain = 0.0f;
		float GodRayExponent = 1.0f;
		float pad0[2]{};
	};
	static_assert(sizeof(GodRayBufferData) == 16);

	/** @brief This frame's god ray constants. Render thread. */
	GodRayBufferData GetCommonBufferData() const;

	/** @brief The god ray gain and exponent of this game update. Game thread. */
	std::array<float, 2> GetGameGodRay() const { return { godRayBufferData.GodRayGain, godRayBufferData.GodRayExponent }; }

	virtual inline std::string GetName() override { return "Volumetric Lighting"; }
	virtual std::string GetDisplayName() override { return T("feature.volumetric_lighting.name", "Volumetric Lighting"); }
	/** @brief Returns the short identifier used for file paths and logging. */
	virtual inline std::string GetShortName() override { return "VolumetricLighting"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }

	/** @brief Returns a summary description and list of key features for the UI. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.volumetric_lighting.description", "Volumetric Lighting creates realistic light scattering effects through fog, dust, and atmospheric particles.\nThis adds dramatic god rays and atmospheric depth to both interior and exterior environments."),
			{ T("feature.volumetric_lighting.key_feature_1", "Realistic light scattering"),
				T("feature.volumetric_lighting.key_feature_2", "God rays and atmospheric effects"),
				T("feature.volumetric_lighting.key_feature_3", "Separate interior/exterior settings"),
				T("feature.volumetric_lighting.key_feature_4", "Configurable quality levels"),
				T("feature.volumetric_lighting.key_feature_5", "Enhanced atmospheric immersion") } };
	};

	virtual void SaveSettings(json&) override;
	virtual void LoadSettings(json&) override;
	virtual void RestoreDefaultSettings() override;
	/** @brief Draws the ImGui settings panel for volumetric lighting configuration. */
	virtual void DrawSettings() override;
	/** @brief Handles post-data-load initialization. */
	virtual void DataLoaded() override;
	/** @brief Resolves the addresses of the engine's volume sizes. */
	virtual void PostPostLoad() override;
	virtual bool IsCore() const override { return true; };

	/** @brief The blurs' WINDOW define, which ties their shaders to the group counts they are dispatched with. */
	static constexpr int32_t BlurWindow = 14;

	/** @brief The volume's size for a quality (the engine's preset, or a_custom for Custom), in texels. */
	TextureSize VolumeSizeFor(int32_t a_quality, const TextureSize& a_custom) const;

	/**
	 * @brief Whether volumetric lighting runs at a location, from the adopted settings. It takes the place of the engine's VL switch,
	 * which CS never writes. a_interior and a_cellHasSun are the capture's. Game thread.
	 */
	bool NativeEnabled(bool a_interior, bool a_cellHasSun) const;

	/**
	 * @brief Returns the engine's volumetric lighting render data for the current weather and time of day.
	 *
	 * The engine rewrites this from the weathers' BGSVolumetricLighting records in Sky::UpdateWeather, but only
	 * under a full sky with a climate. BeginSkyUpdate restores it elsewhere, so per-tick writes never stack and
	 * never mutate form data.
	 */
	static RE::BSVolumetricLightingRenderData& GetRenderData();
	/** @brief Splits the god ray strength between the interpolated render data and the sun-focused shader lobe. */
	void ApplyGodRaySettings();
	/**
	 * @brief Returns whether Effects 11 should apply its own GAMEVOLUMETRICRAYS intensity this tick.
	 * @note Calling this also records that Effects 11 was active, which suppresses the strength slider
	 *       under GodRayPriority::Effects11. Always true while this feature is unloaded.
	 */
	bool ClaimEffects11Intensity();

	/** @brief Restores the engine's render data when the engine skipped this tick's rewrite, so the per-tick multipliers never stack. Call before any of them. */
	void BeginSkyUpdate();

	void DetectNightRenderData();

	/**
	 * @brief Rescales a weather transition's intensity so the brightness blends between the two weathers instead of overshooting both.
	 * @param a_sky The sky whose weather transition is corrected.
	 * @note Call after every per-tick multiplier. Also records the result, which BeginSkyUpdate compares against.
	 */
	void FinishSkyUpdate(RE::Sky* a_sky);

private:
	static const char* FromUnits(int32_t value, int32_t unitScale);
	void DrawVolumetricLightingSettings(CS::Setting<int32_t>& quality, CS::Setting<TextureSize>& customSize, bool isInterior);
	void DrawGodRaySettings(CS::Setting<float>& strength, CS::Setting<float>& sunFocus, CS::Setting<float>& shaftDefinition, bool isInterior);
	void DrawEffects11PrioritySetting();
	TextureSize& FetchCurrentSizeInUnits(bool interior);

	enum class Quality : uint8_t
	{
		Low,
		Medium,
		High,
		Custom,
		Count
	};

	/** @brief Which source wins when both this feature and an Effects 11 preset set god ray intensity. */
	enum class GodRayPriority : uint8_t
	{
		Effects11,
		CommunityShaders,
		Combined,
		Count
	};

	static constexpr float MaxGodRayStrength = 3.0f;
	// Henyey-Greenstein blows up as g approaches 1, so the bias target and the final value are
	// both kept short of it.
	static constexpr float MaxForwardScattering = 0.9f;
	static constexpr float ScatteringLimit = 0.95f;
	static constexpr float MinGodRayLobeExponentLog2 = 0.0f;
	static constexpr float MaxGodRayLobeExponentLog2 = 7.0f;

	static constexpr int32_t SunRaysQualityCount = 5;
	static constexpr int32_t SunRaysShapeCount = 5;

	bool effects11DroveIntensity = false;
	RE::BSVolumetricLightingRenderData engineRenderData{};
	RE::BSVolumetricLightingRenderData writtenRenderData{};
	bool hasWrittenRenderData = false;
	bool nightRenderData = false;
	GodRayBufferData godRayBufferData;

	TextureSize exteriorSizeInUnits;
	TextureSize interiorSizeInUnits;
	TextureSize defaultSizeHigh;

	TextureSize* gVolumetricLightingSizeHigh = nullptr;
	TextureSize* gVolumetricLightingSizeMedium = nullptr;
	TextureSize* gVolumetricLightingSizeLow = nullptr;
};
