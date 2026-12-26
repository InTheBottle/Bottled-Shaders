#pragma once

#include "Buffer.h"
#include "Features/LightLimitFix.h"
#include "RenderGraph/Frame/Declare.h"
#include "Snapshot/FrameSnapshot.h"
#include "Utils/Setting.h"

struct ExponentialHeightFog : Feature
{
private:
	static constexpr std::string_view MOD_ID = "180146";

public:
	/** @brief Binds the shape settings to their frame variables. The global is the only instance. */
	ExponentialHeightFog();

	virtual inline std::string GetName() override { return "Exponential Height Fog"; }
	virtual std::string GetDisplayName() override { return T("feature.exponential_height_fog.name", "Exponential Height Fog"); }
	virtual inline std::string GetShortName() override { return "ExponentialHeightFog"; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kSkyAndWeather; }

	virtual inline std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.exponential_height_fog.description", "Exponential Height Fog adds a realistic fog effect that increases in density with height, enhancing atmospheric depth and immersion in the game environment."),
			{ T("feature.exponential_height_fog.key_feature_1", "Added exponential height fog effect"),
				T("feature.exponential_height_fog.key_feature_2", "Adapted to vanilla fog settings"),
				T("feature.exponential_height_fog.key_feature_3", "Creates atmospheric depth") } };
	};

	virtual inline std::string_view GetShaderDefineName() override { return "EXP_HEIGHT_FOG"; }
	bool HasShaderDefine(RE::BSShader::Type) override { return true; };

	/** @brief Draws the ImGui settings UI for fog parameters and volumetric fog options. */
	virtual void DrawSettings() override;
	/** @brief Sets up the volumetric fog on the render graph. */
	virtual void SetupResources() override;
	/** @brief Stages the volumetric fog's frame (ORGExponentialHeightFog::Prepass). */
	virtual void Prepass() override;

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void MigrateLegacySettings(json& o_json) override;

	/** @brief The settings block the shaders read (the FeatureData copy). Its layout is fixed. */
	struct alignas(16) GpuSettings
	{
		uint enabled = 0;
		uint useDynamicCubemaps = 1;
		float startDistance = 0.0f;
		float fogHeight = 0.0f;
		float fogHeightFalloff = 0.2f;
		float fogDensity = 0.005f;
		float fogHeight2 = 0.0f;
		float fogHeightFalloff2 = 0.2f;
		float fogDensity2 = 0.0f;
		float directionalInscatteringMultiplier = 1.0f;
		float directionalInscatteringAnisotropy = 0.2f;
		uint useSkyIBL = 1;
		float4 inscatteringTint = { 1.0f, 1.0f, 1.0f, 1.0f };
		float cubemapMipLevel = 8.0f;
		float sunlightAttenuationAmount = 1.0f;
		uint respectVanillaFogFade = 1;
		uint disableVanillaFog = 1;
		float4 fogInscatteringColor = { 0.0f, 0.0f, 0.0f, 1.0f };
		float originalFogColorAmount = 0.0f;
		uint volumetricFogEnabled = 0;
		float volumetricFogStartDistance = 0.0f;
		float volumetricFogNearFadeInDistance = 1000.0f;
		float4 volumetricFogAlbedo = { 1.0f, 1.0f, 1.0f, 1.0f };
		float4 volumetricFogEmissive = { 0.0f, 0.0f, 0.0f, 0.0f };
		float volumetricDirectionalScatteringIntensity = 1.0f;
		float volumetricSkyLightingIntensity = 1.0f;
		float volumetricFogScatteringDistribution = 0.2f;
		float volumetricFogExtinctionScale = 1.0f;
		float volumetricLocalLightScatteringIntensity = 1.0f;
		float volumetricFogNoiseScale = 0.0f;  // noise frequency per unit; 0 = disabled
		float volumetricFogNoiseThreshold = 0.5f;
		float valleyMistDensity = 0.0f;  // runtime, from ValleyMistSettings
		float3 volumetricFogNoiseVelocity = { 0.0f, 0.0f, 0.0f };
		float valleyMistThickness = 0.0f;
		uint useVanillaFogSettings = 0;
		float vanillaFogMaxOpacity = 1.0f;
		float vanillaFogDensity = 0.0f;
		float vanillaFogNear = 0.0f;
		float vanillaFogFar = 40960.0f;
		float vanillaFogPower = 1.0f;
		float vanillaFogStrength = 1.25f;
		float valleyMistDepth = 0.0f;
		float4 vanillaFogNearColor = {};
		float4 vanillaFogFarColor = {};
		float fogLightingInfluence = 0.35f;
		float distanceHazeMaxOpacity = 0.0f;
		float distanceHazeStartDistance = 15000.0f;
		float distanceHazeFadeDistance = 60000.0f;
		float4 originalFogColorOverride = { 1.0f, 1.0f, 1.0f, 0.0f };  // rgb = replaces the weather fog colour, a = blend amount
		float interiorFogStrength = 1.0f;
		float interiorFogBrightness = 1.0f;
		float2 valleyMistHeightRange = {};
		float4 interiorFogTint = { 1.0f, 1.0f, 1.0f, 0.0f };
	};
	STATIC_ASSERT_ALIGNAS_16(GpuSettings);
	static_assert(offsetof(GpuSettings, volumetricFogNoiseVelocity) == 176);
	static_assert(offsetof(GpuSettings, useVanillaFogSettings) == 192);
	static_assert(offsetof(GpuSettings, vanillaFogNearColor) == 224);
	static_assert(offsetof(GpuSettings, fogLightingInfluence) == 256);
	static_assert(offsetof(GpuSettings, distanceHazeMaxOpacity) == 260);
	static_assert(offsetof(GpuSettings, originalFogColorOverride) == 272);
	static_assert(offsetof(GpuSettings, interiorFogTint) == 304);
	static_assert(sizeof(GpuSettings) == 320);

	/** @brief The CPU settings. The ones that change the frame's shape are CS::Setting. */
	struct Settings
	{
		CS::Setting<std::uint32_t> enabled = 0;
		CS::Setting<std::uint32_t> useDynamicCubemaps = 1;
		float startDistance = 0.0f;
		float fogHeight = 0.0f;
		float fogHeightFalloff = 0.2f;
		CS::Setting<float> fogDensity = 0.005f;
		float fogHeight2 = 0.0f;
		float fogHeightFalloff2 = 0.2f;
		CS::Setting<float> fogDensity2 = 0.0f;
		float directionalInscatteringMultiplier = 1.0f;
		float directionalInscatteringAnisotropy = 0.2f;
		CS::Setting<std::uint32_t> useSkyIBL = 1;
		float4 inscatteringTint = { 1.0f, 1.0f, 1.0f, 1.0f };
		float cubemapMipLevel = 8.0f;
		float sunlightAttenuationAmount = 1.0f;
		uint respectVanillaFogFade = 1;
		uint disableVanillaFog = 1;
		float4 fogInscatteringColor = { 0.0f, 0.0f, 0.0f, 1.0f };
		float originalFogColorAmount = 0.0f;
		CS::Setting<std::uint32_t> volumetricFogEnabled = 0;
		float volumetricFogStartDistance = 0.0f;
		float volumetricFogNearFadeInDistance = 1000.0f;
		float4 volumetricFogAlbedo = { 1.0f, 1.0f, 1.0f, 1.0f };
		float4 volumetricFogEmissive = { 0.0f, 0.0f, 0.0f, 0.0f };
		float volumetricDirectionalScatteringIntensity = 1.0f;
		float volumetricSkyLightingIntensity = 1.0f;
		float volumetricFogScatteringDistribution = 0.2f;
		CS::Setting<float> volumetricFogExtinctionScale = 1.0f;
		float volumetricLocalLightScatteringIntensity = 1.0f;
		float volumetricFogNoiseScale = 0.0f;  // noise frequency per unit; 0 = disabled
		float volumetricFogNoiseThreshold = 0.5f;
		float3 volumetricFogNoiseVelocity = { 0.0f, 0.0f, 0.0f };
		float4 originalFogColorOverride = { 1.0f, 1.0f, 1.0f, 0.0f };  // rgb = replaces the weather fog colour, a = blend amount
		CS::Setting<std::uint32_t> useVanillaFogSettings = 0;
		float vanillaFogStrength = 1.25f;
		float fogLightingInfluence = 0.35f;
		float distanceHazeMaxOpacity = 0.0f;
		float distanceHazeStartDistance = 15000.0f;
		float distanceHazeFadeDistance = 60000.0f;
		float interiorFogStrength = 1.0f;
		float interiorFogBrightness = 1.0f;
		float4 interiorFogTint = { 1.0f, 1.0f, 1.0f, 0.0f };
	} settings;

	struct MapFogSettings
	{
		bool enabled = true;
		float strength = 1.0f;
		float weatherInfluence = 1.0f;
		float hazeHeight = -14000.0f;
		float mistHeight = -9000.0f;
		float mistAmount = 0.5f;
		float sunScattering = 1.0f;
		float horizonHaze = 0.3f;
		float brightness = 1.0f;
		float weatherDesaturation = 0.4f;
		float weatherTint = 0.2f;
		float weatherDarkening = 0.15f;
	} mapFog;

	struct ValleyMistSettings
	{
		CS::Setting<bool> enabled = false;
		float amount = 1.0f;
		float thickness = 1200.0f;
		float afterRain = 1.0f;
	} valleyMist;

	/** @brief The GPU block built from the settings, with the colours in the working space. */
	GpuSettings GetCommonBufferData() const;
	/** @brief Reports whether height fog contributes in the current scene. */
	bool IsActive() const { return loaded && settings.enabled && !IsSuppressed(); }

	/** @brief The sky's fog, captured on the game thread, with every value finite and in range. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::ExponentialHeightFog;

		float fogNear = 0.0f;
		float fogFar = 40960.0f;
		float fogPower = 1.0f;
		float fogClamp = 0.0f;
		float4 fogNearColor = { 0.85f, 0.88f, 0.92f, 1.0f };
		float4 fogFarColor = { 0.85f, 0.88f, 0.92f, 1.0f };
		float4 horizonColor = { 0.85f, 0.88f, 0.92f, 1.0f };
		float weatherFogginess = 0.0f;  // the weathers' share of haze on the world map, 0 to 1
		float valleyMistLevel = 0.0f;   // before ValleyMistDensity's scale
		float valleyMistTarget = 0.0f;  // what the level moves toward
		bool operator==(const Block&) const = default;
	};

	/** @brief Fills the block. Registered with Snapshot::RegisterCapture in PostPostLoad. Game thread. */
	static void Capture(Snapshot::Builder& a_builder);
	virtual void PostPostLoad() override;

	/** @brief The volumetric fog passes' constants (VolumetricFogCB, b0; the shaders' VolumetricFogConstants). */
	struct VolumetricFogCB
	{
		DirectX::XMUINT4 gridSizeAndFlags = {};
		float4 invGridSizeAndNearFade = {};
		float4 gridZParams = {};
		float4x4 clipToWorld = {};
		float4 frameJitterOffsets[16] = {};
		float4 historyParameters = {};  // x = near weight, y = miss sample count, z = far weight, w = 1 turns off the scattering's history check (a CS_ORG_FOG_DEBUG diagnostic)
		float4 jitterParameters = {};   // x = LightScatteringSampleJitterMultiplier, y = StateFrameIndexMod8, zw = unused
		// The far grid continues from the near grid to the shared local range.
		DirectX::XMUINT4 farGridSizeAndFlags = {};
		float4 farInvGridSizeAndNearFade = {};
		float4 farGridZParams = {};
		float4 farRange = {};  // x = far start depth, y = far end depth, zw = unused
	};
	STATIC_ASSERT_ALIGNAS_16(VolumetricFogCB);

	/** @brief The two volumes' grid sizes (x, y, slices) and whether their conservative depth reduces a cell per thread group. */
	struct GridSizes
	{
		DirectX::XMUINT4 nearSize = {};
		DirectX::XMUINT4 farSize = {};
		bool nearGroupReduce = false;
		bool farGroupReduce = false;
	};

	/** @brief What a frame's constants depend on besides the settings: the inputs present and the history state. */
	struct ConstantInputs
	{
		GridSizes sizes;
		bool directionalShadow = false;
		bool depth = false;
		bool ibl = false;
		bool skylighting = false;
		bool localLights = false;
		bool localShadows = false;
		bool engineLocalShadows = false;
		// The world shadow inputs the scattering reads only while bound (flags 256 to 2048).
		bool terrainShadows = false;
		bool cloudShadows = false;
		bool physSkyTransmittance = false;
		bool physSkyShadowVolume = false;
		bool valleyMist = false;  // the heightmap is bound and there is mist (flag 4096)
		bool temporal = false;
		bool historyValid = false;
		bool historyValidFar = false;
		bool depthHistory = false;
		bool depthHistoryFar = false;
	};

	/** @brief Whether a_current's fog is close enough to a_previous' for the volumes' history to describe it. */
	static bool CanReuseHistory(const GpuSettings& a_current, const GpuSettings& a_previous);

	/** @brief The engine's local shadow lights, one per shadow mask channel (EngineLocalShadowCB, b1). */
	using EngineLocalShadows = std::array<LightLimitFix::LocalShadowData, LightLimitFix::SHADOW_MASK_CHANNEL_COUNT>;

	/**
	 * @brief Fills a_shadows with the engine's local shadow lights. Atmosphere and Fog's volume reads the same data.
	 * @return The engine's shadow map array view they index, or null when there is none (a_shadows untouched).
	 */
	ID3D11ShaderResourceView* BuildEngineLocalShadowData(EngineLocalShadows& a_shadows) const;

private:
	friend class ORGExponentialHeightFog;

	void DrawHeightFogSettings();
	void DrawVolumetricSettings();
	void DrawMapFogSettings();
	void DrawValleyMistSettings();

	/** @brief The volumes' grid sizes for a_size (the area the grid covers) and the grid settings. */
	static GridSizes GridSizesFor(float2 a_size, uint32_t a_nearPixelSize, uint32_t a_nearSlices, uint32_t a_middlePixelSize, uint32_t a_middleSlices);

	/** @brief Whether the volumetric fog's volumes exist for these settings. */
	static bool VolumesOn(uint32_t a_enabled, uint32_t a_volumetricFogEnabled, float a_extinctionScale, float a_fogDensity, float a_fogDensity2, uint32_t a_useVanillaFogSettings, bool a_valleyMist);

	/** @brief The frame's volumetric fog constants; a_farGridEnabled says whether the far volume covers any depth. */
	VolumetricFogCB BuildConstants(const ConstantInputs& a_inputs, bool& a_farGridEnabled) const;

	/** @brief The passes' samplers: linear clamp (s0), or the shadow map's comparison sampler (s1). */
	static D3D11_SAMPLER_DESC SamplerDesc(bool a_comparison);

	/** @brief Declares the pass that grades the open world map by the weather. */
	void DeclareMapGrade();
	/** @brief The map grade's constants this frame, or nothing when it would change nothing. */
	struct MapGrade
	{
		float4 tintColor = {};    // rgb = the weather's fog colour, a = how far the map takes its hue
		float4 gradeParams = {};  // x = saturation, y = brightness, zw = the drawn size
	};
	std::optional<MapGrade> CurrentMapGrade() const;

	/** @brief Moves the mist level toward what the hour, rain and wind ask for. Game thread, in Capture. */
	void UpdateValleyMist(Block& a_block, const RE::Sky* a_sky, bool a_interior);
	/** @brief Whether this worldspace has a heightmap valley mist can follow. Render thread. */
	bool HasValleyMistMap() const;
	void FillValleyMist(GpuSettings& a_data, const Block& a_block) const;

	std::atomic_bool valleyMistMap = false;  // HasValleyMistMap at the last Prepass, for Capture
	float valleyMistLevel = 0.0f;
	float valleyMistRecentRain = 0.0f;
	float valleyMistLastHours = -1.0f;
	RenderGraph::Frame::DeclaredClient mapGradeClient;

	/** @brief Shaders see height fog as disabled while the map is open with World Map fog off, or the map is the flat one. */
	bool IsSuppressed() const;
	/** @brief Follow Vanilla Fog applies outdoors only; interiors always use the manual height fog. */
	bool FollowsVanillaFog() const;
};
