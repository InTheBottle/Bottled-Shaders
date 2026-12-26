#pragma once

// Soft Body: the shapes a plugin deforms and their per-vertex records, one frame row set that the vertex stages of the depth, shadow
// and colour draws read. Each drawn object's shading row names its shape's row.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <cstdint>

namespace DCLF::Integrations::SoftBody
{
	// Common/BottledRegisters.hlsli's SOFT_BODY_REGISTER.
	inline constexpr std::uint32_t kRowsRegister = 147;

	/** @brief SoftBody.hlsli's Row: a shape, one vertex record, or eight contacts or surfaces. */
	struct Row
	{
		std::uint32_t words[8]{};
	};
	static_assert(sizeof(Row) == 32);

	Api::Feature Integration();
}
