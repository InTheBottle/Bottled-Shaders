#include "ENBUnderwater.h"

#include "Features/Effects11.h"

bool ENBUnderwater::IsCameraUnderwater()
{
	const auto& frame = Effects11::FrameBlock();
	return frame.underwater || frame.partlyUnderwater;
}

void ENBUnderwater::UpdateEffectVariables()
{
	const auto& tint = Effects11::FrameBlock().imageSpace.baseData.tint;
	const float4 tintColor{ tint.color.red, tint.color.green, tint.color.blue, tint.amount };
	SetVectorVariable("TintColor", &tintColor, sizeof(tintColor));
}
