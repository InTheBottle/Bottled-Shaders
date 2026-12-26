#pragma once

// Particle Simulation: which effects belong to placed fires, whose flames take its fire grade.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <cstdint>

namespace DCLF::Integrations::ParticleSim
{
	// Its feature object bit, read by the shaders (Common/BottledObjects.hlsli).
	inline constexpr std::uint32_t kPlacedFire = 1u << 27;

	Api::Feature Integration();
}
