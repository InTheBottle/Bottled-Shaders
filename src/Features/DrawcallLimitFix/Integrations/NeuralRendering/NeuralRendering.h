#pragma once

// Neural Rendering: who a drawn object belongs to and whether it is hair, as one code per object.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <cstdint>

namespace DCLF::Integrations::NeuralRendering
{
	// Its three feature object bits hold one Code, read by the shaders (Common/BottledObjects.hlsli).
	inline constexpr std::uint32_t kCodeShift = 29;
	inline constexpr std::uint32_t kCodeBit = 1u << kCodeShift;

	enum class Code : std::uint32_t
	{
		kNone = 0,
		kHair,  // hair no actor owns
		kPlayer,
		kPlayerHair,
		kPlayerCreature,  // the player's race lacks ActorTypeNPC
		kNpc,
		kNpcHair,
		kCreature,
	};

	Api::Feature Integration();
}
