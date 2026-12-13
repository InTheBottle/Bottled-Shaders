#pragma once

struct LUT;

/// Scene authoring for settings whose feature UI the widget interceptor cannot bind.
namespace CustomSceneControls
{
	/** @brief Draws LUT Load/Clear for the armed scene context. @return false when no scene is armed, so the feature draws its own controls. */
	bool DrawLutSceneControls(LUT& lut);

	/** @brief The page the LUT controls are drawn on (empty for baseline) and the LUT path that page holds. */
	std::pair<std::string, std::string> GetLutPage(const LUT& lut);

	/** @brief Main-menu LUT loads bypass the widget interceptor, so report them like an intercepted edit. */
	void RecordLutBaselineEdit(const LUT& lut);

	/** @brief A layer's Load/Clear writes its path outside the widget interceptor, so report it as a baseline edit. */
	void RecordLutLayerPathEdit(size_t layerIndex, const std::string& path);
}
