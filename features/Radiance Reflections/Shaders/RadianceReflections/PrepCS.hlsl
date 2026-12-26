// Builds the half-resolution inputs: view depth, view normal + roughness, radiance, the closest-depth
// pyramid's base level and the world normal kept for next frame's history tests.
//
// Radiance is last frame's composited scene (CaptureCS) reprojected to this frame, so reflections
// carry the GI and specular the surfaces show on screen. Where it has no match (first frame,
// disocclusion, off last frame's screen) the lit diffuse target of this frame stands in.
//
// Each work pixel covers 2x2 full-resolution pixels. The normals of those on the depth sample's
// surface are averaged, and the spread between them is folded into roughness (Toksvig): a bumpy
// patch reflects as a slightly blurrier surface instead of one arbitrarily chosen normal, which is
// what keeps normal-mapped surfaces from sparkling.

#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

// PrevScene: work grid, linear
// MotionVectors: full resolution, uv units
// PrevDepth: last frame's work-grid view z
// PrevNormalWS: last frame's work-grid world normal
// OutDepth: view z
// OutNormalRough: xyz view normal, w roughness
// OutHiZ: closest standard depth of the 2x2 full-resolution pixels
#define RR_PREP_RESOURCES(X)                         \
	X(SHARED, ConstantBuffer, Shared, 0)             \
	X(EXTERN, RRConstants, RRPerPass, 1)             \
	X(EXTERN, SamplerState, samplerPointClamp, 0)    \
	X(EXTERN, SamplerState, samplerLinearClamp, 1)   \
	X(SRV, Texture2D<float>, SrcDepth, 0)            \
	X(SRV, Texture2D<float4>, SrcNormalRoughness, 1) \
	X(SRV, Texture2D<float4>, SrcRadiance, 2)        \
	X(SRV, Texture2D<float4>, PrevScene, 3)          \
	X(SRV, Texture2D<float2>, MotionVectors, 4)      \
	X(SRV, Texture2D<float>, PrevDepth, 5)           \
	X(SRV, Texture2D<float4>, PrevNormalWS, 6)       \
	X(SRV, Texture2D<float3>, SrcReflectance, 7)     \
	X(UAV, RWTexture2D<float>, OutDepth, 0)          \
	X(UAV, RWTexture2D<float4>, OutNormalRough, 1)   \
	X(UAV, RWTexture2D<float4>, OutRadiance, 2)      \
	X(UAV, RWTexture2D<float>, OutHiZ, 3)            \
	X(UAV, RWTexture2D<float4>, OutNormalWS, 4)
ORG_PUSH_BLOCK(RR_PREP_RESOURCES(ORG_HANDLE))

#include "Common/ColorManagement.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/PreExposure.hlsli"
#include "RadianceReflections/Common.hlsli"

RR_PREP_RESOURCES(ORG_RESOURCE)

static const float kMaxSlope = 0.2;
static const float kSameSurfaceDepth = 0.1;

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= WorkSize))
		return;

	const float2 fullUV = (dtid.xy + 0.5) * RcpWorkSize * FullUVScale;
	// The four full-resolution pixels under this work pixel (the dynamic-resolution region maps 2:1).
	uint2 srcSize, depthSize;
	SrcNormalRoughness.GetDimensions(srcSize.x, srcSize.y);
	SrcDepth.GetDimensions(depthSize.x, depthSize.y);
	const int3 fullPixel = int3(min(dtid.xy * 2 + 1, depthSize - 1), 0);
	const float depth = SrcDepth.Load(fullPixel);
	const float viewZ = SharedData::GetScreenDepth(depth);
	OutDepth[dtid.xy] = viewZ;
	// Only the pixels on the depth sample's own surface; a silhouette's other side would tilt the normal and widen the lobe.
	const float sameSurface = max(viewZ * kSameSurfaceDepth, 1.0);
	float3 normalSum = 0;
	float glossSum = 0;
	float count = 0;
	bool reflective = false;
	float closest = 1.0;
	float quadZ[4];
	[unroll] for (uint k = 0; k < 4; ++k)
	{
		const uint2 offset = uint2(k & 1, k >> 1);
		const float d = SrcDepth.Load(int3(min(dtid.xy * 2 + offset, depthSize - 1), 0));
		closest = min(closest, FrameBuffer::ToStandardDepth(d));
		quadZ[k] = SharedData::GetScreenDepth(d);
		[branch] if (abs(quadZ[k] - viewZ) <= sameSurface)
		{
			const int3 src = int3(min(dtid.xy * 2 + offset, srcSize - 1), 0);
			const float4 nr = SrcNormalRoughness.Load(src);
			normalSum += normalize(GBuffer::DecodeNormal(nr.xy));
			glossSum += nr.z;
			reflective = reflective || any(SrcReflectance.Load(src) > 0.0);
			count += 1.0;
		}
	}
	OutHiZ[dtid.xy] = closest;
	const float rcpCount = 1.0 / max(count, 1.0);
	const float len = length(normalSum) * rcpCount;
	const float3 N = normalSum * (rcpCount / max(len, 1e-4));
	const float roughness = 1.0 - glossSum * rcpCount;

	// Toksvig: widen GGX alpha^2 by the normal variance the averaging removed.
	const float alpha2 = roughness * roughness * roughness * roughness;
	const float variance = saturate((1.0 - len) / max(len, 1e-3));
	const float filtered = sqrt(sqrt(saturate(alpha2 + 2.0 * variance)));

	// Sky and pixels the composite gives no reflection get roughness kSkipRoughness, which every pass skips.
	const bool sky = abs(depth - FrameBuffer::FarPlaneDepth()) < 1e-6;
	OutNormalRough[dtid.xy] = float4(N, sky || !reflective ? kSkipRoughness : filtered);
	const float3 nWS = normalize(FrameBuffer::ViewToWorld(N, false));
	OutNormalWS[dtid.xy] = float4(nWS, 0);

	// The lit diffuse target is pre-exposed and in scene encoding; reflections are composited in linear light.
	float3 radiance = ColorManagement::SceneToLinear(PreExposure::Decode(SrcRadiance.SampleLevel(samplerLinearClamp, fullUV, 0).rgb));
	[branch] if (PrevSceneValid && !sky)
	{
		const float2 prevPos = ((dtid.xy + 0.5) * RcpWorkSize + MotionVectors.Load(fullPixel)) * WorkSize - 0.5;
		const float3 prevWS = FrameBuffer::ViewToWorld(UVToViewPosition((dtid.xy + 0.5) * RcpWorkSize, viewZ)) + FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz;
		const float stillZ = mul(FrameBuffer::CameraPreviousViewProjUnjittered, float4(prevWS, 1)).w;
		float2 slope = float2(quadZ[1] - quadZ[0] + quadZ[3] - quadZ[2], quadZ[2] - quadZ[0] + quadZ[3] - quadZ[1]) / max(viewZ, 1e-3);
		slope *= (float2)(abs(slope) < kMaxSlope);
		const float tolerance = max(viewZ * 0.05, 1.0);
		const int2 centre = (int2)floor(prevPos + 0.5);
		float3 sum = 0;
		float weight = 0;
		[unroll] for (uint t = 0; t < 9; ++t)
		{
			const int2 tap = centre + int2(t % 3u, t / 3u) - 1;
			[branch] if (all(tap >= 0) && all(tap < (int2)WorkSize))
			{
				const float2 d = tap - prevPos;
				const float prevZ = PrevDepth[tap];
				const float change = min(abs(prevZ - viewZ), abs(prevZ - stillZ));
				const float match = saturate(1.0 - change / (tolerance + viewZ * abs(dot(slope, d)))) * saturate((dot(PrevNormalWS[tap].xyz, nWS) - 0.5) / 0.3);
				const float w = match * exp(-2.0 * dot(d, d));
				sum += w * PrevScene[tap].rgb;
				weight += w;
			}
		}
		if (weight > 1e-4)
			radiance = sum / weight;
	}
	OutRadiance[dtid.xy] = float4(max(radiance, 0), 1);
}
