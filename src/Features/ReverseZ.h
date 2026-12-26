#pragma once

#include "Feature.h"

/**
* @brief Renders the scene into a reversed floating point depth (RenderGraph::ReversedDepth), latched once per session, and moves the
* world camera's near plane.
*/
struct ReverseZ : Feature
{
	virtual inline std::string GetName() override { return "Reverse Z-Buffer"; }
	virtual inline std::string GetShortName() override { return "ReverseZ"; }
	virtual inline std::string_view GetShaderDefineName() override { return "REVERSE_Z"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kDisplay; }
	virtual bool IsCore() const override { return true; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override;

	struct Settings
	{
		bool EnableReverseZ = true;
		float NearPlane = 0.0f;
	};

	Settings settings;

	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	virtual std::span<const Util::Settings::RestartFieldInfo> GetRestartRequiredFields() const override;
	virtual const void* GetSettingsBlob() const override { return &settings; }
	virtual size_t GetSettingsBlobSize() const override { return sizeof(settings); }

	virtual bool HasShaderDefine(RE::BSShader::Type) override;
	virtual std::vector<std::pair<std::string_view, std::string_view>> GetCommonShaderDefines() override;

	virtual void PostPostLoad() override;
	virtual void Reset() override;

	/** @brief Whether this session's scene depth is reversed. */
	[[nodiscard]] bool IsActive() const { return activeThisBoot; }

private:
	void LatchBootState();

	bool bootLatched = false;
	bool activeThisBoot = false;
	float sentNearPlane = 0.0f;
};
