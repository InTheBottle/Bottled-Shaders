// Lists the voxel interior's surface sides (collect) and the neighbours each one's surface carries on into (links).

#include "Common/OrgResources.hlsli"

// SideStarts: per brick, the sides listed before its own
// OutSides: cell * kCellSides + side
// OutLinks: per listed side: bits 0-3 its neighbours, 4-7 the side read of each, 8-9 the axis it faces along
#define RC_SIDES_RESOURCES(X)                      \
	X(EXTERN, RCVoxelConstants, RCVoxels, 2)        \
	X(SRV, StructuredBuffer<uint>, BrickCoords, 0)  \
	X(SRV, StructuredBuffer<uint>, CellInfo, 1)     \
	X(SRV, Texture3D<uint>, BrickMap, 2)            \
	X(SRV, StructuredBuffer<uint>, SideStarts, 3)   \
	X(SRV, StructuredBuffer<uint>, Sides, 4)        \
	X(UAV, RWStructuredBuffer<uint>, OutSides, 0)   \
	X(UAV, RWStructuredBuffer<uint>, OutLinks, 1)
ORG_PUSH_BLOCK(RC_SIDES_RESOURCES(ORG_HANDLE))

#include "RadianceCascades/Voxels.hlsli"

RC_SIDES_RESOURCES(ORG_RESOURCE)

#include "RadianceCascades/VoxelGrid.hlsli"

groupshared uint gSides[kBrickCells];

[numthreads(kBrickCells, 1, 1)] void collect(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
	const uint cell = gid.x * kBrickCells + gi;
	const uint front = CellFront(CellInfo[cell]);
	const uint sides = front == 0 ? 0 : (TwoSided(front) ? 2 : 1);
	gSides[gi] = sides;
	GroupMemoryBarrierWithGroupSync();
	uint at = SideStarts[gid.x];
	[loop] for (uint before = 0; before < gi; ++before)
		at += gSides[before];
	[unroll] for (uint side = 0; side < kCellSides; ++side)
	{
		if (side < sides && at + side < SideCount)
			OutSides[at + side] = cell * kCellSides + side;
	}
}

// Whether an exposed voxel at one cell's border along an axis meets one of the next cell's, at most a layer apart along the axis they face.
bool Carries(uint exposed, uint next, uint facing, uint along, bool up)
{
	const uint a = Columns(exposed, facing);
	const uint b = Columns(next, facing);
	const uint shift = 1u << along;
	return ((up ? (a >> shift) & b : a & (b >> shift)) & LowLayer(along)) != 0;
}

[numthreads(kSideThreads, 1, 1)] void links(uint entry : SV_DispatchThreadID) {
	if (entry >= SideCount)
		return;
	const uint side = Sides[entry];
	const uint cell = side / kCellSides;
	const uint info = CellInfo[cell];
	const float3 n = SideNormal(CellFront(info), side % kCellSides);
	const uint axis = AlongAxis(n);
	uint links = 0;
	[branch] if (axis < 3)
	{
		links = axis << 8;
		const int3 at = CellCoord(BrickCoords[cell / kBrickCells], cell);
		const bool up = dot(n, AxisStep(axis)) > 0.0;
		const int3 ahead = up ? AxisStep(axis) : -AxisStep(axis);
		const uint exposed = Exposed(CellSolid(info), CellSolid(CellInfoAt(at + ahead)), axis, up);
		[unroll] for (uint k = 0; k < 4; ++k)
		{
			const uint along = (axis + 1 + (k >> 1)) % 3;
			const bool forward = (k & 1u) == 0;
			const int3 next = at + (forward ? AxisStep(along) : -AxisStep(along));
			const uint nextInfo = CellInfoAt(next);
			const uint nextFront = CellFront(nextInfo);
			const uint nextSide = SideFacing(nextFront, n);
			if (dot(SideNormal(nextFront, nextSide), n) > 0.9 && Carries(exposed, Exposed(CellSolid(nextInfo), CellSolid(CellInfoAt(next + ahead)), axis, up), axis, along, forward))
				links |= (1u << k) | (nextSide << (4 + k));
		}
	}
	OutLinks[entry] = links;
}
