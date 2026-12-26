#pragma once

// Eyes: the IsEye record flag Lighting.hlsl keeps eyes, lashes and brows out of the film and hair looks by, and Eye Shading's
// EYE_SHADING pixel descriptor bit for the eyes of races with a human eye texture.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <cstdint>

namespace DCLF::Integrations::EyeShading
{
	// Its contributor bits in the Lighting property record: Util::EyeGeometry's texture tests.
	inline constexpr std::uint16_t kEyeTexture = 1u << 9;
	inline constexpr std::uint16_t kLashTexture = 1u << 10;
	// Its feature object bit: the shape is an eye.
	inline constexpr std::uint32_t kFeatureEye = 1u << 9;
	// Its record flag, DCLFRecordFlags bit 5 (Lighting.hlsl, IsEyeMaterial). A refraction draw's record has another meaning for it.
	inline constexpr std::uint32_t kRecordEye = 1u << 5;

	Api::Feature Integration();
}
