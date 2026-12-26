#pragma once

// Snow Deformation: the trail maps and the snow blanket, read by the land's vertex and pixel stages in every view, and what lies on the land and moves with it.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <array>
#include <cstdint>

namespace DCLF::Integrations::SnowDeformation
{
	// Common/BottledRegisters.hlsli's registers.
	inline constexpr std::uint32_t kFieldRegister = 142;
	inline constexpr std::uint32_t kFieldCoarseRegister = 143;
	inline constexpr std::uint32_t kBlanketRegister = 144;
	inline constexpr std::uint32_t kBlanketLandRegister = 145;

	// Its feature object bits, read by the shaders (Common/BottledObjects.hlsli).
	inline constexpr std::uint32_t kLand = 1u << 24;
	inline constexpr std::uint32_t kLandDecal = 1u << 25;  // a decal clipped from the land's mesh
	inline constexpr std::uint32_t kBloodPool = 1u << 26;  // Dynamic Bloodpool Framework's skinned pools

	/** @brief Render thread. The trail map, the far trail map and the blanket by heap index, which shadow draws read them by. False when one is not published. */
	bool MapIndices(std::array<std::uint32_t, 3>& a_out);

	Api::Feature Integration();
}
