#pragma once

#include "ExtendedEffect.h"

class ENBSunSprite : public EffectBase
{
public:
	/** @brief SunSpriteMaskPS.hlsl's constants. */
	struct MaskCB
	{
		float4 SunDirection;
		float2 SunUV;
		float2 pad0;
	};

	virtual std::string GetName() const override { return "enbsunsprite.fx"; }

	/** @brief Whether the sun is in view this frame, so the sprites are drawn. */
	static bool IsSunInView();

	static MaskCB MaskConstants();
};
