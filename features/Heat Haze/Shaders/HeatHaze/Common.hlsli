#ifndef __HEAT_HAZE_COMMON_HLSLI__
#define __HEAT_HAZE_COMMON_HLSLI__

#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

struct HeatHazeFrame
{
	float4 Plumes[12];
	float4 PlumeParams[12];
	float Time;
	float Strength;
	float2 pad;
};

#define HEAT_HAZE_RESOURCES(X)                \
	X(SHARED, ConstantBuffer, Shared, 0)      \
	X(SRV, Texture2D<float4>, SceneColor, 0)  \
	X(SRV, Texture2D<float>, SceneDepth, 1)   \
	X(SAMPLER, SamplerState, LinearSampler, 0) \
	X(CBUFFER, HeatHazeFrame, Frame, 0)
ORG_PUSH_BLOCK(HEAT_HAZE_RESOURCES(ORG_HANDLE))

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
HEAT_HAZE_RESOURCES(ORG_RESOURCE)

namespace HeatHaze
{
	static const float PlumeWidthScale = 1.6;
	static const float PlumeHeightScale = 7.0;

	struct Interpolants
	{
		float4 Position : SV_POSITION;
		float2 PlumeCoord : TEXCOORD0;
		nointerpolation float Fade : TEXCOORD1;
		nointerpolation float Seed : TEXCOORD2;
		float ViewDepth : TEXCOORD3;
	};
}

#endif
