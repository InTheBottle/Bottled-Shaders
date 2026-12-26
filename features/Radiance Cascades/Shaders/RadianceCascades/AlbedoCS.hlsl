// The average albedo of the surfaces on screen, which light from off screen bounces from; one value, as a colour per place shows up as blotches.

#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

// Average: rgb: linear albedo, a: 0 until anything was measured
#define RC_ALBEDO_RESOURCES(X)                     \
	X(SHARED, ConstantBuffer, Shared, 0)           \
	X(EXTERN, RCConstants, RCPerPass, 1)           \
	X(EXTERN, SamplerState, samplerPointClamp, 0)  \
	X(EXTERN, SamplerState, samplerLinearClamp, 1) \
	X(SRV, Texture2D<float4>, DepthNormal, 0)      \
	X(SRV, Texture2D<float4>, SrcAlbedo, 1)        \
	X(UAV, RWStructuredBuffer<float4>, Average, 0)
ORG_PUSH_BLOCK(RC_ALBEDO_RESOURCES(ORG_HANDLE))

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "RadianceCascades/Common.hlsli"

RC_ALBEDO_RESOURCES(ORG_RESOURCE)

static const uint kTapsPerAxis = 64;    // over the screen; a thread takes one row
static const float kRange = 8192.0;     // game units from the camera
static const float kFrameShare = 0.03;  // share of the average replaced per frame

groupshared float4 gRow[kTapsPerAxis];

[numthreads(kTapsPerAxis, 1, 1)] void main(uint gi : SV_GroupIndex) {
	float4 row = 0;
	[loop] for (uint i = 0; i < kTapsPerAxis; ++i)
	{
		const uint2 pixel = (uint2)((float2(i, gi) + 0.5) / kTapsPerAxis * WorkSize);
		const float4 dn = DepthNormal[pixel];
		[branch] if (dn.x > max(SharedData::CameraData.y, kFirstPersonDepth) && dn.x <= 1e6)
		{
			const float2 offset = abs(FrameBuffer::ViewToWorld(WorkToViewPosition(pixel + 0.5, dn.x)).xy);
			// ground bounces more than walls do
			const float upward = saturate(FrameBuffer::ViewToWorld(dn.yzw, false).z);
			const float weight = max(offset.x, offset.y) < kRange ? 0.1 + upward * upward : 0.0;
			const float3 albedo = saturate(ColorManagement::SceneToLinear(SrcAlbedo[WorkToFullPixel(pixel)].rgb / Color::PBRLightingScale));
			row += float4(albedo, 1.0) * weight;
		}
	}
	gRow[gi] = row;
	GroupMemoryBarrierWithGroupSync();
	if (gi != 0)
		return;

	float4 sum = 0;
	[loop] for (uint k = 0; k < kTapsPerAxis; ++k)
		sum += gRow[k];
	float4 average = AlbedoReset != 0 ? 0.0 : Average[0];
	if (sum.a > 0)
		average = float4(average.a > 0 ? lerp(average.rgb, sum.rgb / sum.a, kFrameShare) : sum.rgb / sum.a, 1.0);
	Average[0] = average;
}
