// Points the brick map at every brick's slot and empties the slots that are new to theirs; one group per slot, one thread per cell.

#include "Common/OrgResources.hlsli"

#define RC_PLACE_RESOURCES(X)                        \
	X(EXTERN, RCVoxelConstants, RCVoxels, 2)          \
	X(SRV, StructuredBuffer<uint>, BrickCoords, 0)    \
	X(UAV, RWTexture3D<uint>, OutBrickMap, 0)         \
	X(UAV, RWStructuredBuffer<uint>, CellBounce, 1)   \
	X(UAV, RWStructuredBuffer<uint>, BrickLights, 2)
ORG_PUSH_BLOCK(RC_PLACE_RESOURCES(ORG_HANDLE))

#include "RadianceCascades/Voxels.hlsli"

RC_PLACE_RESOURCES(ORG_RESOURCE)

[numthreads(kBrickCells, 1, 1)] void main(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
	const uint slot = gid.x;
	const uint packed = BrickCoords[slot];
	if (packed == kNoBrick)
		return;
	if (gi == 0)
		OutBrickMap[UnpackBrick(packed)] = slot + 1;
	if ((packed & kFreshBrick) == 0)
		return;
	[unroll] for (uint side = 0; side < kCellSides; ++side)
		CellBounce[(slot * kBrickCells + gi) * kCellSides + side] = 0;
	if (gi < kBrickLights)
		BrickLights[slot * kBrickLights + gi] = 0;
}
