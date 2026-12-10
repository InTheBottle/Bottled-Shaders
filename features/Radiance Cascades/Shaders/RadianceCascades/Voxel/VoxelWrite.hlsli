// Clipmap writes shared by the triangle and model-stamp voxelizers.

#ifndef RC_VOXEL_WRITE_HLSLI
#define RC_VOXEL_WRITE_HLSLI

#include "RadianceCascades/Voxel/Voxel.hlsli"

RWTexture3D<uint> Geometry : register(u0);
RWTexture3D<uint> Albedo : register(u1);
RWTexture3D<uint> Emissive : register(u2);

static const uint kMaxRetries = 16;

uint FaceBits(float3 n)
{
	const float3 a = abs(n);
	uint bits = 0;
	[unroll] for (uint k = 0; k < 3; ++k)
	{
		const bool dominant = a[k] >= max(a[(k + 1) % 3], a[(k + 2) % 3]);
		if (n[k] > 0.3 || (dominant && n[k] >= 0))
			bits |= 1u << (2 * k);
		if (n[k] < -0.3 || (dominant && n[k] < 0))
			bits |= 2u << (2 * k);
	}
	return bits;
}

void AccumulateAlbedo(uint3 texel, float3 albedo)
{
	uint expected = 0;
	uint original;
	InterlockedCompareExchange(Albedo[texel], expected, PackRGBA8(float4(albedo, 1.0 / 255.0)), original);
	[allow_uav_condition] for (uint i = 0; i < kMaxRetries && original != expected; ++i)
	{
		expected = original;
		const float4 stored = UnpackRGBA8(original);
		const float count = round(stored.a * 255.0);
		const float3 average = (stored.rgb * count + albedo) / (count + 1.0);
		InterlockedCompareExchange(Albedo[texel], expected, PackRGBA8(float4(average, min(count + 1.0, 255.0) / 255.0)), original);
	}
}

void MaxEmissive(uint3 texel, float3 emissive)
{
	uint expected = 0;
	uint original;
	InterlockedCompareExchange(Emissive[texel], expected, PackEmissive(emissive), original);
	[allow_uav_condition] for (uint i = 0; i < kMaxRetries && original != expected; ++i)
	{
		expected = original;
		InterlockedCompareExchange(Emissive[texel], expected, PackEmissive(max(UnpackEmissive(original), emissive)), original);
	}
}

void WriteVoxel(uint3 texel, uint bits, float3 albedo, bool writeAlbedo, float3 emissive, bool emits)
{
	uint previous;
	InterlockedOr(Geometry[texel], bits, previous);
	if ((previous & kVoxelLit) && (bits & ~(previous | (previous >> kVoxelPreviousShift)) & (kVoxelFaceMask | kVoxelGlow)))
		InterlockedAnd(Geometry[texel], ~kVoxelLit);
	if (writeAlbedo)
		AccumulateAlbedo(texel, albedo);
	if (emits)
		MaxEmissive(texel, emissive);
}

#endif
