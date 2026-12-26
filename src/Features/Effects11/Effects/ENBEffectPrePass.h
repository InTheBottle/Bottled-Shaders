#pragma once

#include "ExtendedEffect.h"

class ENBEffectPrePass : public EffectBase
{
public:
	virtual std::string GetName() const override { return "enbeffectprepass.fx"; }

	virtual void UpdateEffectVariables() override;
};
