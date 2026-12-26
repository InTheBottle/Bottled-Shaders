#pragma once

// Fur Shells: the rows its shells read, and the shell layers of the geometries that wear fur (SceneRenderer/Extensions/ShellLayers.h).

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/Api/FurMaterial.h"

#include <cstdint>

namespace DCLF::Integrations::FurShells
{
	// Common/BottledRegisters.hlsli's FUR_SHELLS_REGISTER.
	inline constexpr std::uint32_t kRowsRegister = 146;

	/** @brief FurShells.hlsli's Row. */
	struct ShellRow
	{
		float length = 0.0f;
		float droop = 0.0f;
		float rootThreshold = 0.0f;
		float tipThreshold = 0.0f;
		float rootDarkening = 0.0f;
		float shellColor = 0.0f;
		float shellEncoding = 0.0f;
		float fadeStart = 0.0f;
		float fadeEnd = 0.0f;
		std::uint32_t shellCount = 0;  // 0 until the textures are bound, which draws nothing
		std::uint32_t flags = 0;
		std::uint32_t shellTexture = 0;
		std::uint32_t normalTexture = 0;
		std::uint32_t pad[3]{};
	};
	static_assert(sizeof(ShellRow) == 64);

	/** @brief Any thread. The row of a_material, with one more user. Only a user's geometry may name it. */
	std::uint32_t AcquireRow(const Api::FurMaterial& a_material);
	/** @brief Any thread. One user less. The row is used again once no frame can draw it. */
	void ReleaseRow(std::uint32_t a_row);

	Api::Feature Integration();
}
