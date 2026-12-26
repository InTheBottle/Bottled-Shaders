#include "Common/OrgResources.hlsli"

// Turns the light each of a column's slices holds into the light up to it (ISVolumetricLightingInteriorCS writes the slices).
#define VL_RAYMARCH_RESOURCES(X) \
	X(UAV, RWTexture3D<float>, DensityRW, 0)
ORG_PUSH_BLOCK(VL_RAYMARCH_RESOURCES(ORG_HANDLE))
VL_RAYMARCH_RESOURCES(ORG_RESOURCE)

[numthreads(32, 32, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	uint width, height, depth;
	DensityRW.GetDimensions(width, height, depth);
	float accumulated = DensityRW[uint3(dispatchID.xy, 0)];
	[loop] for (uint slice = 1; slice < depth; ++slice)
	{
		accumulated += DensityRW[uint3(dispatchID.xy, slice)];
		DensityRW[uint3(dispatchID.xy, slice)] = accumulated;
	}
}
