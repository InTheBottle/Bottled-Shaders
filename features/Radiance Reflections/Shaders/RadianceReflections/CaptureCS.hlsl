// Keeps this frame's composited scene (after the deferred composite: direct light, GI, specular
// and these reflections) at work resolution, in linear light, for the next frame's prep to
// reflect. Reflecting the finished image instead of the lit diffuse target makes a reflected
// surface look like the surface itself does on screen.

#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

#define RR_CAPTURE_RESOURCES(X)                    \
	X(SHARED, ConstantBuffer, Shared, 0)           \
	X(EXTERN, RRConstants, RRPerPass, 1)           \
	X(EXTERN, SamplerState, samplerPointClamp, 0)  \
	X(EXTERN, SamplerState, samplerLinearClamp, 1) \
	X(SRV, Texture2D<float4>, SrcScene, 0)         \
	X(UAV, RWTexture2D<float4>, OutScene, 0)
ORG_PUSH_BLOCK(RR_CAPTURE_RESOURCES(ORG_HANDLE))

#include "Common/ColorManagement.hlsli"
#include "Common/PreExposure.hlsli"
#include "RadianceReflections/Common.hlsli"

RR_CAPTURE_RESOURCES(ORG_RESOURCE)

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= WorkSize))
		return;
	const float2 fullUV = (dtid.xy + 0.5) * RcpWorkSize * FullUVScale;
	const float3 scene = ColorManagement::SceneToLinear(PreExposure::Decode(SrcScene.SampleLevel(samplerLinearClamp, fullUV, 0).rgb));
	OutScene[dtid.xy] = float4(min(max(scene, 0), 65504.0), 1);
}
