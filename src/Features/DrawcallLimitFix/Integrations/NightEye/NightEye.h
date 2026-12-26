#pragma once

// Night Eye: which objects shine as eyes, the eyeshine mask a creature's diffuse texture takes, and what an actor is to the player.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <cstdint>

namespace DCLF::Integrations::NightEye
{
	// Its contributor bits in the property record.
	inline constexpr std::uint32_t kRelationShift = 11;
	inline constexpr std::uint32_t kRelationBits = 0x3u << kRelationShift;  // Relation
	inline constexpr std::uint32_t kMaskShift = 13;
	inline constexpr std::uint32_t kMaskBits = 0x1Fu << kMaskShift;  // the diffuse texture's mask from 1, 0 for none

	// Its feature object bits, read by the shaders (Common/BottledObjects.hlsli).
	inline constexpr std::uint32_t kEyeshine = 1u << 15;
	inline constexpr std::uint32_t kActor = 1u << 16;
	inline constexpr std::uint32_t kEnemy = 1u << 17;
	inline constexpr std::uint32_t kAlly = 1u << 18;
	inline constexpr std::uint32_t kMaskObjectBit = 1u << 19;  // the lowest of the mask's five

	// Common/BottledRegisters.hlsli's registers.
	inline constexpr std::uint32_t kMaskAtlasRegister = 140;
	inline constexpr std::uint32_t kMaskTableRegister = 141;

	Api::Feature Integration();
}
