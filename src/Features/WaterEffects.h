#pragma once

#include "RenderGraph/GraphResources.h"
#include "Snapshot/FrameSnapshot.h"

#include <memory>
#include <string_view>

/** @brief Enhances water rendering with realistic caustics and underwater lighting effects. */
struct WaterEffects : Feature
{
public:
	/** @brief The id SetupResources publishes the caustics texture under, which the scene renderer reads at t65. */
	static constexpr std::string_view kCausticsId = "WaterEffects::Caustics";
	std::unique_ptr<GraphResources::Texture2D> graphCaustics;
	virtual inline std::string GetName() override { return "Water Effects"; }
	virtual std::string GetDisplayName() override { return T("feature.water_effects.name", "Water Effects"); }
	/** @brief Returns the short identifier used for file paths and logging. */
	virtual inline std::string GetShortName() override { return "WaterEffects"; }
	virtual inline std::string_view GetShaderDefineName() override { return "WATER_EFFECTS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kWater; }

	/** @brief Returns a summary description and list of key features for the UI. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.water_effects.description", "Water Effects enhances water rendering with realistic caustics and underwater lighting effects.\nThis feature adds dynamic light patterns and improved water visual quality."),
			{ T("feature.water_effects.key_feature_1", "Realistic water caustics"),
				T("feature.water_effects.key_feature_2", "Enhanced underwater lighting"),
				T("feature.water_effects.key_feature_3", "Dynamic light patterns on water surfaces"),
				T("feature.water_effects.key_feature_4", "Improved water visual fidelity"),
				T("feature.water_effects.key_feature_5", "Atmospheric underwater effects") } };
	};

	struct Settings
	{
		bool Underwater = true;
		float Clarity = 1.0f;
		float ColorShift = 0.8f;
		float DepthDarkening = 0.5f;
		float ShaftIntensity = 1.0f;
		float ShaftLength = 3000.0f;
		uint32_t ShaftSteps = 12;
	};

	struct alignas(16) PerFrame
	{
		uint32_t Underwater = 0;
		float Clarity = 1.0f;
		float ColorShift = 0.0f;
		float DepthDarkening = 0.0f;
		float ShaftIntensity = 0.0f;
		float ShaftLength = 0.0f;
		uint32_t ShaftSteps = 0;
		float SurfaceHeight = -FLT_MAX;
		float4 EyePosition{};
		float4x4 ViewProjInverse{};
	};
	static_assert(sizeof(PerFrame) == 112);

	Settings settings;

	/** @brief The water surface over the player, captured on the game thread. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::WaterEffects;

		float surfaceHeight = -FLT_MAX;
		bool operator==(const Block&) const = default;
	};

	/** @brief Fills the block. Registered with Snapshot::RegisterCapture in PostPostLoad. Game thread. */
	static void Capture(Snapshot::Builder& a_builder);
	virtual void PostPostLoad() override;

	/** @brief Packs the underwater settings for the shared feature constant buffer. */
	PerFrame GetCommonBufferData() const;

	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	/** @brief Loads the water caustics DDS texture from disk, as a published graph texture. */
	virtual void SetupResources() override;

	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	virtual bool IsCore() const override { return true; };
};
