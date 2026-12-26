#ifndef RAINBOWS_COMMON_HLSLI
#define RAINBOWS_COMMON_HLSLI

#include "Common/OverlaySky.hlsli"

struct RainbowFrame
{
	float4 FogParams;
	float Intensity;
	float FogAbsorption;
	float MoonIntensity;
	float AngleToLut;
	float RainHeight;
	float RainExtent;
	float RainDensity;
	float RainStart;
};

#define RAINBOWS_RESOURCES(X)                   \
	X(SHARED, ConstantBuffer, Shared, 0)       \
	X(SRV, Texture2D<float>, SceneDepth, 0)    \
	X(SAMPLER, SamplerState, LinearSampler, 0) \
	X(LATCH, OverlaySkyTable, OverlaySky, 1)   \
	X(LATCH, RainbowFrame, Bow, 0)
ORG_PUSH_BLOCK(RAINBOWS_RESOURCES(ORG_HANDLE))
OVERLAY_SKY_RESOURCES
ORG_RESOURCE(LATCH, RainbowFrame, Bow, 0)

// Bow radiance by angle from the antisolar point, 0 to 64 degrees, peak luminance 1. The latch holds it after the frame.
#if defined(CS_ORG_BINDLESS)
#	define BOW_TEXEL(i) OrgLatch_Bow.Load<float4>(OrgOffset_Bow + 48u + (i) * 16u)
#else
Buffer<float4> BowTable : register(t1);
#	define BOW_TEXEL(i) BowTable[i]
#endif

namespace Rainbows
{
	struct Interpolants
	{
		float4 Position : SV_POSITION;
		// A point on the view ray, kept homogeneous so it interpolates exactly across the screen.
		float4 ViewPoint : TEXCOORD0;
		nointerpolation float3 Eye : TEXCOORD1;
	};
}

#endif
