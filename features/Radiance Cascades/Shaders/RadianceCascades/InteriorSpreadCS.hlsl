// Averages the light each side of the voxel interior gathered with the neighbours its surface carries on into (InteriorSidesCS), one round per dispatch.

#include "Common/OrgResources.hlsli"

// Source: RGB9E5, kCellSides per cell
#define RC_SPREAD_RESOURCES(X)                     \
	X(EXTERN, RCVoxelConstants, RCVoxels, 2)        \
	X(SRV, StructuredBuffer<uint>, BrickCoords, 0)  \
	X(SRV, StructuredBuffer<uint>, CellInfo, 1)     \
	X(SRV, Texture3D<uint>, BrickMap, 2)            \
	X(SRV, StructuredBuffer<uint>, Sides, 4)        \
	X(SRV, StructuredBuffer<uint>, Links, 5)        \
	X(SRV, StructuredBuffer<uint>, Source, 6)       \
	X(UAV, RWStructuredBuffer<uint>, Output, 0)
ORG_PUSH_BLOCK(RC_SPREAD_RESOURCES(ORG_HANDLE))

#include "RadianceCascades/Interior.hlsli"
#include "RadianceCascades/Voxels.hlsli"

RC_SPREAD_RESOURCES(ORG_RESOURCE)

#include "RadianceCascades/VoxelGrid.hlsli"

[numthreads(kSideThreads, 1, 1)] void main(uint entry : SV_DispatchThreadID) {
	if (entry >= SideCount)
		return;
	const uint side = Sides[entry];
	const uint links = Links[entry];
	uint packed = Source[side];
	[branch] if ((links & 15u) != 0)
	{
		const uint cell = side / kCellSides;
		const int3 at = CellCoord(BrickCoords[cell / kBrickCells], cell);
		float3 sum = UnpackRadiance(packed);
		[unroll] for (uint k = 0; k < 4; ++k)
		{
			[branch] if (links & (1u << k))
			{
				const int3 along = AxisStep(((links >> 8) + 1 + (k >> 1)) % 3);
				uint next;
				FindCell(at + ((k & 1u) == 0 ? along : -along), next);
				sum += UnpackRadiance(Source[next * kCellSides + ((links >> (4 + k)) & 1u)]);
			}
		}
		packed = PackRadiance(sum / (1.0 + countbits(links & 15u)));
	}
	Output[side] = packed;
}
