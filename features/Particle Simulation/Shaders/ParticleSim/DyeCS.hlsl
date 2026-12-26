#include "Common/OrgResources.hlsli"

struct DyeValues
{
	float2 Centre;
	float2 PreviousCentre;
	float Extent;
	float TexelSize;
	float FlowStep;
	float Diffusion;
	float Decay;
	uint BlobCount;
	float2 FlowOffset;
	float2 FlowSize;
	float2 Padding;
	float4 Blobs[8];
};

#define DYE_RESOURCES(X)                       \
	X(SRV, Texture2D<float2>, PreviousDye, 0)  \
	X(SRV, Texture2D<float4>, FlowMap, 1)      \
	X(UAV, RWTexture2D<float2>, Dye, 0)        \
	X(SAMPLER, SamplerState, LinearClamp, 0)   \
	X(CBUFFER, DyeValues, DyeFrame, 0)
ORG_PUSH_BLOCK(DYE_RESOURCES(ORG_HANDLE))
DYE_RESOURCES(ORG_RESOURCE)

static const float MaxDye = 16.0;
static const float MinDye = 1.0 / 1024.0;

float2 SamplePrevious(float2 worldPosition)
{
	float2 uv = (worldPosition - ORG_CB(DyeFrame).PreviousCentre) / ORG_CB(DyeFrame).Extent + 0.5;
	float2 inside = step(0.0, uv) * step(uv, 1.0);
	return PreviousDye.SampleLevel(LinearClamp, uv, 0) * inside.x * inside.y;
}

float2 FlowAt(float2 worldPosition)
{
	float2 flow = 0.0;
	if (ORG_CB(DyeFrame).FlowStep > 0.0 && ORG_CB(DyeFrame).FlowSize.x > 0.0 && ORG_CB(DyeFrame).FlowSize.y > 0.0) {
		float2 uv = float2((worldPosition.x / 4096.0 + ORG_CB(DyeFrame).FlowOffset.x) / ORG_CB(DyeFrame).FlowSize.x, 1.0 - (worldPosition.y / 4096.0 + ORG_CB(DyeFrame).FlowOffset.y) / ORG_CB(DyeFrame).FlowSize.y);
		if (all(uv >= 0.0) && all(uv < 1.0)) {
			float4 texel = FlowMap.SampleLevel(LinearClamp, uv, 0);
			float2 direction = texel.xy * 2.0 - 1.0;
			float strength = length(direction);
			if (strength > 0.05)
				flow = direction / strength * ORG_CB(DyeFrame).FlowStep * texel.w;
		}
	}
	return flow;
}

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	uint width, height;
	Dye.GetDimensions(width, height);
	int2 size = int2(width, height);
	int2 pixel = int2(dispatchID.xy);
	float2 worldPosition = ORG_CB(DyeFrame).Centre + ((float2(pixel) + 0.5) / float2(size) - 0.5) * ORG_CB(DyeFrame).Extent;

	float2 flow = FlowAt(worldPosition);
	if (any(flow != 0.0))
		flow = FlowAt(worldPosition - flow * 0.5);
	float2 source = worldPosition - flow;

	float2 dye = SamplePrevious(source);
	float2 nearby = SamplePrevious(source + float2(ORG_CB(DyeFrame).TexelSize, 0.0)) + SamplePrevious(source - float2(ORG_CB(DyeFrame).TexelSize, 0.0)) + SamplePrevious(source + float2(0.0, ORG_CB(DyeFrame).TexelSize)) + SamplePrevious(source - float2(0.0, ORG_CB(DyeFrame).TexelSize));
	float2 diagonal = SamplePrevious(source + float2(ORG_CB(DyeFrame).TexelSize, ORG_CB(DyeFrame).TexelSize)) + SamplePrevious(source - float2(ORG_CB(DyeFrame).TexelSize, ORG_CB(DyeFrame).TexelSize)) + SamplePrevious(source + float2(ORG_CB(DyeFrame).TexelSize, -ORG_CB(DyeFrame).TexelSize)) + SamplePrevious(source + float2(-ORG_CB(DyeFrame).TexelSize, ORG_CB(DyeFrame).TexelSize));
	dye = lerp(dye, (nearby * 4.0 + diagonal) / 20.0, ORG_CB(DyeFrame).Diffusion);

	[loop] for (uint blobIndex = 0; blobIndex < min(ORG_CB(DyeFrame).BlobCount, 8u); blobIndex++)
	{
		float4 blob = ORG_CB(DyeFrame).Blobs[blobIndex];
		float reach = length(worldPosition - blob.xy) / max(blob.z, 1.0);
		float amount = abs(blob.w) * saturate(1.0 - reach * reach);
		dye += blob.w < 0.0 ? float2(0.0, amount) : float2(amount, 0.0);
	}

	dye = min(dye * ORG_CB(DyeFrame).Decay, MaxDye);
	dye *= step(MinDye, dye);
	if (any(pixel == 0) || any(pixel == size - 1))
		dye = 0.0;
	Dye[pixel] = dye;
}
