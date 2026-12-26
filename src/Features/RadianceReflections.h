#pragma once

#include <array>
#include <memory>
#include <string_view>

/// Screen-space reflections with GGX lobes from ray reuse and its own temporal and spatial filter.
struct RadianceReflections : public Feature
{
	virtual inline std::string GetName() override { return "Radiance Reflections"; }
	virtual inline std::string GetShortName() override { return "RadianceReflections"; }
	virtual inline std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	virtual inline std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			"Experimental reflections with their own denoiser.",
			{
				"Glossy reflections shaped by the surface's lobe",
				"Reflects the finished image, including GI and metals",
				"Fades into world probes and cubemap reflections",
			}
		};
	}

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	virtual void Prepass() override;

	RadianceReflections();
	~RadianceReflections();

	/** @brief Full-resolution reflection (rgb) and cubemap weight (a) for the deferred composite, one texel while it is off. */
	static constexpr std::string_view kPackedId = "RadianceReflections::Packed";

	/** @brief True when this frame's result reaches the composite: enabled, and Dynamic Cubemaps loaded. */
	bool Reflects() const;

	struct Settings
	{
		bool Enabled = false;          ///< Off by default while the feature is in beta.
		float MaxDistance = 1500.0f;   ///< Longest reflection ray, game units.
		int StepCount = 48;            ///< Most depth-pyramid steps per ray; the main cost control.
		float Thickness = 20.0f;       ///< Assumed depth of surfaces seen on screen, game units.
		float RoughnessCutoff = 0.5f;  ///< Surfaces rougher than this keep the cubemap.
		float EdgeFade = 0.1f;         ///< Share of the screen, from each border, over which reflections fade out.
		float Strength = 1.0f;         ///< Multiplier on the traced reflection; at most 1, as reflections feed back through the captured scene.
		float Occlusion = 1.0f;        ///< How much rays that hit the back of a surface darken the cubemap fallback.
		float Temporal = 0.92f;        ///< Caps accumulated frames at 1 / (1 - Temporal); 0 turns the temporal step off.
		int SpatialPasses = 2;         ///< Edge-aware a-trous passes after the temporal step; 0 turns them off.
		bool WorldProbes = true;       ///< Radiance Cascades' world probes fill what the ray misses and surfaces too rough to trace.
	} settings;

private:
	static constexpr uint kHiZMips = 7;  ///< Mirrors kHiZMips in Common.hlsli.

	/// Mirrors RRPerPass in Common.hlsli.
	struct alignas(16) PassCB
	{
		float NDCToViewMul[2];
		float NDCToViewAdd[2];
		uint WorkSize[2];
		float RcpWorkSize[2];
		float FullUVScale[2];
		float RcpTextureSize[2];
		float MaxDistance;
		uint StepCount;
		float Thickness;
		float RoughnessCutoff;
		float EdgeFade;
		float Strength;
		float OcclusionStrength;
		uint PrevSceneValid;
		float HistoryWeight;
		uint FrameIndex;
		uint SpatialStep;
		uint ProbeFlags;
		uint FarDims[3];
		float FarSky;
		float RcStrength;
		uint FullSize[2];
		float _pad1;
	};
	static_assert(sizeof(PassCB) % 16 == 0, "PassCB must be 16-byte aligned");

	struct Pass;

	/// Clamps settings read from disk or the menu into their valid ranges.
	void ValidateSettings();
	/// The grid the last frame traced on.
	std::array<std::uint32_t, 2> TraceSize() const;
	static constexpr int kMaxSpatialPasses = 3;

	std::unique_ptr<Pass> pass;
};
