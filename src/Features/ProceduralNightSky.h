#pragma once

#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/RasterProgram.h"
#include "Snapshot/FrameSnapshot.h"

#include <mutex>

struct ProceduralNightSky : Feature
{
	struct Settings
	{
		bool enabled = true;
		float starIntensity = 1.0f;
		float starTwinkle = 0.25f;
		float auroraIntensity = 1.0f;
		float auroraSpeed = 1.0f;
		float auroraLighting = 1.0f;
		float auroraDirectLight = 1.0f;
		int auroraPalette = 0;
		float shootingStarRate = 2.0f;
		float shootingStarIntensity = 1.0f;
		int galaxySource = 0;
		float galaxyIntensity = 1.0f;
		float galaxyDust = 1.0f;
		int galaxyStyle = 0;
		float galaxyMoonWashout = 1.0f;
		bool showConstellations = false;
	};

	enum class StarsLayer : uint8_t
	{
		StarField,
		Galaxy,
		Constellations
	};

	struct alignas(16) PerFrameData
	{
		uint enabled;
		float starIntensity;
		float starTwinkle;
		float radianceLimit;

		float3 auroraLowColor;
		float auroraIntensity;

		float3 auroraHighColor;
		float auroraTime;

		float auroraLighting;
		float galaxyIntensity;
		float galaxyDust;
		uint galaxyProcedural;

		float3 shootingStarHead;
		float shootingStarIntensity;

		float3 shootingStarTail;
		float shootingStarWidth;

		uint galaxyStyle;
		float3 galaxyPad;

		bool operator==(const PerFrameData&) const = default;
	};
	STATIC_ASSERT_ALIGNAS_16(PerFrameData);
	static_assert(sizeof(PerFrameData) == 112);

	struct StarsShape
	{
		Snapshot::EngineRef geometry;
		StarsLayer layer = StarsLayer::Galaxy;

		bool operator==(const StarsShape&) const = default;
	};

	/** @brief The night sky of this update. Its radiance limit is the render side's. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::ProceduralNightSky;

		PerFrameData frame{};
		bool drawAurora = false;
		std::vector<StarsShape> stars;

		bool operator==(const Block&) const = default;
	};

	Settings settings;

	virtual inline std::string GetName() override { return "Procedural Night Sky"; }
	virtual std::string GetDisplayName() override { return T("feature.procedural_night_sky.name", "Procedural Night Sky"); }
	virtual inline std::string GetShortName() override { return "ProceduralNightSky"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kSkyAndWeather; }
	virtual inline std::string_view GetShaderDefineName() override { return "PROCEDURAL_NIGHT_SKY"; }
	virtual inline bool HasShaderDefine(RE::BSShader::Type shaderType) override { return shaderType == RE::BSShader::Type::Sky; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.procedural_night_sky.description", "Replaces the vanilla stars and aurora with procedural stars and animated aurora curtains."),
			{ T("feature.procedural_night_sky.key_feature_1", "Stars with natural brightness and color that stay sharp at any resolution"),
				T("feature.procedural_night_sky.key_feature_2", "Animated aurora curtains across the whole sky, following each weather's aurora colors and timing"),
				T("feature.procedural_night_sky.key_feature_3", "Follows vanilla star fading, moons, clouds and reflections"),
				T("feature.procedural_night_sky.key_feature_4", "Occasional shooting stars across clear night skies"),
				T("feature.procedural_night_sky.key_feature_5", "A Milky Way from the game's sky texture, or a procedural one with star clouds and dust lanes") }
		};
	}

	virtual void SetupResources() override;
	virtual void PostPostLoad() override;
	virtual void Prepass() override;
	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/** @brief Render owner. */
	PerFrameData GetCommonBufferData() const;

	static void Capture(Snapshot::Builder& a_builder);

	/** @brief Game thread, after the sky's update. Takes the settings and hides what the procedural sky replaces. */
	void OnSkyUpdate(RE::Sky* a_sky);

	/** @brief Game thread. Whether the procedural aurora stands in for the game's. */
	bool DrawsAurora() const;

	/** @brief Which layer of the stars mesh a sky pass draws, or nothing when the geometry is not part of it. */
	std::optional<StarsLayer> GetStarsLayer(const void* a_geometry) const;

	/**
	 * @brief Adds the aurora's glow to the weather sunlight colour.
	 * @param a_undimmed The weather's sunlight before the caster's phase and height dimmed it: the scale the glow is sized against.
	 */
	void ApplyAuroraSunlight(RE::Sky* a_sky, const RE::NiColor& a_undimmed) const;

	/**
	 * @brief The aurora's glow for a directional light that is set in working space; black when there is none.
	 * @param a_casterLight The light the caster gives right now.
	 * @param a_moonlight The brightest moon's light at full phase in this weather: the scale the glow is sized against.
	 */
	RE::NiColor GetAuroraWorkingLight(const RE::NiColor& a_casterLight, const RE::NiColor& a_moonlight) const;

private:
	struct ShootingStar
	{
		float3 start;
		float3 direction;
		float speed = 0.0f;
		float life = 0.0f;
		float age = 0.0f;
		float trail = 0.0f;
		float width = 0.0f;
		float brightness = 0.0f;
	};

	static float GetAuroraVisibility(const RE::Sky* a_sky);

	/** @brief The share of the Milky Way left visible by the moons in the sky, from their phase, fade and elevation. */
	float GetMoonWashout(const RE::Sky* a_sky) const;

	/** @brief The aurora's light colour at luminance 1, scaled by visibility and the direct light setting; black when there is none. */
	float3 GetAuroraLightColor(bool a_linear) const;

	PerFrameData BuildFrame(const RE::Sky* a_sky) const;
	void UpdateStarsLayers(const RE::Sky* a_sky);
	void UpdateShootingStar(float a_deltaTime);
	void SpawnShootingStar();
	float NextShootingStarRandom();

	std::mutex settingsLock;
	Settings gameSettings;  ///< The game thread's copy
	double auroraClock = 0.0;

	std::vector<StarsShape> starsShapes;
	bool starsCulled = false;

	ShootingStar shootingStar;
	float shootingStarTimer = 20.0f;
	uint32_t shootingStarSeed = 0x6D2B79F5u;

	RenderGraph::Frame::DeclaredTexture2D auroraTexture;
	RenderGraph::Frame::DeclaredProgram<RasterProgram> evaluateProgram;
	RenderGraph::Frame::DeclaredProgram<RasterProgram> compositeProgram;
	RenderGraph::Frame::DeclaredClient client;
};
