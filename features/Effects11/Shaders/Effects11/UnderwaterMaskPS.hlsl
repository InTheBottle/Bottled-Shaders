#include "Common/OrgResources.hlsli"

struct UnderwaterMaskConstants
{
	float Partial;
	float3 Pad;
};

#define UNDERWATER_MASK_RESOURCES(X)            \
	X(SRV, Texture2D<float4>, MaskTexture, 0)   \
	X(SAMPLER, SamplerState, LinearSampler, 0)  \
	X(LATCH, UnderwaterMaskConstants, Underwater, 0)
ORG_PUSH_BLOCK(UNDERWATER_MASK_RESOURCES(ORG_HANDLE))
UNDERWATER_MASK_RESOURCES(ORG_RESOURCE)

struct PS_INPUT
{
	float4 pos: SV_POSITION;
	float2 txcoord0: TEXCOORD0;
};

float4 main(PS_INPUT input) : SV_Target
{
	return Underwater.Partial > 0.0 ? MaskTexture.SampleLevel(LinearSampler, input.txcoord0, 0) : 1.0;
}
