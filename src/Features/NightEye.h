// SPDX-License-Identifier: GPL-3.0-or-later
// Ported from Truly Night Eye 1.0 by Aswordmaster.
#pragma once

#include "Buffer.h"
#include "Feature.h"
#include "FeatureCategories.h"
#include "Features/NightEye/EyeshineMasks.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/RasterProgram.h"
#include "Snapshot/FrameSnapshot.h"

#include <shared_mutex>

/** @brief Adjustable Night Eye vision with eyeshine and actor highlighting, ported from Truly Night Eye. */
struct NightEye : Feature
{
	struct Settings
	{
		bool Enabled = true;
		float Exposure = 1.0f;
		float Gamma = 0.8f;
		float ShadowLift = 0.01f;
		std::array<float, 3> TintColor{ 0.55f, 0.75f, 1.0f };
		float TintAmount = 0.0f;
		float Glow = 0.0f;
		float Vignette = 0.0f;
		float Grain = 0.0f;
		float TransitionSeconds = 0.2f;
		float EyeshineAmount = 0.0f;
		std::array<float, 3> EyeshineColor{ 0.65f, 1.0f, 0.8f };
		bool CustomVFX = false;
		float CustomAmount = 1.0f;
		bool AnaglyphEnabled = false;
		float AnaglyphAmount = 1.0f;
		float AnaglyphHorizontal = 4.0f;
		float AnaglyphVertical = 0.0f;
		float AnaglyphDesaturation = 0.8f;
		std::array<float, 3> AnaglyphLeftColor{ 1.0f, 0.0f, 0.0f };
		std::array<float, 3> AnaglyphRightColor{ 0.0f, 1.0f, 1.0f };
		bool AnaglyphSwap = false;
		int VisionMode = 0;
		float ActorVisionAmount = 1.0f;
		float ActorVisionBrightness = 1.0f;
		std::array<float, 3> EnemyColor{ 1.0f, 0.03f, 0.01f };
		std::array<float, 3> AllyColor{ 0.02f, 1.0f, 0.05f };
		std::array<float, 3> NeutralColor{ 0.7f, 0.7f, 0.7f };
	};

	/** @brief Per-frame eyeshine and actor vision values read by the Lighting and Effect shaders. */
	struct alignas(16) GeometrySettings
	{
		float4 Eye;
		float4 Actor;
		float4 Enemy;
		float4 Ally;
		float4 Neutral;
	};
	STATIC_ASSERT_ALIGNAS_16(GeometrySettings);
	static_assert(sizeof(GeometrySettings) == 80);

	/** @brief NightEye.hlsl's cbuffer. The commit writes the frame's size and encoding. */
	struct alignas(16) GradeSettings
	{
		float4 ExposureGammaLiftStrength;
		float4 Tint;
		float4 VFX;
		float4 BufferDim;
		float4 Anaglyph;
		float4 AnaglyphLeft;
		float4 AnaglyphRight;
		float4 HDRData;
	};
	static_assert(sizeof(GradeSettings) == 128);

	/** @brief The vision while it shows. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::NightEye;

		GeometrySettings geometry;
		GradeSettings grade;

		bool operator==(const Block& a_other) const { return std::memcmp(this, &a_other, sizeof(Block)) == 0; }
	};

	/** @brief What an actor is to the player. kNone is anything the actor vision leaves alone. */
	enum class Relation : std::uint8_t
	{
		kNone,
		kNeutral,
		kEnemy,
		kAlly
	};

	using EyeshineMasks = ::EyeshineMasks;

	virtual inline std::string GetName() override { return "Night Eye"; }
	virtual std::string GetDisplayName() override { return T("feature.night_eye.name", "Night Eye"); }
	virtual inline std::string GetShortName() override { return "NightEye"; }
	virtual inline std::string_view GetShaderDefineName() override { return "NIGHT_EYE"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kPostProcessing; }

	/** @brief Returns true for the Lighting and Effect shaders, which draw eyeshine and actor vision. */
	virtual bool HasShaderDefine(RE::BSShader::Type shaderType) override
	{
		return shaderType == RE::BSShader::Type::Lighting || shaderType == RE::BSShader::Type::Effect;
	}

	/** @brief Returns the feature description and highlights shown in the UI. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.night_eye.description", "Replaces the Night Eye look with an adjustable vision effect"),
			{ T("feature.night_eye.key_feature_1", "Exposure, shadow gamma, shadow lift and transition speed"),
				T("feature.night_eye.key_feature_2", "Tint, glow, vignette and grain"),
				T("feature.night_eye.key_feature_3", "Eyeshine for human and creature eyes"),
				T("feature.night_eye.key_feature_4", "Anaglyph colour split and editable custom VFX"),
				T("feature.night_eye.key_feature_5", "Infrared and Predator actor vision") } };
	}

	/** @brief Declares the grade's pass and program and the eyeshine mask atlas. */
	virtual void SetupResources() override;
	/** @brief Resolves the Night Eye magic effects and reads the eyeshine masks. */
	virtual void DataLoaded() override;
	virtual void PostPostLoad() override;
	/** @brief Builds the grade's program when the scene's format changed or a reload was asked for. */
	virtual void Prepass() override;
	/** @brief Draws the Night Eye controls. */
	virtual void DrawSettings() override;
	/** @brief Serializes Night Eye settings. */
	virtual void SaveSettings(json& o_json) override;
	/** @brief Loads Night Eye settings and clamps them to their supported ranges. */
	virtual void LoadSettings(json& o_json) override;
	/** @brief Restores default Night Eye settings. */
	virtual void RestoreDefaultSettings() override;
	/** @brief Recompiles the Night Eye post-process shader. */
	virtual void ClearShaderCache() override;

	static void Capture(Snapshot::Builder& a_builder);
	/** @brief Returns the per-frame eyeshine and actor vision values for the feature buffer. */
	GeometrySettings GetCommonBufferData() const;

	/** @brief Returns true while a Night Eye effect is active on the player. */
	bool IsEffectActive() const { return active.load(std::memory_order_acquire); }
	/** @brief What the actor a property belongs to is to the player, while the actor vision shows. Any thread. */
	Relation RelationOf(const RE::BSShaderProperty* a_property) const;
	/** @brief Whether a shape's name says it is an eye. */
	static bool IsEyeName(std::string_view a_name);
	bool ReplacesImageSpaceModifier(const RE::TESImageSpaceModifier* a_modifier) const;
	bool IsVisionModifier(const RE::TESImageSpaceModifier* a_modifier) const;

	Settings settings;
	EyeshineMasks eyeshineMasks;

private:
	struct Program
	{
		rhi::Format format = rhi::Format::Unknown;
		std::shared_ptr<const RasterProgram> program;

		bool operator==(const Program&) const = default;
	};
	/** @brief A build on the programs pool, which writes program and then done. */
	struct Build
	{
		Program result;
		std::atomic<bool> done{ false };
	};
	struct Related
	{
		RE::NiPointer<RE::BSShaderProperty> property;  // holder: NightEye.Relations
		Relation relation = Relation::kNone;

		bool operator==(const Related&) const = default;
	};
	using Relations = std::unordered_map<const RE::BSShaderProperty*, Related>;

	bool QueryEffect() const;
	Relations QueryRelations() const;
	void SetRelations(Relations a_relations);
	/** @brief Steps the fade. Returns whether the vision shows. */
	bool Update(const Snapshot::MenuStates& a_menus);

	std::mutex settingsLock;
	std::vector<const RE::EffectSetting*> effects;
	std::vector<const RE::TESImageSpaceModifier*> imageSpaceModifiers;
	std::vector<const RE::TESImageSpaceModifier*> visionModifiers;
	std::atomic<bool> replaces{ false };
	std::atomic<bool> active{ false };
	float activation = 0.0f;
	float elapsed = 0.0f;
	float queryElapsed = 0.0f;

	mutable std::shared_mutex relationsLock;
	Relations relations;

	std::shared_ptr<Build> build;
	rhi::Format requestedFormat = rhi::Format::Unknown;
	std::unique_ptr<RenderGraph::Frame::Observed<Program>> program;
	std::atomic<bool> postProcessReady{ false };
	std::atomic<bool> reloadShaders{ true };
	std::atomic<bool> shaderCompileFailed{ false };
	RenderGraph::Frame::DeclaredClient client;
};
