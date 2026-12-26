#pragma once

#include "CameraFX/CombatLens.h"
#include "CameraFX/Modifiers.h"
#include "CameraFX/WeatherLens.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/RasterProgram.h"
#include "Snapshot/FrameSnapshot.h"

#include <mutex>

struct CameraFX : Feature
{
	virtual inline std::string GetName() override { return "Camera FX"; }
	virtual std::string GetDisplayName() override { return T("feature.camera_fx.name", "Camera FX"); }
	virtual inline std::string GetShortName() override { return "CameraFX"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kPostProcessing; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.camera_fx.description", "Replaces the game's screen effects with lens and camera effects that stay correct with upscaling and frame generation."),
			{ T("feature.camera_fx.key_feature_1", "Takes over every imagespace modifier: damage, survival, poison, fades and the rest"),
				T("feature.camera_fx.key_feature_2", "Frost creeps over the lens as you freeze in Survival Mode"),
				T("feature.camera_fx.key_feature_3", "Low sun and full moons catch the lens, never through walls or terrain"),
				T("feature.camera_fx.key_feature_4", "Lens effects stay sharp on generated frames, under the HUD"),
				T("feature.camera_fx.key_feature_5", "Rain, snow, ash, fog and steam settle on the lens; blood, fire and frost from combat"),
				T("feature.camera_fx.key_feature_6", "No GPU cost while nothing is showing") } };
	}

	struct Settings
	{
		bool Enabled = false;
		bool ReplaceModifiers = true;
		bool ColdFrost = true;
		float FrostStrength = 1.0f;
		bool LowHealth = true;
		float LowHealthStrength = 1.0f;
		bool HeartbeatBlur = true;
		bool Exhaustion = true;
		float ExhaustionStrength = 1.0f;
		bool Hunger = true;
		float HungerStrength = 1.0f;
		bool Poison = true;
		float PoisonStrength = 1.0f;
		bool Transformation = true;
		float TransformationStrength = 1.0f;
		bool SunLens = true;
		float SunLensStrength = 1.0f;
		float LensDirt = 0.5f;
		float SunMaxHeight = 0.6f;
		bool MoonLens = true;
		float MoonLensStrength = 1.0f;
		bool RainDrops = true;
		float RainStrength = 1.0f;
		bool WaterSheet = true;
		bool WeatherFrost = true;
		float WeatherFrostStrength = 1.0f;
		bool ColdBreath = true;
		bool EntryFog = true;
		bool FogCondensation = true;
		bool Atmosphere = true;
		float AtmosphereStrength = 1.0f;
		bool Combat = true;
		bool Blood = true;
		float BloodStrength = 1.0f;
		bool BloodBlur = true;
		float BloodBlurStrength = 1.0f;
		bool ElementalSplats = true;
		bool ImpactFlash = true;
		float FlashStrength = 1.0f;
		bool SlashStreaks = true;
		bool HitShake = true;
		float HitShakeStrength = 1.0f;
		bool HitBlur = true;
		float HitBlurStrength = 1.0f;
		bool StaminaBreath = true;
		bool PhotosensitiveSafe = true;
	};

	/** @brief Common.hlsli's CameraFXFrame. The commit writes Resolution, SunScreen.w, Blur, DepthParams, CameraData, Output and LensLook.yz. */
	struct FrameData
	{
		float4 Resolution;
		float4 Grade;
		float4 TintColor;
		float4 FadeColor;
		float4 Blur;
		float4 Radial;
		float4 Radial2;
		float4 DepthOfField;
		float4 DepthParams;
		float4 CameraData;
		float4 Themes;
		float4 ThemeParams;
		float4 Lens;
		float4 SunScreen;
		float4 SunColor;
		float4 MoonScreen[2];
		float4 Output;
		float4 Weather;
		float4 Weather2;
		float4 Weather3;
		float4 Wind;
		float4 Combat;
		float4 Combat2;
		float4 Combat3;
		float4 Combat4;
		float4 LensLook;
		float4 HitBlur;
		float4 Blurs;
		float4 Transform;
		float4 Splats[CameraFXLens::kMaxSplats * 2];

		bool operator==(const FrameData&) const = default;
	};
	static_assert(sizeof(FrameData) % 16 == 0);

	struct VisibilityData
	{
		float4 Lights[3];
		float4 DepthParams;
	};
	static_assert(sizeof(VisibilityData) % 16 == 0);

	/** @brief A world frame's effects. It is set while Camera FX is on, with or without anything to show. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::CameraFX;

		FrameData frame;
		std::array<float4, 3> lights;
		float deltaTime = 0.0f;
		float blurRadius = 0.0f;  // the game's units
		float doubleVision = 0.0f;
		float dofStrength = 0.0f;
		bool scene = false;
		bool weatherLens = false;
		bool combatLens = false;
		bool lightsActive = false;
		bool frost = false;
		bool sceneMips = false;
		bool lensMips = false;

		bool operator==(const Block&) const = default;
	};

	Settings settings;

	virtual void SetupResources() override;
	virtual void Prepass() override;
	virtual void PostPostLoad() override;
	virtual void DataLoaded() override;
	virtual void GameLoaded() override;
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	static void Capture(Snapshot::Builder& a_builder);
	/** @brief Whether Camera FX draws the game's imagespace modifiers itself this frame. Game thread. */
	bool TakesOverModifiers() const;

private:
	/** @brief What the frame's update reads that the render thread owns, sampled in Prepass. */
	struct RenderInputs
	{
		CameraFXModifiers::Blend blend;
		CameraFXLens::Surroundings surroundings;
	};

	void UpdateFrame(float a_deltaTime, bool a_paused);
	Block MakeBlock(float a_deltaTime) const;
	void UpdateLights(RE::Sky* a_sky);
	void UpdateThemeClocks(float a_deltaTime);
	float UpdateLowHealth(float a_presence, float a_step);
	void ResetGameState();

	std::array<bool, CameraFXModifiers::kThemeCount> GetEnabledThemes() const;

	CameraFXLens::WeatherLens weather;
	CameraFXLens::CombatLens combat;
	CameraFXModifiers::Frame modifierFrame;
	CameraFXModifiers::Resolved resolved;

	std::mutex settingsLock;
	RenderInputs renderInputs;
	FrameData frameData{};
	std::array<float4, 3> lights{};
	bool sceneActive = false;
	bool lightsActive = false;
	bool weatherLens = false;
	bool combatLens = false;
	bool sceneNeedsMips = false;
	bool lensNeedsMips = false;

	float time = 0.0f;
	float frost = 0.0f;
	float heartPhase = 0.0f;
	float lowHealthHoldSeconds = 0.0f;
	float lowHealthSeverity = 0.0f;
	RE::Setting* lowHealthIntervalSetting = nullptr;
	RE::Setting* heartbeatSlowSetting = nullptr;
	RE::Setting* heartbeatFastSetting = nullptr;
	float blinkTimer = 0.0f;
	float blinkAge = 99.0f;
	float hungerPhase = 0.0f;
	float beastPhase = 0.0f;
	float beastAge = 99.0f;
	float beastLevel = 0.0f;
	float beastAbsentSeconds = 99.0f;
	bool beastVampire = false;
	float sunAmount = 0.0f;
	std::array<float, 2> moonAmount{};
	std::array<float, CameraFXModifiers::kThemeCount> themeLevels{};
	float windOffset = 0.0f;
	bool clearedAtMainMenu = false;
	std::atomic<bool> takesOver{ false };
	std::atomic<std::uint64_t> drawnSnapshot{ 0 };

	std::unique_ptr<RenderGraph::Frame::Observed<bool>> enabled;
	RenderGraph::Frame::DeclaredTexture2D sceneCopy;
	RenderGraph::Frame::DeclaredTexture2D visibility;
	RenderGraph::Frame::DeclaredTexture2D lensDirt;
	RenderGraph::Frame::DeclaredTexture2D frostMask;
	RenderGraph::Frame::DeclaredProgram<RasterProgram> sceneProgram;
	RenderGraph::Frame::DeclaredProgram<RasterProgram> weatherProgram;
	RenderGraph::Frame::DeclaredProgram<RasterProgram> combatProgram;
	RenderGraph::Frame::DeclaredClient client;
};
