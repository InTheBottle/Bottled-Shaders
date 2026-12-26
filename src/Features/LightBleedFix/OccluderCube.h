#pragma once

#include "Features/RadianceCascades/Voxelizer.h"

#include <cstdint>
#include <vector>

/// The distance to the nearest surface round a light. Pure cpu work on its own copies, so any thread may run it.
namespace OccluderCube
{
	inline constexpr std::uint32_t kSize = 256;  // LightBleedFix.hlsli
	inline constexpr std::uint32_t kFaces = 6;

	/** @brief Six faces of distance / radius as 16 bit UNORM, 1 where nothing is in reach. Face: axis * 2, plus 1 for the negative side. */
	std::vector<std::uint16_t> Draw(const std::vector<InteriorVoxel::Instance>& a_instances, const InteriorVoxel::Vector& a_light, float a_radius);
}
