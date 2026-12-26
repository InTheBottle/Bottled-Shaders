#pragma once

#include "ExtendedEffect.h"

class ENBUnderwater : public EffectBase
{
public:
	virtual std::string GetName() const override { return "enbunderwater.fx"; }

	virtual void UpdateEffectVariables() override;

	/** @brief True while the camera is at least partly below the water surface. */
	static bool IsCameraUnderwater();
};
