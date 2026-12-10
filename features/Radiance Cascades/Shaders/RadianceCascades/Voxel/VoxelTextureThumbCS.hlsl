// Box-filters a texture down to a kThumbSize square in one thumbnail slot, from the smallest mip that still covers it.

#include "RadianceCascades/Voxel/Voxel.hlsli"

Texture2D<float4> Source : register(t0);
RWStructuredBuffer<uint> Thumbs : register(u0);

static const uint kMaxTaps = 4;

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	uint width, height, mips;
	Source.GetDimensions(0, width, height, mips);
	const uint fit = firstbithigh(max(min(width, height) / kThumbSize, 1u));
	const uint mip = min(fit, mips - 1);
	const uint2 size = max(uint2(width, height) >> mip, 1u);
	const uint2 lo = dtid.xy * size / kThumbSize;
	const uint2 taps = clamp((dtid.xy + 1) * size / kThumbSize - lo, 1u, kMaxTaps);
	float4 sum = 0;
	float3 weighted = 0;
	for (uint y = 0; y < taps.y; ++y)
		for (uint x = 0; x < taps.x; ++x) {
			const float4 texel = Source.Load(int3(min(lo + uint2(x, y), size - 1), mip));
			sum += texel;
			weighted += texel.rgb * texel.a;
		}
	// Cut-out texels hold no colour the game draws, so rgb is weighted by alpha, as in VoxelTextureAverageCS.
	const float count = (float)(taps.x * taps.y);
	const float3 colour = sum.a > 1e-3 ? weighted / sum.a : sum.rgb / count;
	Thumbs[TextureSlot * kThumbSize * kThumbSize + dtid.y * kThumbSize + dtid.x] = PackRGBA8(float4(colour, sum.a / count));
}
