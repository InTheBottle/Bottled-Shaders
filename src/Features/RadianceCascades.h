#pragma once

#include "Features/RadianceCascades/InteriorScene.h"
#include "Features/RadianceCascades/InteriorVoxels.h"

#include <memory>
#include <optional>
#include <string_view>

/// Hybrid GI: screen-space radiance cascades, with Skylighting's probe grid (outdoors) or the cell's voxels (indoors) for light from off screen.
struct RadianceCascades : public Feature
{
	virtual inline std::string GetName() override { return "Radiance Cascades GI"; }
	virtual inline std::string GetShortName() override { return "RadianceCascades"; }
	virtual inline std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	virtual inline std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			"Indirect lighting and ambient occlusion from radiance cascades.",
			{
				"Screen-space cascades for nearby light and contact shadowing",
				"Per-pixel ray-traced ambient occlusion (CORTAO)",
				"Distant light from Skylighting's probes outdoors",
				"Voxelised cell geometry indoors",
			}
		};
	}

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	void DrawVoxelStats();

	virtual void PostPostLoad() override;
	virtual void DataLoaded() override;
	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	virtual void Prepass() override;

	RadianceCascades();
	~RadianceCascades();

	/** @brief What the deferred composite and Radiance Reflections read, each one texel while it is off. */
	static constexpr std::string_view kPackedId = "RadianceCascades::Packed";                 ///< Full-resolution irradiance (rgb) and AO (a).
	static constexpr std::string_view kPackedAmbientId = "RadianceCascades::PackedAmbient";   ///< Visibility of the game's ambient.
	static constexpr std::string_view kBentNormalId = "RadianceCascades::AO";                 ///< Traced AO (x), view depth (y), world-space bent normal (zw).
	static constexpr std::string_view kFarLayerId = "RadianceCascades::FarLayer";             ///< Exterior far layer, six faces stacked along z.
	static constexpr std::string_view kCascade1Id = "RadianceCascades::CascadeB";             ///< Merged cascade 1.
	static constexpr std::string_view kCascade1MomentId = "RadianceCascades::CascadeMomentB";  ///< Where the light of each of its directions arrives from.
	static constexpr std::string_view kCascade1OpenId = "RadianceCascades::CascadeOpenB";     ///< Its open share per direction (w).

	/** @brief True when this frame's result lights the scene: enabled with Light the Scene on. */
	bool LightsScene() const;

	/// What the graph's cascades give Radiance Reflections this frame.
	struct ProbeSources
	{
		bool lights = false;            ///< The resolved light and cascade 1 are there.
		uint farDims[3] = { 0, 0, 0 };  ///< Of the far layer, 0 while it is off.
		float farSky = 0.0f;
	};
	ProbeSources GetProbeSources() const;

	/** @brief The interior's meshes and surfaces as the game side collects them. */
	InteriorScene& GetInteriorScene() { return interiorScene; }

	/// Mirrors SharedData::RadianceCascadesSettings.
	struct CommonBufferData
	{
		uint Flags;           ///< kReplacesAmbient, kBentNormals.
		float AmbientKept;    ///< Share of the game's ambient the composite leaves in place.
		float Cover;          ///< How far from the camera it is replaced, as InteriorVoxels::Cover.
		float Fade;
	};

	static constexpr uint kReplacesAmbient = 1;  ///< The composite replaces the game's ambient this frame.
	static constexpr uint kBentNormals = 2;      ///< Reflection occlusion takes the traced AO's bent normal.

	/** @brief Settings the deferred composite reads from the shared feature buffer. */
	CommonBufferData GetCommonBufferData() const;

	/// Resolution of the exterior radiance cache, relative to Skylighting's grid.
	enum ExteriorResolution : int
	{
		kExteriorHalf = 0,
		kExteriorQuarter = 1,
		kExteriorResolutionCount = 2,
	};

	/// Where the ambient occlusion comes from.
	enum AOSource : int
	{
		kAOCascades = 0,  ///< By-product of the cascade trace, half resolution.
		kAOTraced = 1,    ///< CORTAO: circular occluders ray traced per pixel at full resolution.
		kAOSourceCount = 2,
	};

	/// Depth samples per pixel of the traced AO; one shader permutation each.
	enum AOQuality : int
	{
		kAOQualityLow = 0,
		kAOQualityMedium = 1,
		kAOQualityHigh = 2,
		kAOQualityUltra = 3,
		kAOQualityCount = 4,
	};

	/// Rays and depth samples of the screen-space cascades (kLayouts).
	enum CascadeQuality : int
	{
		kQualityLow = 0,
		kQualityMedium = 1,
		kQualityHigh = 2,
		kQualityCount = 3,
	};

	struct Settings
	{
		bool Enabled = true;
		int ExteriorResolution = kExteriorHalf;  ///< ExteriorResolution: half or quarter of Skylighting's grid per axis.
		int Quality = kQualityMedium;            ///< CascadeQuality.
		float Thickness = 1.0f;                  ///< Assumed depth of surfaces seen on screen, game units.
		float Strength = 1.0f;                   ///< Indirect Lighting: multiplier on all gathered light; 1 is one physical bounce.
		float AOPower = 1.0f;
		int AOSource = kAOTraced;            ///< AOSource; falls back to the cascades when the traced AO cannot run.
		int AOQuality = kAOQualityMedium;    ///< AOQuality of the traced AO.
		bool BentNormals = true;             ///< Shift reflection occlusion by the open direction the traced AO found.
		float AORadius = 150.0f;             ///< Distance past which a surface no longer darkens the AO, game units.
		bool LightScene = true;              ///< Apply this result's light and AO in the deferred composite.
		float Temporal = 0.9f;               ///< Share of last frame kept each frame; averages out the probe jitter.
		bool FarLayer = true;                ///< Outdoor far layer on Skylighting's grid; needs Skylighting.
		float FarBounce = 0.2f;              ///< Albedo assumed for the surfaces the far layer bounces sunlight from.
		bool InteriorLayer = true;           ///< Interior layer: the cell's geometry voxelised and lit.
		float InteriorStrength = 1.0f;       ///< Multiplier on interior-layer light.
		bool InteriorHalfRate = true;        ///< Relights the interior voxels on even frames and gathers them on odd ones.
		float InteriorScreenReach = 256.0f;  ///< Indoors, distance in game units past which screen rays leave light to the voxels; 0 = whole screen.
		float InteriorAmbientBounce = 0.0f;  ///< Share of the game's ambient term that bounces indoors.
		float FarSky = 0.01f;                ///< Sky light in the far layer; leave at 0 while the game's ambient is kept.
		bool FarMeasureAlbedo = true;        ///< Off-screen bounce takes the average albedo on screen; FarBounce is the fallback.
		float TracedAmbient = 1.0f;          ///< Share of the ambient's occlusion taken from the environment traced through the cascades; 0 keeps plain AO.
		bool ReplaceAmbient = true;          ///< The game's flat ambient gives way to the traced light, down to the kept shares below.
		float InteriorAmbient = 0.25f;       ///< Share of the game's ambient left indoors under ReplaceAmbient.
		float ExteriorAmbient = 1.0f;        ///< Share of the game's ambient left outdoors under ReplaceAmbient; FarSky returns the sky through the far layer.
		float MultiBounce = 0.5f;            ///< Share of last frame's indirect light that bounces again.
		float E11AOScale = 0.25f;
		float E11ILScale = 0.25f;
	} settings;
	Settings userSettings;

	struct E11Overlay
	{
		bool active = false;
		bool enabled = false;
		float aoPower = 1.0f;
		float strength = 0.0f;
		bool operator==(const E11Overlay&) const = default;
	};
	E11Overlay appliedE11Overlay;

	bool IsManagedByE11() const;
	E11Overlay GetE11Overlay() const;
	void RefreshE11Overlay();

private:
	static constexpr uint kProbeSpacing0 = 2;     ///< Work pixels between cascade-0 probes; doubles with every cascade.
	static constexpr float kBaseInterval = 8.0f;  ///< Ray length of cascade 0 in work pixels; four times that with every cascade.
	static constexpr uint kMaxCascades = 5;
	static constexpr uint kSurfaceMips = 6;               ///< Levels of the radiance and surface pyramids; mirrors kMaxMip + 1 in CascadeCS.hlsl.
	static constexpr uint kProbeMips = kSurfaceMips - 2;  ///< One per cascade from the second up.
	static_assert(kProbeMips + 1 >= kMaxCascades);

	/// One cascade at one quality.
	struct CascadeLayout
	{
		uint directionBits;  ///< log2 of the directions per probe
		uint steps;          ///< depth samples per ray
	};
	/// Cascades 0 and 1 trace 4 and 16 directions at every quality: the resolve and Radiance Reflections rely on it.
	static constexpr CascadeLayout kLayouts[kQualityCount][kMaxCascades] = {
		{ { 2, 4 }, { 4, 4 }, { 5, 4 }, { 6, 6 }, { 7, 6 } },
		{ { 2, 4 }, { 4, 4 }, { 6, 4 }, { 7, 6 }, { 8, 6 } },
		{ { 2, 6 }, { 4, 6 }, { 6, 8 }, { 8, 8 }, { 8, 8 } },
	};
	/// log2 of a probe's tile along x (axis 0) or y.
	static constexpr uint TileBits(uint directionBits, uint axis) { return (directionBits + 1 - axis) / 2; }
	/// Work pixels from a probe at which a cascade's rays start.
	static constexpr float IntervalStart(uint cascade) { return kBaseInterval * (float)((1u << (2 * cascade)) - 1) / 3.0f; }
	static constexpr uint ProbeCount(uint workPixels, uint cascade) { return (workPixels + (kProbeSpacing0 << cascade) - 1) / (kProbeSpacing0 << cascade); }

	/// Mirrors RCPerPass in Common.hlsli.
	struct alignas(16) PassCB
	{
		float NDCToViewMul[2];
		float NDCToViewAdd[2];
		uint WorkSize[2];
		float RcpWorkSize[2];
		float FullUVScale[2];
		float RcpTextureSize[2];
		uint FullSize[2];
		uint ParentProbes[2];
		uint TileBits[2];
		uint ParentTileBits[2];
		uint SiblingBits[2];
		uint CascadeIndex;
		float InteriorFade;
		uint StepCount;
		float IntervalStart;
		float StepGrowth;
		float StepLength;
		float Thickness;
		float Strength;
		float AOPower;
		float AORadius;
		float ProbeJitter[2];
		float HistoryWeight;
		uint FrameIndex;
		uint FarDims[3];
		uint FarEnabled;
		float FarBounce;
		float FarSky;
		float AmbientAmount;
		float AmbientBounce;
		float InteriorCover;
		float InteriorStrength;
		float InteriorReach;
		float MultiBounce;
		uint EnvFlags;
		uint DetailAO;
		float DetailAOHistory;
		uint MeasureAlbedo;
		float TerrainHeightRange[2];
		uint TerrainBound;
		uint AlbedoReset;
	};
	static_assert(sizeof(PassCB) == 224, "PassCB must match RCPerPass");

	/// Which of the cascades' three shaders; mirrors the permutations of CascadeCS.hlsl.
	enum CascadeStage : int
	{
		kStageFirst = 0,  ///< Cascade 0: also takes in the light from off screen.
		kStageMiddle = 1,
		kStageTop = 2,  ///< The one that starts the merge: also takes in the environment.
		kStageCount = 3,
	};

	struct Pass;

	/// Clamps settings read from disk or the menu into their valid ranges.
	void ValidateSettings();
	void ApplyE11Overlay();
	/// The game's own SSAO gives way while this lights the scene.
	void ApplyVanillaSSAO();
	/// Whether the far layer runs: enabled, outdoors, with Skylighting's probes.
	bool FarLayerActive() const;
	/// Whether the interior layer runs: enabled, in an interior cell, with Light Limit Fix's lights.
	bool InteriorLayerActive() const;
	/// Whether the voxels light this interior, or will once its references are loaded.
	bool InteriorLayerLights() const { return InteriorLayerActive() && !interiorVoxels.Failed(); }
	/// Share of the game's ambient the composite leaves in place; whole where nothing stands in for it.
	float AmbientKept() const;
	/// Where it is replaced: everywhere outdoors, as far as the voxels carry the light indoors.
	InteriorVoxels::Cover AmbientCover() const { return InteriorLayerActive() ? interiorVoxels.GetCover() : InteriorVoxels::Cover{ 1.0f, 0.0f }; }

	/// Mirrors CORTAOPrepassParameters, CORTAOMainPassParameters and CORTAOFilterPassParameters, in that order.
	struct alignas(16) AOCB
	{
		uint PrepassPackedResolution;
		float DepthScale;
		float DepthOffset;
		uint PrepassSeed;
		uint MipCount;
		uint _pad0[3];

		uint PackedResolution;
		uint RandomSeed;
		float NormalBias;
		float Radius;
		float UnprojectParams[4];
		float ProjectionParams[4];
		float MaxApparentCircleRadiusCoefficient;
		float MipBias;
		float InverseMaxSlopeCompensation;
		float BackfaceThreshold;
		float BackfaceBoost;
		uint _pad1[3];

		uint FilterPackedResolution;
		float DepthSensitivity;
		float NormalSensitivity;
		uint _pad2;
	};
	static_assert(sizeof(AOCB) == 128, "AOCB must match the three CORTAO parameter structs");
	static constexpr uint kAOMaxMips = 8;

	std::unique_ptr<Pass> pass;
	std::optional<bool> gameSAO;  ///< The game's own SSAO switch as first seen; restored while this does not light the scene.
	InteriorScene interiorScene;
	InteriorVoxels interiorVoxels;
};
