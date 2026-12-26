#ifndef __BOTTLED_OBJECTS_DEPENDENCY_HLSL__
#define __BOTTLED_OBJECTS_DEPENDENCY_HLSL__

// What this fork's features ask of the object a Lighting or Effect draw shades. The bits are the scene renderer's feature object bits
// (Features/DrawcallLimitFix/Integrations, SnowCover, NightEye, SnowDeformation, ParticleSim and NeuralRendering). A build without object records has none.
#include "Common/SharedData.hlsli"

namespace BottledObject
{
	static const uint NoSnow = 1u << 10;
	static const uint Movable = 1u << 11;
	static const uint Harvestable = 1u << 12;
	static const uint Rooftop = 1u << 13;
	static const uint LodTree = 1u << 14;
	static const uint NightEyeEyeshine = 1u << 15;
	static const uint NightEyeActor = 1u << 16;
	static const uint NightEyeEnemy = 1u << 17;
	static const uint NightEyeAlly = 1u << 18;
	static const uint NightEyeMaskShift = 19;
	static const uint SnowLand = 1u << 24;
	static const uint SnowLandDecal = 1u << 25;
	static const uint SnowBloodPool = 1u << 26;
	static const uint PlacedFire = 1u << 27;
	static const uint PlacedEffect = 1u << 28;
	static const uint NeuralCodeShift = 29;

	uint Bits()
	{
#if defined(DCLF_BINDLESS) && (defined(LIGHTING) || defined(EFFECT)) && defined(PSHADER)
		return DCLFObjectFeatureBits(DCLFObjectIndex);
#else
		return 0;
#endif
	}

	bool Has(uint a_bit)
	{
		return (Bits() & a_bit) != 0;
	}

	/** @brief The object's eyeshine mask, an entry of NightEye::MaskTable. 0 for none. */
	uint EyeshineMask()
	{
		return (Bits() >> NightEyeMaskShift) & 0x1F;
	}

	/** @brief Neural Rendering's code of the object: 0 none, 1 hair, 2 player, 3 player's hair, 4 player as a creature, 5 NPC, 6 NPC's hair, 7 creature. */
	uint NeuralCode() { return Bits() >> NeuralCodeShift; }

	bool NeuralHair()
	{
		const uint code = NeuralCode();
		return code == 1 || code == 3 || code == 6;
	}

	bool NeuralHumanoid()
	{
		const uint code = NeuralCode();
		return code == 2 || code == 3 || code == 5 || code == 6;
	}

	/** @brief A NeuralRenderingCategories object group. */
	uint NeuralGroup()
	{
		const uint code = NeuralCode();
		return code < 2 ? 0 : code < 5 ? 1 : code < 7 ? 2 : 3;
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
