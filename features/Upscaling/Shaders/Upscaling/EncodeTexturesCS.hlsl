// The upscalers' masks, and without MASKS_ONLY DLSS's dilated motion vectors.
#if !defined(MASKS_ONLY)
#	define ORG_SHARED_CONSTANTS
#endif
#include "Common/OrgResources.hlsli"
#include "Upscaling/EvaluateConstants.hlsli"

#if defined(MASKS_ONLY)
#	define ENCODE_TEXTURES_RESOURCES(X)                           \
		X(SRV, Texture2D<float2>, TAAMask, 0)                      \
		X(SRV, Texture2D<float4>, NormalsWaterMask, 1)             \
		X(UAV, RWTexture2D<float>, ReactiveMask, 0)                \
		X(UAV, RWTexture2D<float>, TransparencyCompositionMask, 1) \
		X(LATCH, EvaluateConstants, Evaluate, 4)
#else
#	define ENCODE_TEXTURES_RESOURCES(X)                           \
		X(SHARED, ConstantBuffer, Shared, 0)                       \
		X(SRV, Texture2D<float2>, TAAMask, 0)                      \
		X(SRV, Texture2D<float4>, NormalsWaterMask, 1)             \
		X(SRV, Texture2D<float2>, MotionVectorMask, 2)             \
		X(SRV, Texture2D<float>, DepthMask, 3)                     \
		X(UAV, RWTexture2D<float>, ReactiveMask, 0)                \
		X(UAV, RWTexture2D<float>, TransparencyCompositionMask, 1) \
		X(UAV, RWTexture2D<float2>, MotionVectorOutput, 2)         \
		X(LATCH, EvaluateConstants, Evaluate, 4)
#endif
ORG_PUSH_BLOCK(ENCODE_TEXTURES_RESOURCES(ORG_HANDLE))

#if !defined(MASKS_ONLY)
#	include "Common/SharedData.hlsli"
#endif

ENCODE_TEXTURES_RESOURCES(ORG_RESOURCE)

#if !defined(MASKS_ONLY)
#	define DILATE_TILE 12
groupshared float TileDepth[DILATE_TILE * DILATE_TILE];
groupshared float2 TileMotion[DILATE_TILE * DILATE_TILE];
#endif

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID, uint3 groupThreadID : SV_GroupThreadID, uint3 groupID : SV_GroupID, uint groupIndex : SV_GroupIndex) {
#if !defined(MASKS_ONLY)
	const int2 tileOrigin = int2(groupID.xy) * 8 - 2;
	[unroll(3)] for (uint t = groupIndex; t < DILATE_TILE * DILATE_TILE; t += 64)
	{
		int2 tilePos = tileOrigin + int2(t % DILATE_TILE, t / DILATE_TILE);
		TileDepth[t] = DepthMask[tilePos];
		TileMotion[t] = MotionVectorMask[tilePos];
	}
	GroupMemoryBarrierWithGroupSync();
#endif

	// Bounds check
	if (any(dispatchID.xy >= uint2(Evaluate.TrueSamplingDim)))
		return;

	float2 taaMask = TAAMask[dispatchID.xy];
	float transparencyCompositionMask = NormalsWaterMask[dispatchID.xy].z;

#if !defined(MASKS_ONLY)
	const uint centerIndex = (groupThreadID.y + 2) * DILATE_TILE + groupThreadID.x + 2;
	float depth = TileDepth[centerIndex];
	float nearFactor = smoothstep(4096.0 * 2.5, 0.0, SharedData::GetScreenDepth(depth));

	// Find longest motion vector in 5x5 neighborhood
	float2 motionVector = TileMotion[centerIndex];
	float2 longestMotionVector = motionVector;
	float maxMotionLengthSq = dot(motionVector, motionVector);

	[unroll] for (int y = -2; y <= 2; y++)
	{
		[unroll] for (int x = -2; x <= 2; x++)
		{
			int2 samplePos = int2(dispatchID.xy) + int2(x, y);

			// Bounds check
			if (any(samplePos < 0) || any(samplePos >= int2(Evaluate.TrueSamplingDim)))
				continue;

			const uint neighborIndex = centerIndex + y * DILATE_TILE + x;
			float neighborDepth = TileDepth[neighborIndex];

			// Take neighbor if it's longer AND closer
#	ifdef REVERSE_Z
			if (neighborDepth > depth) {
#	else
			if (neighborDepth < depth) {
#	endif
				float2 neighborMotionVector = TileMotion[neighborIndex];

				// Square motion vector for length
				float motionLengthSq = dot(neighborMotionVector, neighborMotionVector);

				if (motionLengthSq > maxMotionLengthSq) {
					maxMotionLengthSq = motionLengthSq;
					longestMotionVector = neighborMotionVector;
				}
			}
		}
	}

	MotionVectorOutput[dispatchID.xy] = lerp(longestMotionVector, motionVector, nearFactor);
#endif

	float reactiveMask = taaMask.x * 0.1 + taaMask.y;
#if defined(MASKS_ONLY)
	reactiveMask = min(reactiveMask, 0.9);  // AMD: a fully reactive pixel keeps no history
#endif
	ReactiveMask[dispatchID.xy] = reactiveMask;

	TransparencyCompositionMask[dispatchID.xy] = transparencyCompositionMask;
}
