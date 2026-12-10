#include "RadianceCascades/Voxel/Voxel.hlsli"

Texture2D<float4> Source : register(t0);
RWStructuredBuffer<uint> Averages : register(u0);

[numthreads(1, 1, 1)] void main() {
	uint width, height, mips;
	Source.GetDimensions(0, width, height, mips);
	const uint mip = mips > 3 ? mips - 4 : 0;
	const uint w = max(1u, width >> mip);
	const uint h = max(1u, height >> mip);
	const uint2 steps = min(uint2(w, h), 8u);
	float4 sum = 0;
	float3 weighted = 0;
	for (uint y = 0; y < steps.y; ++y)
		for (uint x = 0; x < steps.x; ++x) {
			const float4 texel = Source.Load(int3(uint2(x * w / steps.x, y * h / steps.y), mip));
			sum += texel;
			weighted += texel.rgb * texel.a;
		}
	const float count = (float)(steps.x * steps.y);
	const float3 colour = sum.a > 1e-3 ? weighted / sum.a : sum.rgb / count;
	Averages[TextureSlot] = PackRGBA8(float4(colour, sum.a / count));
}
