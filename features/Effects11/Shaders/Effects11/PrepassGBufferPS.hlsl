#include "Common/OrgResources.hlsli"

struct GBufferConstants
{
	float2 ResolutionScale;
	float2 Pad;
};

#define PREPASS_GBUFFER_RESOURCES(X)                    \
	X(SRV, Texture2D<float4>, NormalRoughnessTexture, 0) \
	X(SRV, Texture2D<float4>, MasksTexture, 1)           \
	X(LATCH, GBufferConstants, GBufferArea, 0)
ORG_PUSH_BLOCK(PREPASS_GBUFFER_RESOURCES(ORG_HANDLE))

#include "Common/GBuffer.hlsli"

PREPASS_GBUFFER_RESOURCES(ORG_RESOURCE)

struct PS_INPUT
{
	float4 pos: SV_POSITION;
	float2 txcoord0: TEXCOORD0;
};

float4 main(PS_INPUT input) : SV_Target
{
	int3 pixel = int3(input.pos.xy * GBufferArea.ResolutionScale, 0);
	float3 normal = GBuffer::DecodeNormal(NormalRoughnessTexture.Load(pixel).xy);
	float2 masks = MasksTexture.Load(pixel).xy;
	float skin = masks.y < 1.5 ? saturate(masks.x) : 0.0;
	return float4(normal * 0.5 + 0.5, 1.0 - skin);
}
