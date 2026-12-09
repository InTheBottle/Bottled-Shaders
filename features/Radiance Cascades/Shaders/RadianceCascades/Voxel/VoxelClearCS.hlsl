#include "RadianceCascades/Voxel/Voxel.hlsli"

RWTexture3D<uint> Geometry : register(u0);
RWTexture3D<uint> Albedo : register(u1);
RWTexture3D<uint> Emissive : register(u2);
RWTexture3D<float3> Radiance : register(u3);

[numthreads(4, 4, 4)] void main(uint3 dtid : SV_DispatchThreadID) {
	const int3 voxel = ClearMin.xyz + (int3)dtid;
	if (any(voxel >= ClearMax.xyz))
		return;
	const uint3 texel = VoxelTexel(voxel, (uint)ClearMin.w);
	Geometry[texel] = 0;
	Albedo[texel] = 0;
	Emissive[texel] = 0;
	// A region scrolled into view holds another place's light until its slab is relit.
	[branch] if (ClearMax.w)
	{
		[unroll] for (uint f = 0; f < 6; ++f)
			Radiance[uint3(texel.x + f * kVoxelDim, texel.yz)] = 0;
	}
}
