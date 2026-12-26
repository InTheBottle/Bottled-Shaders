#include "ENBSunSprite.h"

#include "../EffectManager.h"
#include "Features/Effects11.h"
#include "Globals.h"
#include "State.h"
#include "Utils/Game.h"

bool ENBSunSprite::IsSunInView()
{
	if (EffectManager::GetSingleton().GetCommonData().lightParameters[3] <= 0.0f || Util::IsInterior())
		return false;
	const auto& frame = Effects11::FrameBlock();
	return frame.hasSky && frame.skyMode == static_cast<std::uint32_t>(RE::Sky::Mode::kFull) && !frame.skyHidden &&
	       !globals::state->IsFullScreenMenuOpen() && !globals::state->isMapMenuOpen;
}

ENBSunSprite::MaskCB ENBSunSprite::MaskConstants()
{
	const auto& direction = Effects11::FrameBlock().sunDirection;
	const auto* light = EffectManager::GetSingleton().GetCommonData().lightParameters;
	return { .SunDirection = { direction.x, direction.y, direction.z, 0.0f }, .SunUV = { light[0] * 0.5f + 0.5f, 0.5f - light[1] * 0.5f } };
}
