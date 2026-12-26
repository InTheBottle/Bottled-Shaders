#pragma once

// Winter Cover: its materials, altitude map and ice maps, read by the land, objects, trees, grass and water, and what the shaders need to know of an object to put snow on it.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <array>
#include <cstdint>

namespace DCLF::Integrations::SnowCover
{
	// Common/BottledRegisters.hlsli's registers.
	inline constexpr std::array<std::uint32_t, 6> kMaterialRegisters{ 128, 129, 130, 131, 132, 133 };
	inline constexpr std::uint32_t kMapRegister = 134;
	inline constexpr std::uint32_t kLandscapeRegister = 135;
	inline constexpr std::uint32_t kPlacedWaterRegister = 136;
	inline constexpr std::uint32_t kLandVerticesRegister = 137;
	inline constexpr std::uint32_t kBreakMapRegister = 138;
	inline constexpr std::uint32_t kDetailRegister = 139;

	// Its feature object bits, read by the shaders (Common/BottledObjects.hlsli).
	inline constexpr std::uint32_t kNoSnow = 1u << 10;       // actors, animated objects and the blacklist
	inline constexpr std::uint32_t kMovable = 1u << 11;      // loose objects, which take snow only with Snow on movable objects
	inline constexpr std::uint32_t kHarvestable = 1u << 12;  // harvestable flora, which takes the seasonal tint only with its setting
	inline constexpr std::uint32_t kRooftop = 1u << 13;      // buildings
	inline constexpr std::uint32_t kLodTree = 1u << 14;      // trees in object LOD
	inline constexpr std::uint32_t kPlacedEffect = 1u << 28;  // effects a static places, which the ice covers

	Api::Feature Integration();
}
