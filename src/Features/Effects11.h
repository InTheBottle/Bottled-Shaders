#pragma once

#include "Effects11/SceneHandoff.h"
#include "Effects11/SettingManager.h"
#include "Snapshot/FrameSnapshot.h"
#include "Utils/Setting.h"

#include <array>
#include <cstdint>
#include <memory>
#include <source_location>

// C4324: the aligned PerFrame cache member pads the struct
#pragma warning(push)
#pragma warning(disable: 4324)

struct Effects11 : Feature
{
public:
	Effects11();

	virtual inline std::string GetName() override { return "Effects11"; }
	virtual inline std::string GetShortName() override { return "Effects11"; }
	virtual inline std::string GetDisplayName() override { return "Effects 11"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kPostProcessing; }
	virtual inline std::string_view GetShaderDefineName() override { return "EFFECTS11"; }
	bool HasShaderDefine(RE::BSShader::Type) override;

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.effects11.description", "Effects 11 loads ENBSeries-compatible FX post-processing. Install multiple presets under Data/SKSE/Plugins/CommunityShaders/Effects11/Presets/<Name>/ (each with enbseries.ini + enbseries/), use a classic root/Data enbseries install as Legacy, or ship effects11/ inside a unified Presets pack. Hotswap does not modify root files."),
			{ T("feature.effects11.key_feature_1", "ENBSeries-compatible FX support"),
				T("feature.effects11.key_feature_2", "Multi-preset library with in-game hotswap"),
				T("feature.effects11.key_feature_3", "Legacy root/Data enbseries support"),
				T("feature.effects11.key_feature_4", "Advanced post-processing pipeline"),
				T("feature.effects11.key_feature_5", "Dynamic UI variable system") }
		};
	}

	struct alignas(16) PerFrame
	{
		uint Enable;
		float ColorPow;
		float LightSpriteIntensity;
		float FireIntensity;

		float FireCurve;
		float PBRColorPow;
		float pad0[2];

		float CloudsCurve;
		float CloudsDesaturation;
		float CloudsEdgeIntensity;
		float CloudsEdgeMoonMultiplier;

		uint UseProceduralGradientWeights;
		float ProceduralGradientWeightCurve;
		float LightSpriteCurve;
		uint EnableParticle;

		float ParticleIntensity;
		float ParticleLightingInfluence;
		float ParticleAmbientInfluence;
		float ParticlePointLightingInfluence;

		uint EnableVolumetricRays;
		float VolumetricRaysIntensity;
		float VolumetricRaysDensity;
		float VolumetricRaysSkyColorAmount;

		float VolumetricRaysDesaturation;
		float3 VolumetricRaysColorFilter;

		uint EnableWater;
		float WaterWavesAmplitude;
		float WaterMuddiness;
		float WaterSunLightingMultiplier;

		float WaterSunSpecularMultiplier;
		float WaterFresnelMin;
		float WaterFresnelMax;
		float WaterFresnelMultiplier;

		float WaterReflectionAmount;
		float WaterPad0;
		float WaterPad1;
		float WaterPad2;

		uint EnableCloudsScattering;
		float SkyScatteringIntensity;
		float SkyScatteringShadowAmount;
		float SkyScatteringAmount;

		float3 SkyScatteringColor;
		float SkyScatteringDustDarkening;

		float3 SkyScatteringDustTint;
		float SkyScatteringDustVolume;

		float3 SkyScatteringSunDirection;
		float SkyScatteringSunVisibility;

		float SkyScatteringHorizonRange;
		float SkyScatteringAtmosphereThickness;
		float SkyScatteringAirGlowIntensity;
		float SkyScatteringAirGlowRange;

		float SkyScatteringSunGlowIntensity;
		float SkyScatteringSunGlowRange;
		float SkyScatteringMoonGlowAmount;
		float SkyScatteringMoonGlowRange;

		float SkyScatteringSunIntensity;
		float CloudsLightingSunIntensity;
		float CloudsLightingMoonIntensity;
		uint EnableCloudsLightingFromMoon;

		uint CalculateCloudsEdgeFromScattering;
		float CloudsLightingDesaturation;
		float CloudsLightingForwardScattering;
		float CloudsLightingDensity;

		float3 CloudsColorFilter;
		float CloudsIntensity;

		float CloudsVertexAlphaBoost;
		float CloudsEdgeClamp;
		float CloudsEdgeFadePower;
		float SunBillboardTan;

		float MasserBillboardTan;
		float SecundaBillboardTan;
		float SkyScaleMultiplier = 1.0f;
		float SkyScatteringPad1;

		float3 VolumetricFogColorFilter;
		float VolumetricFogIntensity;

		float VolumetricFogCurve;
		float VolumetricFogOpacity;
		float VolumetricFogShadowAmount;
		uint VolumetricFogEnableLighting;

		float3 VolumetricRaysSkyColor;
		uint VolumetricFogEnableShadows;

		float StarsCurve;
		float StarsIntensity;
		float MoonCurve;
		uint EnableAnimatedStars;

		float StarsAnimationTime;
		float StarsAnimationDensity;
		float StarsAnimationIntensity;
		uint FixBlackCrush;

		uint VolumetricRaysSampleCount;
		uint GameVolumetricRaysDisableDithering;
		float2 GameVolumetricRaysPad0;

		float3 GameVolumetricRaysSunColor;
		float GameVolumetricRaysCustomContribution;

		float3 GameVolumetricRaysCustomColor;
		float GameVolumetricRaysPad1;
	};
	static_assert(sizeof(PerFrame) % 16 == 0);
	static_assert(offsetof(PerFrame, StarsCurve) % 16 == 0);
	static_assert(offsetof(PerFrame, VolumetricFogColorFilter) % 16 == 0);
	static_assert(offsetof(PerFrame, VolumetricRaysSkyColor) % 16 == 0);
	static_assert(offsetof(PerFrame, VolumetricRaysSampleCount) % 16 == 0);
	static_assert(offsetof(PerFrame, GameVolumetricRaysSunColor) % 16 == 0);
	static_assert(offsetof(PerFrame, GameVolumetricRaysCustomColor) % 16 == 0);
	static_assert(offsetof(PerFrame, EnableCloudsScattering) % 16 == 0);
	static_assert(offsetof(PerFrame, SkyScatteringColor) % 16 == 0);
	static_assert(offsetof(PerFrame, SkyScatteringDustTint) % 16 == 0);
	static_assert(offsetof(PerFrame, SkyScatteringSunDirection) % 16 == 0);
	static_assert(offsetof(PerFrame, SkyScatteringSunIntensity) % 16 == 0);
	static_assert(offsetof(PerFrame, CloudsColorFilter) % 16 == 0);
	static_assert(offsetof(PerFrame, MasserBillboardTan) % 16 == 0);

	struct Settings
	{
		bool IgnorePresetParticles = true;
		float PBRColorPowStrength = 0.0f;
	} settings;

	bool enableEffect = false;

	/** @brief Whether the active preset hands this feature back to CS through its manifest sceneControl. */
	bool IsHandedOff(E11Handoff::Feature feature) const { return handedOff[static_cast<size_t>(feature)]; }
	/** @brief Sets the runtime handoff flag; UnifiedPresetCatalog owns persisting it to the manifest. */
	void SetHandedOff(E11Handoff::Feature feature, bool value) { handedOff[static_cast<size_t>(feature)] = value; }
	/** @brief Whether Effects 11 drives a feature it can hand to CS. */
	bool OwnsFeature(E11Handoff::Feature feature) const { return loaded && enableEffect && !IsHandedOff(feature); }

	/** @brief Sun color after the preset's sun desaturation and filter, normalized to a peak of 1; tints the sky scattering. */
	float3 scatteringSunColor = { 1.0f, 1.0f, 1.0f };
	float3 scatteringSunDirection = { 0.0f, 0.0f, 1.0f };
	float3 ungradedSunlight = { 0.0f, 0.0f, 0.0f };
	float3 gradedSunlight = { 0.0f, 0.0f, 0.0f };
	bool sunlightGraded = false;
	float3 volumetricSunColor = { 0.0f, 0.0f, 0.0f };

	bool gameVolumetricRaysIntensityApplied = false;
	float gameVolumetricRaysIntensityLast = 1.0f;
	float gameVolumetricRaysIntensityCurrent = 1.0f;

	/**
	* @brief What the render graph's declarations follow. Not saved.
	* The writers below raise them: Effects11's SettingManager and shader cache clears.
	*/
	static constexpr std::uint32_t kVolumetricRaysBit = 1u;
	static constexpr std::uint32_t kSunRaysBit = 2u;
	static constexpr std::uint32_t kMoonRaysBit = 4u;
	CS::Setting<std::uint32_t> raysToggles = 0;        // EnableVolumetricRays, EnableSunRays and EnableMoonRays, a bit each
	CS::Setting<std::uint32_t> shaderCacheClears = 0;  // ClearShaderCache calls: the rays' programs are built again

	/**
	* @brief Any thread, with SettingManager's lock released. A setting changed, so the rays' toggles may have. Sets raysToggles. The FX
	* chain needs no call: the ORG FX runtime observes what it is planned from.
	*/
	void NoteSettingsWrite();

	PerFrame GetCommonBufferData();
	void UpdateSkyScattering(PerFrame& a_data);

	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	virtual void Load() override;
	/** @brief Registers the capture. */
	virtual void PostPostLoad() override;

	/** @brief What the effects read of the game, captured once per game update. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::Effects11;

		// The sky.
		bool hasSky = false;
		std::uint32_t skyMode = 0;  // RE::Sky::Mode
		bool skyHidden = false;     // kHideSky
		float weatherPct = 0.0f;
		float gameHour = 12.0f;
		std::uint32_t currentWeather = 0;  // local form ids after Location Weather: what UpdateCommonData feeds the effects
		std::uint32_t previousWeather = 0;
		float3 horizonColor{ 0, 0, 0 };

		// The sun: present at all, its nodes in place, its disc's visibility and blend, and where it is.
		bool hasSun = false;
		bool sunPlaced = false;          // the sun's and the sky's roots exist
		float sunVisibility = 0.0f;      // Util::GetSunVisibility
		bool sunBlendValid = false;      // the disc has a sky shader property
		float4 sunBlend{ 0, 0, 0, 0 };   // its blend colour, alpha in w
		float3 sunDirection{ 0, 0, 0 };  // Sky Sync's celestial direction
		float3 sunOffset{ 0, 0, 0 };     // the sun root's offset from the sky root
		bool hasSunLight = false;
		float3 sunLightColor{ 0, 0, 0 };  // the sun light's diffuse

		// The moon Sky Sync lights from (its Caster value; Zenith for none), its light colour and direction.
		std::uint32_t moonCaster = 0;
		float4 moonColor{ 0, 0, 0, 0 };
		float3 moonDirection{ 0, 0, 0 };

		// The sky bodies' billboard half-angle tangents from the sky root; the sun falls back to the vanilla billboard's.
		float sunBillboardTan = 425.0f / 400.0f;
		float masserBillboardTan = 0.0f;
		float secundaBillboardTan = 0.0f;

		bool underwater = false;
		bool partlyUnderwater = false;

		float worldFOV = 0.0f;  // the drawn world FOV in degrees, fovOffset included (Util::GetWorldFOVDegrees)
		RE::ImageSpaceData imageSpace{};           // the ImageSpace manager's data as it is (no base override)
		bool multipleLuminanceReferences = false;  // bUseMultipleLuminanceReferences:Display
		float reinhardWhiteScale = 1.0f;           // fReinhardWhiteScale:Display

		bool operator==(const Block& a_other) const
		{
			return hasSky == a_other.hasSky && skyMode == a_other.skyMode && skyHidden == a_other.skyHidden && weatherPct == a_other.weatherPct &&
			       gameHour == a_other.gameHour && currentWeather == a_other.currentWeather && previousWeather == a_other.previousWeather &&
			       horizonColor == a_other.horizonColor && hasSun == a_other.hasSun && sunPlaced == a_other.sunPlaced &&
			       sunVisibility == a_other.sunVisibility && sunBlendValid == a_other.sunBlendValid && sunBlend == a_other.sunBlend &&
			       sunDirection == a_other.sunDirection && sunOffset == a_other.sunOffset && hasSunLight == a_other.hasSunLight && sunLightColor == a_other.sunLightColor &&
			       underwater == a_other.underwater && partlyUnderwater == a_other.partlyUnderwater && moonCaster == a_other.moonCaster &&
			       moonColor == a_other.moonColor && moonDirection == a_other.moonDirection && sunBillboardTan == a_other.sunBillboardTan &&
			       masserBillboardTan == a_other.masserBillboardTan && secundaBillboardTan == a_other.secundaBillboardTan && worldFOV == a_other.worldFOV &&
			       std::memcmp(&imageSpace, &a_other.imageSpace, sizeof(imageSpace)) == 0 &&
			       multipleLuminanceReferences == a_other.multipleLuminanceReferences && reinhardWhiteScale == a_other.reinhardWhiteScale;
		}
	};

	/** @brief Fills the block. Game thread. */
	static void Capture(Snapshot::Builder& a_builder);

	/** @brief The adopted snapshot's block, or a default one (no sky) before the first. */
	static const Block& FrameBlock(std::source_location a_where = std::source_location::current());
	/**
	 * @brief The block for game-side code: the game update's own snapshot (Snapshot::Building) on the game side of a running split,
	 * else the adopted one (FrameBlock). The sky colour grade runs in the sky's update on the game thread.
	 */
	static const Block& GameSideBlock(std::source_location a_where = std::source_location::current());
	/**
	 * @brief State::Setup, before the render graph's engine setup and every feature's SetupResources: loads the active preset and
	 * settles presetActive. CS's common defines read it (EFFECTS11, and Linear Lighting drops ENABLE_LL while a preset is
	 * active), and programs that resolve their defines at setup keep them until a shader cache clear, so it is settled first.
	 */
	void SetupPreset();
	virtual void SetupResources() override;
	virtual void Reset() override;
	virtual void ClearShaderCache() override;

	/** @brief Switches between Effects 11 and the pipeline that ran before it; bound to the Effects 11 toggle hotkey. */
	void ToggleEnabled();
	/** @brief Writes the "UseEffect" GLOBAL setting; go through PostProcessingMode::Set to keep the pipelines exclusive. */
	void SetUseEffect(bool enabled);
	/** @brief UseEffect is on in enbseries.ini; does not require a compiled preset. */
	bool IsUseEffectEnabled() const;
	/** @brief UseEffect on and a compiled preset is ready (Effects 11 actually drives the frame). */
	bool IsPresetEnabled() const;
	bool IsActive() const { return presetActive; }

	/** @brief Has the graph draw the volumetric rays this frame, when they are on and the sun is up. */
	void DrawVolumetricRays();

	/** @brief Has the graph draw the ENB [RAYS] screen-space shafts from the sun, or from a moon at night, additively onto the main target. */
	void DrawSunRays();

	/** @brief Mirrors SunRaysData in SunRaysPS.hlsl: one sun ray pass's constants. */
	struct SunRaysData
	{
		float2 lightUV;
		float2 uvScale;
		float2 uvMax;
		float blurFactor;
		uint32_t stepCount;
		float3 lightDirection;
		float lightBillboardTan;
		float3 raysColor;
		float maskBrightness;
		float maskExponent;
		uint32_t weightedSteps;
		uint32_t useNoise;
		float invScreenWidth;
	};
	static_assert(sizeof(SunRaysData) == 80);

	void OnSkyUpdateColors(RE::Sky* a_sky);
	/** @brief Records the sunlight the game volumetric lighting should use: ungraded, but with the dims applied after grading. Runs after Sky Sync's dim. */
	void FinishSkyUpdateColors(RE::Sky* a_sky);
	/**
	 * @brief The [GAMEVOLUMETRICRAYS] Intensity of the last and current weather, if this tick multiplied it into the game volumetric lighting.
	 * @return False when Effects 11 left the intensity alone this tick.
	 */
	bool GetGameVolumetricRaysIntensityEndpoints(float& a_last, float& a_current) const;
	void OverrideWeather(RE::Sky* a_sky);
	void CheckCommonData();

	/**
	 * @brief For its lifetime, Effects11's settings read on native's game side (the Sky::Update hooks, while the render thread
	 * renders) blend by the time of day and weather of the snapshot the game side last built, as guest's game side does. The
	 * render side keeps the factors of the snapshot it renders. Does nothing anywhere else.
	 */
	class GameSideFactors
	{
	public:
		GameSideFactors();
		GameSideFactors(const GameSideFactors&) = delete;
		GameSideFactors& operator=(const GameSideFactors&) = delete;

	private:
		std::optional<SettingManager::ScopedFactors> scope;
	};
	void OverridePointLightColor(float3& a_color);

	struct DirectionalAmbientColors
	{
		RE::NiColor directionalAmbientColors[3][2];
	};
	void OverrideAmbientLighting(DirectionalAmbientColors& DirectionalAmbientColors);
	/**
	 * @brief During a transition between weathers with different presets, rescales the graded ambient cube towards
	 * the blend of each weather graded by its own preset values.
	 * @param a_sky The sky whose directional ambient cube a_graded was graded from.
	 * @param a_graded Ambient colours already graded at the blended preset values; corrected in place.
	 */
	void BlendGradedAmbient(RE::Sky* a_sky, DirectionalAmbientColors& a_graded);

	/**
	 * @brief Whether Effects11 wants to replace the vanilla tonemap this frame.
	 *
	 * Queried by State::GetTonemapOwner() to arbitrate against Post Processing. Does not
	 * render anything; refreshes per-frame common data as a side effect.
	 */
	bool WantsTonemapOwnership();

	/**
	 * @brief Whether the ORG FX runtime ran the ENB effect chain in place of the vanilla tonemap pass this frame.
	 * @return False means the caller must draw the vanilla pass.
	 */
	bool RenderTonemap();

	/** @brief True when the effect chain replaced ISHDR for the frame being presented, leaving an SDR scene for HDR Display to expand. */
	bool ReplacedTonemapperThisFrame() const;

	/** @brief True when the effect chain wrote the last tonemapped image, which freeze-frame menus keep showing. */
	bool TonemappedLastImage() const { return tonemappedLastImage; }
	/** @brief Called as each tonemap pass starts, before its owner is known. */
	void ClearTonemappedImage() { tonemappedLastImage = false; }

private:
	/**
	 * @brief Grades the weather colours in place with the current preset values.
	 * @return The sun scattering tint (scatteringSunColor unchanged when the effect is off).
	 */
	float3 GradeSkyColors(std::span<RE::NiColor, RE::TESWeather::ColorTypes::kTotal> a_colors) const;
	/** @brief Per-weather counterpart of BlendGradedAmbient for the sky colours graded by GradeSkyColors. */
	void BlendGradedWeathers(RE::Sky* a_sky, std::span<RE::NiColor, RE::TESWeather::ColorTypes::kTotal> a_graded) const;
	/** @brief Matches presetActive to IsPresetEnabled(), reloading the shader cache on a change when a_reloadShaders is set. */
	void SyncPresetActive(bool a_reloadShaders);
	bool presetActive = false;
	bool resourcesReady = false;

	bool tonemappedLastImage = false;
	uint tonemapReplacedFrame = UINT32_MAX;  ///< frameCount when the effect chain last wrote the tonemap output
	std::array<bool, static_cast<size_t>(E11Handoff::Feature::Count)> handedOff{};

	/** @brief The game side's factors (GameSideFactors), for Snapshot::Building()'s id. Game side. */
	std::uint64_t gameFactorsSnapshot = 0;
	SettingManager::Factors gameFactors;
	/** @brief gameFactors for the newest built snapshot, or null off native's game side. */
	const SettingManager::Factors* GameFactors();

	/** @brief Point light settings, resolved once per frame in CheckCommonData since OverridePointLightColor runs per light. */
	struct PointLightingParams
	{
		float curve = 1.0f;
		float desaturation = 0.0f;
		float intensity = 1.0f;
	} pointLighting;

	// The feature buffer is rebuilt several times per frame, so GetCommonBufferData's lookups are replayed from here
	PerFrame perFrameCache{};
	Util::FrameChecker perFrameCacheChecker;
};

#pragma warning(pop)
