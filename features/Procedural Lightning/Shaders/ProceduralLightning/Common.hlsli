#ifndef __PROCEDURAL_LIGHTNING_COMMON_HLSLI__
#define __PROCEDURAL_LIGHTNING_COMMON_HLSLI__

#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

namespace ProceduralLightning
{
	static const uint MaxStrikes = 4;
	static const float KindSegment = 0.0;
	static const float KindCloudGlow = 1.0;

	struct Segment
	{
		float3 Start;
		float StartEnergy;
		float3 End;
		float EndEnergy;
		float StartArrival;
		float EndArrival;
		float Width;
		uint Packed;
	};

	struct Strike
	{
		float4 Color;
		float4 Glow;
		float Main;
		float Branch;
		float Front;
		float CloudGlow;
	};

	struct VertexOutput
	{
		float4 Position : SV_POSITION;
		nointerpolation float4 Line : TEXCOORD0;
		nointerpolation float4 Ends : TEXCOORD1;
		nointerpolation float4 Shape : TEXCOORD2;
		nointerpolation float4 Tint : COLOR0;
		nointerpolation float2 Params : TEXCOORD3;
		float2 Corner : TEXCOORD4;
	};
}

#if defined(LIGHTNING_BOLT)
struct LightningFrame
{
	ProceduralLightning::Strike Strikes[4];
	float4 FogParams;
	float2 RenderSize;
	float Intensity;
	float FogAbsorption;
	float MinSigma;
	float MaxSigma;
	uint SegmentCount;
	float WidthToGlow;
};

#	define LIGHTNING_BOLT_RESOURCES(X)          \
		X(SHARED, ConstantBuffer, Shared, 0)     \
		X(SRV, Texture2D<float>, SceneDepth, 0)  \
		X(CBUFFER, LightningFrame, Frame, 0)     \
		X(LATCH, uint, SegmentData, 1)
ORG_PUSH_BLOCK(LIGHTNING_BOLT_RESOURCES(ORG_HANDLE))

#	include "Common/FrameBuffer.hlsli"
#	include "Common/SharedData.hlsli"
LIGHTNING_BOLT_RESOURCES(ORG_RESOURCE)

namespace ProceduralLightning
{
#	if defined(CS_ORG_BINDLESS)
	Segment LoadSegment(uint index) { return OrgLatch_SegmentData.Load<Segment>(OrgOffset_SegmentData + index * 48u); }
#	else
	StructuredBuffer<Segment> Segments : register(t1);
	Segment LoadSegment(uint index) { return Segments[index]; }
#	endif

	float GetFogFactor(float distance)
	{
		float fog = 0.0;
		if (ORG_CB(Frame).FogParams.y > 0.0) {
			float distanceFactor = saturate(distance * ORG_CB(Frame).FogParams.y - ORG_CB(Frame).FogParams.x);
			fog = distanceFactor > 0.0 ? min(ORG_CB(Frame).FogParams.w, exp2(ORG_CB(Frame).FogParams.z * log2(distanceFactor))) : 0.0;
		}
		return fog;
	}
}
#endif

#endif
