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

	/** @brief Any thread. The row of a_material, with one more user. Only a user's geometry may name it. */
	std::uint32_t AcquireRow(const Api::FurMaterial& a_material);
	/** @brief Any thread. What a_row's fur is drawn with, without textures for a row no geometry wears. */
	Api::FurMaterial MaterialOf(std::uint32_t a_row);
	/** @brief Any thread. One user less. The row is used again once no frame can draw it. */
	void ReleaseRow(std::uint32_t a_row);

	Api::Feature Integration();
}
