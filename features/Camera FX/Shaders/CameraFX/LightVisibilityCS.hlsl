#include "Common/OrgResources.hlsli"

struct CameraFXVisibility
{
	float4 Lights[3];
	float4 DepthParams;
};

#define VISIBILITY_RESOURCES(X)               \
	X(SRV, Texture2D<float>, DepthTexture, 0) \
	X(UAV, RWTexture2D<float>, Visibility, 0) \
	X(CBUFFER, CameraFXVisibility, Parameters, 0)

ORG_PUSH_BLOCK(VISIBILITY_RESOURCES(ORG_HANDLE))

#include "Common/FlareOcclusion.hlsli"

VISIBILITY_RESOURCES(ORG_RESOURCE)

groupshared uint VisibleCount[3];

[numthreads(16, 3, 1)] void main(uint3 threadID : SV_GroupThreadID)
{
	uint tap = threadID.x;
	uint light = threadID.y;
	if (tap == 0)
		VisibleCount[light] = 0;
	GroupMemoryBarrierWithGroupSync();

	float4 source = ORG_CB(Parameters).Lights[light];
	if (source.z > 0.5) {
		// Taps past the screen edge read the border texel, as the vanilla flare's clamped depth sampler does. Skipping
		// them counted every off-screen tap as blocked, so the glare died while the CPU was still fading it over the
		// margin past the edge.
		float2 uv = clamp(source.xy + FlareOcclusion::GetSampleOffset(tap), 0.5 / ORG_CB(Parameters).DepthParams.xy, 1.0 - 0.5 / ORG_CB(Parameters).DepthParams.xy);
		float depth = DepthTexture.Load(int3(uv * ORG_CB(Parameters).DepthParams.xy, 0));
		bool sky = ORG_CB(Parameters).DepthParams.z > 0.5 ? depth <= 1e-6 : depth >= 0.999999;
		if (sky)
			InterlockedAdd(VisibleCount[light], 1u);
	}
	GroupMemoryBarrierWithGroupSync();

	if (tap == 0) {
		uint2 texel = uint2(light, 0);
		float current = Visibility[texel];
		float target = FlareOcclusion::GetVisibility(VisibleCount[light]);
		float rate = target < current ? ORG_CB(Parameters).DepthParams.w : source.w;
		Visibility[texel] = source.z > 0.5 ? lerp(current, target, saturate(rate)) : 0.0;
	}
}
