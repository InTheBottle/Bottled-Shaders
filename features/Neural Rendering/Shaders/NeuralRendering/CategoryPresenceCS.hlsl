// Which category codes cover the frame: one bit per (material, object group) pair, at bit
// material | group << GroupShift, OR-ed into Presence[0]. NeuralRendering reads it back a few frames
// later and stands the model down while no visible pixel would take its edit.

#include "Common/NeuralRenderingCategories.hlsli"
#include "NeuralRendering/CategoryStrengths.hlsli"
#include "NeuralRendering/ColorTransfer.hlsli"

// Presence is zeroed by ClearCountersCS before this runs.
#define NEURAL_RESOURCES(X)                         \
	X(CBUFFER, NeuralTransferParams, Transfer, 0)   \
	X(SRV, Texture2D<float>, MaterialCategories, 0) \
	X(UAV, RWStructuredBuffer<uint>, Presence, 0)

#include "NeuralRendering/TransferParams.hlsli"

// Each thread covers a kTexelsPerThread square, so a group covers 64x64 texels and issues one global atomic.
static const uint kTexelsPerThread = 4;
groupshared uint groupCodes;

[numthreads(16, 16, 1)] void main(uint3 dispatchThreadID : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex) {
	if (groupIndex == 0)
		groupCodes = 0;
	GroupMemoryBarrierWithGroupSync();

	uint codes = 0;
	uint2 origin = dispatchThreadID.xy * kTexelsPerThread;
	[unroll] for (uint y = 0; y < kTexelsPerThread; ++y)
	{
		[unroll] for (uint x = 0; x < kTexelsPerThread; ++x)
		{
			uint2 texel = origin + uint2(x, y);
			if (all(texel < Params.GuideSize)) {
				NeuralCategoryCode code = NeuralUnpackCategoryCode(MaterialCategories.Load(int3(texel, 0)));
				codes |= 1u << (code.material | (code.group << NeuralRenderingCategories::GroupShift));
			}
		}
	}
	if (codes != 0)
		InterlockedOr(groupCodes, codes);
	GroupMemoryBarrierWithGroupSync();

	if (groupIndex == 0 && groupCodes != 0)
		InterlockedOr(Presence[0], groupCodes);
}
