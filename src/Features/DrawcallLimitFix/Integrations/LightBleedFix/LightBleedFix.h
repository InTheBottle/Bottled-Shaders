#pragma once

// Light Bleed Fix: the occluder cubes of the marked lights and the lights they belong to.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <cstdint>

namespace DCLF::Integrations::LightBleedFix
{
	// Common/BottledRegisters.hlsli's registers.
	inline constexpr std::uint32_t kDepthRegister = 148;
	inline constexpr std::uint32_t kLightsRegister = 149;

	Api::Feature Integration();
}
