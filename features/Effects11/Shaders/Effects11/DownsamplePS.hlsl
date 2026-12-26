#include "Common/OrgResources.hlsli"

// D3D11: t0 and s0. ORG: handles in the push block (Common/OrgResources.hlsli).
#define DOWNSAMPLE_RESOURCES(X)                 \
	X(SRV, Texture2D<float4>, SourceTexture, 0) \
	X(SAMPLER, SamplerState, LinearSampler, 0)
ORG_PUSH_BLOCK(DOWNSAMPLE_RESOURCES(ORG_HANDLE))
DOWNSAMPLE_RESOURCES(ORG_RESOURCE)

static const float TargetSize = 1024.0;
static const float SourcePixelsPerTap = 1280.0;

struct PS_INPUT
{
	float4 pos: SV_POSITION;
	float2 txcoord0: TEXCOORD0;
};

float4 SampleSource(float2 uv)
{
	float4 color = SourceTexture.SampleLevel(LinearSampler, uv, 0);
	bool4 finite = isfinite(color);
	float4 clamped = clamp(color, 0.0, 64512.0);
	// Per component: HLSL 2021 (DXC) has no vector ?:, and FXC has no select().
	return float4(finite.x ? clamped.x : 0.0, finite.y ? clamped.y : 0.0, finite.z ? clamped.z : 0.0, finite.w ? clamped.w : 0.0);
}

float4 main(PS_INPUT input) : SV_Target
{
	uint width, height;
	SourceTexture.GetDimensions(width, height);
	uint2 taps = max(uint2(2, 2), uint2(ceil(float2(width, height) / SourcePixelsPerTap)));

	float4 color = 0.0;
	[loop] for (uint y = 0; y < taps.y; y++)
	{
		[loop] for (uint x = 0; x < taps.x; x++)
		{
			color += SampleSource(input.txcoord0.xy + ((float2(x, y) + 0.5) / taps - 0.5) / TargetSize);
		}
	}
	return color / (taps.x * taps.y);
}
