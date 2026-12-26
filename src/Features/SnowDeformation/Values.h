#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

// Values the game side's gather and the render side's update of Snow Deformation share.
namespace SnowDeformationValues
{
	constexpr float kRimHeight = 0.2f;
	constexpr float kRimWidth = 0.7f;
	constexpr uint32_t kCapRaysPerFrame = 32;
	constexpr uint32_t kBlanketLandBudget = 1024;
	constexpr uint8_t kKindPress = 0;
	constexpr uint8_t kKindMelt = 1;
	constexpr uint8_t kKindWade = 2;
	constexpr float kMaxDeltaTime = 0.25f;
	constexpr float kBlanketFadeStart = 3072.0f;
	constexpr float kBlanketFadeEnd = 3968.0f;
	constexpr uint8_t kGroundNone = 0;
	constexpr uint8_t kGroundMud = 1;
	constexpr uint8_t kGroundSand = 2;
	constexpr uint8_t kGroundAsh = 3;
	constexpr uint8_t kGroundKinds = 4;

	struct GroundResponse
	{
		float depth;
		float radius;
		float rim;
		float lifetime;
	};

	constexpr GroundResponse kGroundResponse[kGroundKinds] = {
		{ 1.0f, 1.0f, 1.0f, 1.0f },
		{ 1.1f, 1.05f, 0.7f, 3.0f },
		{ 0.9f, 1.15f, 1.1f, 0.35f },
		{ 1.0f, 1.1f, 1.0f, 1.0f },
	};

	inline int32_t FloorDiv(double a_value, double a_size) { return static_cast<int32_t>(std::floor(a_value / a_size)); }

	/** @brief How far a stamp changes the snow around it. */
	inline float StampReach(float a_radius, float a_halfWidth, float a_coarseCell) { return std::max(a_radius, a_halfWidth) * (1.0f + 2.0f * kRimWidth) + 2.0f * a_coarseCell; }
}
