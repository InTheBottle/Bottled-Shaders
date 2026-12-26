#ifndef __BOTTLED_OBJECTS_DEPENDENCY_HLSL__
#define __BOTTLED_OBJECTS_DEPENDENCY_HLSL__

// What this fork's features ask of the object a Lighting draw shades. The bits are the scene renderer's feature object bits
// (Features/DrawcallLimitFix/Integrations/SnowCover/SnowCover.h). A build without object records has none.
#include "Common/SharedData.hlsli"

namespace BottledObject
{
	static const uint NoSnow = 1u << 10;
	static const uint Movable = 1u << 11;
	static const uint Harvestable = 1u << 12;
	static const uint Rooftop = 1u << 13;
	static const uint LodTree = 1u << 14;

	bool Has(uint a_bit)
	{
#if defined(DCLF_BINDLESS) && defined(LIGHTING) && defined(PSHADER)
		return (DCLFObjectFeatureBits(DCLFObjectIndex) & a_bit) != 0;
#else
		return false;
#endif
	}

	bool TakesSnow()
	{
		return !Has(NoSnow) && (SharedData::snowCoverSettings.AffectHavok || !Has(Movable));
	}

	bool TakesFoliageTint()
	{
		return SharedData::snowCoverSettings.AffectFloraTint || !Has(Harvestable);
	}
}

#endif  // __BOTTLED_OBJECTS_DEPENDENCY_HLSL__
