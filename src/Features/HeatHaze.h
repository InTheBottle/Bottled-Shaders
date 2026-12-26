#pragma once

#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/RasterProgram.h"
#include "Snapshot/FrameSnapshot.h"

#include <mutex>

struct HeatHaze : Feature
{
	virtual inline std::string GetName() override { return "Heat Haze"; }
	virtual std::string GetDisplayName() override { return T("feature.heat_haze.name", "Heat Haze"); }
	virtual inline std::string GetShortName() override { return "HeatHaze"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kSkyAndWeather; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.heat_haze.description", "Makes the air shimmer above campfires, hearths, braziers and forges."),
			{ T("feature.heat_haze.key_feature_1", "Finds fires in the world automatically, no setup or patches needed"),
				T("feature.heat_haze.key_feature_2", "Bends only what is behind the hot air, so nearer objects stay sharp"),
				T("feature.heat_haze.key_feature_3", "No GPU cost while no fire is on screen") } };
	}

	static constexpr uint32_t kMaxPlumes = 12;

	struct Settings
	{
		bool Enabled = true;
		float Strength = 1.0f;
		float MaxDistance = 2500.0f;
	};

	struct FrameData
	{
		float4 Plumes[kMaxPlumes];
		float4 PlumeParams[kMaxPlumes];
		float Time;
		float Strength;
		float pad[2];

		bool operator==(const FrameData&) const = default;
	};
	static_assert(sizeof(FrameData) % 16 == 0);

	/** @brief The plumes in view this update, and how far the nearest fire is. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::HeatHaze;

		FrameData frame{};
		uint32_t plumeCount = 0;
		float nearestFire = std::numeric_limits<float>::max();

		bool operator==(const Block&) const = default;
	};

	Settings settings;

	virtual void SetupResources() override;
	virtual void PostPostLoad() override;
	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	static void Capture(Snapshot::Builder& a_builder);
	/** @brief Render owner. The distance to the nearest fire's edge, or the largest float without one. */
	float GetNearestFireDistance() const;

private:
	struct Fire
	{
		RE::NiPoint3 center;
		float radius = 0.0f;
		float seed = 0.0f;
	};

	void ScanFires();
	void SelectPlumes(const RE::NiPoint3& eye);
	void Update(const RE::NiPoint3& a_eye, const Snapshot::MenuStates& a_menus);

	std::mutex settingsLock;
	std::vector<Fire> fires;
	std::vector<RE::NiBound> fireSamples;
	std::vector<std::pair<float, uint32_t>> fireOrder;
	std::unordered_map<RE::FormID, bool> fireBaseCache;

	Block block;
	float time = 0.0f;
	float scanTimer = 0.0f;

	RenderGraph::Frame::DeclaredTexture2D sceneCopy;
	RenderGraph::Frame::DeclaredProgram<RasterProgram> program;
	RenderGraph::Frame::DeclaredClient client;
};
