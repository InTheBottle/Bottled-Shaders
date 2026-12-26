// Drawcall Limit Fix. The positions of one vertex buffer of a deformed object for the ray scene (RayBodies.cpp): the bones blended as the
// vertex stages blend them (Lighting.hlsl, Effect.hlsl), or the uploaded positions of a face. They are in the space of the object's
// placement, so its instance places them like any other mesh.
//
// A tree's vertices sway as Lighting.hlsl's GetTreeShiftVector has them, before the bones. LOD land is lowered around the loaded cells
// as LodLandscape.hlsli does it.
//
// Only the native path has ray queries, so this shader builds with DXC alone.

#define DCLF_PULLED_VERTICES
#define SKINNED_OBJECT_PALETTES
#define DEVICE_REF_ASSUME_UNIFORM

#include "Common/DCLFPlacement.hlsli"
#include "Common/LinearDispatch.hlsli"
#include "Common/DCLFVertexPull.hlsli"

// Must match DeformJob in RayStructures.h.
cbuffer DeformJob : register(b0)
{
	uint2 Vertices;   // refs (Common/DeviceRef.hlsli)
	uint2 Stream;     // the object's float4 positions, or null
	uint2 Positions;  // out: float3 per vertex
	uint2 Layout;
	uint Stride;
	uint VertexCount;
	uint PalettesIndex;    // StructuredBuffer<float4>
	uint BoneFirst;        // the palette's first row
	uint BoneRows;         // 0: no bones
	uint PlacementsIndex;  // StructuredBuffer<DCLFPlacement>, by object slot
	uint Slot;
	uint WindIndex;     // StructuredBuffer<float4>: the trees' wind, three rows an entry. 0: none of its own
	float3 Eye;         // the drawing camera's
	uint ShadingIndex;  // StructuredBuffer<ShadingRow>, by object slot: the wind of a tree without an entry. 0: it does not sway
	uint Tree;          // its entry, and the listing the entry must be of
	uint Generation;
	uint Flags;         // kDeform*, and the object's row in the results
	uint ResultsIndex;  // RWStructuredBuffer<uint>: what is found instead of writing the pose. 0: it is written
	float4 Lowered;  // the loaded cells' centre and half extents
	uint OffsetsIndex;  // StructuredBuffer<OffsetRow>: the shapes a soft body plugin publishes. 0: none for this object
	uint ShapesIndex;   // with it: StructuredBuffer<ShadingRow>, whose row names the shape's
}

static const uint kDeformLowers = 1u << 0;
static const uint kDeformOtherWind = 1u << 1;
static const uint kDeformClear = 1u << 2;  // the results
static const uint kDeformWeigh = 1u << 3;  // how far bone weights are from summing to one, and the most of the wind a vertex takes. Else: how far the pose is from the positions
static const uint kDeformRowShift = 8;

// Must match BindlessShading in LightingConstants.h.
struct ShadingRow
{
	float4 Shading[4];
	float4 TreeParams;
	float4 WindTimers;
	uint4 LandscapeSeams[2];
};

// Mirrors SoftBody.hlsli's Row and flags.
struct OffsetRow
{
	uint4 A;
	uint4 B;
};
static const uint kHasVertices = 1u << 0;
static const uint kHasSurfaces = 1u << 4;

static StructuredBuffer<float4> DCLFPalettes = ResourceDescriptorHeap[PalettesIndex];

#include "Common/Skinned.hlsli"

static const uint kPositionBytes = 12;
static const uint kStreamBytes = 16;

// How far the wind moves a vertex along its normal (Lighting.hlsl, GetTreeShiftVector).
float Sway(float3 a_position, float a_weight)
{
	StructuredBuffer<ShadingRow> shading = ResourceDescriptorHeap[ShadingIndex];
	float4 params = shading[Slot].TreeParams;
	float2 timers = shading[Slot].WindTimers.xy;
	if (WindIndex != 0 && Generation != 0) {
		StructuredBuffer<float4> wind = ResourceDescriptorHeap[WindIndex];
		if (asuint(wind[Tree * 3 + 2].x) == Generation) {
			params = wind[Tree * 3];
			timers = wind[Tree * 3 + 1].xy;
		}
	}
	const float2 turns = float2(0.1f, 0.25f) * (params.w * params.y * timers.x) + dot(a_position, 1.0f) + ((Flags & kDeformOtherWind) ? 0.37f : 0.0f);
	const float2 waves = abs(2.0f * frac(0.5f + turns) - 1.0f);
	const float2 smoothed = waves * waves * (3.0f - 2.0f * waves);
	return (smoothed.x + 0.1f * smoothed.y) * params.z * a_weight;
}

// A vertex without weights is at the eye, wherever that goes, so it is no part of a shape.
static const float kLeastWeight = 0.5f;
float WeightSum(uint a_vertex)
{
	DCLFDrawVertexLayout = Layout;
	DCLFStream first = { Vertices, Stride };
	DCLFStream second = first;
	DCLFStreamsAt(a_vertex, first, second);
	return dot(DCLFPullHalf4(6, first, second), 1.0f);
}

float SwayWeight(uint a_vertex)
{
	DCLFDrawVertexLayout = Layout;
	DCLFStream first = { Vertices, Stride };
	DCLFStream second = first;
	DCLFStreamsAt(a_vertex, first, second);
	return DCLFPullUnorm4(5, 0, first, second).w;
}

float3 SoftBodyRestPosition(uint a_vertex) { return asfloat(DeviceLoad(uint3, DeviceRefAdd(Vertices, a_vertex * Stride))); }

float3 SoftBodyRotate(int2 a_rotation, float3 a_vector)
{
	float4 q = float4((a_rotation.x << 16) >> 16, a_rotation.x >> 16, (a_rotation.y << 16) >> 16, a_rotation.y >> 16);
	const float lengthSq = dot(q, q);
	if (lengthSq <= 0.0f)
		return a_vector;
	q *= rsqrt(lengthSq);
	const float3 t = 2.0f * cross(q.xyz, a_vector);
	return a_vector + q.w * t + cross(q.xyz, t);
}

// A vertex of a finer mesh, past the geometry's own. Mirrors SoftBody.hlsli's LoadBetween.
float3 SoftBodyOffsetBetween(uint a_vertex, float3x3 a_bones, OffsetRow a_shape, StructuredBuffer<OffsetRow> a_rows, uint a_count)
{
	const uint2 words = DeviceLoad(uint2, DeviceRefAdd(Vertices, (a_vertex + 1) * Stride - 8));
	const uint3 parents = uint3(words.x & 0xFFFF, words.x >> 16, words.y & 0xFFFF);
	const uint3 parts = uint3((words.y >> 16) & 31, (words.y >> 21) & 31, (words.y >> 26) & 31);
	if (any(parents >= a_shape.A.x) || parts.x + parts.y > parts.z || parts.z == 0)
		return 0.0f;
	const float3 share = float3(parts.x, parts.y, parts.z - parts.x - parts.y) / parts.z;
	const float3 origin = SoftBodyRestPosition(parents.x);
	float3 positions[3];
	float3 normals[3];
	float3 offset = 0.0f;
	float3 onTriangle = 0.0f;
	float curve = 0.0f;
	[unroll] for (uint i = 0; i < 3; ++i)
	{
		const uint vertexRow = a_shape.A.z + parents[i];
		const uint surfaceRow = a_shape.B.x + (parents[i] >> 3);
		OffsetRow vertex = (OffsetRow)0;
		if ((a_shape.A.y & kHasVertices) != 0 && vertexRow < a_count)
			vertex = a_rows[vertexRow];
		positions[i] = mul(a_bones, SoftBodyRestPosition(parents[i]) - origin) + asfloat(vertex.A.xyz);
		offset += share[i] * asfloat(vertex.A.xyz);
		onTriangle += share[i] * positions[i];
		normals[i] = 0.0f;
		if ((a_shape.A.y & kHasSurfaces) != 0 && surfaceRow < a_count) {
			const OffsetRow surfaces = a_rows[surfaceRow];
			const uint surface = (parents[i] & 4) != 0 ? surfaces.B[parents[i] & 3] : surfaces.A[parents[i] & 3];
			const float3 normal = SoftBodyRotate(asint(vertex.B.zw), mul(a_bones, (int3(surface << 24, surface << 16, surface << 8) >> 24) / 127.0f));
			const float lengthSq = dot(normal, normal);
			if (lengthSq > 0.0f) {
				normals[i] = normal * rsqrt(lengthSq);
				curve += share[i] * (surface >> 24) / 255.0f;
			}
		}
	}
	const float3 along = -asfloat(a_shape.B.y) * curve * share * float3(dot(onTriangle - positions[0], normals[0]), dot(onTriangle - positions[1], normals[1]), dot(onTriangle - positions[2], normals[2]));
	return offset + along.x * normals[0] + along.y * normals[1] + along.z * normals[2];
}

// How far a soft body plugin moves a vertex in the world. Mirrors SoftBody.hlsli's Load.
float3 SoftBodyOffset(uint a_vertex, float3x3 a_bones)
{
	StructuredBuffer<ShadingRow> shading = ResourceDescriptorHeap[ShapesIndex];
	StructuredBuffer<OffsetRow> rows = ResourceDescriptorHeap[OffsetsIndex];
	const uint shapeRow = asuint(shading[Slot].Shading[3].w);
	uint count, stride;
	rows.GetDimensions(count, stride);
	if (shapeRow == 0 || shapeRow >= count)
		return 0.0f;
	const OffsetRow shapeWords = rows[shapeRow];
	const uint4 shape = shapeWords.A;  // vertices, flags, first vertex row
	if (a_vertex >= shape.x)
		return SoftBodyOffsetBetween(a_vertex, a_bones, shapeWords, rows, count);
	const uint vertexRow = shape.z + a_vertex;
	if ((shape.y & kHasVertices) == 0 || vertexRow >= count)
		return 0.0f;
	return asfloat(rows[vertexRow].A.xyz);
}

float3 Deformed(uint a_vertex)
{
	DCLFDrawVertexLayout = Layout;
	DCLFStream first = { Vertices, Stride };
	DCLFStream second = first;
	if (!DeviceRefIsNull(Stream)) {
		second.address = Stream;
		second.stride = kStreamBytes;
	}
	DCLFStreamsAt(a_vertex, first, second);
	float4 position = float4(DCLFPullPosition(first, second).xyz, 1.0f);
	if (ShadingIndex != 0)
		position.xyz += (2.0f * DCLFPullUnorm4(3, 0, first, second).xyz - 1.0f) * Sway(position.xyz, DCLFPullUnorm4(5, 0, first, second).w);
	if (Flags & kDeformLowers) {
		StructuredBuffer<DCLFPlacement> placed = ResourceDescriptorHeap[PlacementsIndex];
		const DCLFPlacement land = placed[Slot];
		const float3 world = float3(dot(land.World[0], position), dot(land.World[1], position), dot(land.World[2], position));
		if (all(abs(world.xy - Lowered.xy) < Lowered.zw))
			position.z -= 230.0f + world.z / 1.0e9f;
	}
	if (!BoneRows)
		return position.xyz;
	const float4 weights = DCLFPullHalf4(6, first, second);
	precise int4 indices = 765.01.xxxx * DCLFPullUnorm4(6, 8, first, second);
	// Around the eye, as the vertex stages do: the weights need not sum to one, so the blend depends on its origin.
	const float3x4 bones = Skinned::GetBoneTransformMatrixBindless(BoneFirst, BoneRows, indices, Eye, weights);
	float3 blended = mul(bones, position);
	if (OffsetsIndex != 0)
		blended += SoftBodyOffset(a_vertex, (float3x3)bones);

	StructuredBuffer<DCLFPlacement> placements = ResourceDescriptorHeap[PlacementsIndex];
	const DCLFPlacement placement = placements[Slot];
	const float3 rows[3] = { placement.World[0].xyz, placement.World[1].xyz, placement.World[2].xyz };
	const float3 origin = float3(placement.World[0].w, placement.World[1].w, placement.World[2].w);
	const float3 offset = blended + (Eye - origin);
	const float3 inverse[3] = { cross(rows[1], rows[2]), cross(rows[2], rows[0]), cross(rows[0], rows[1]) };
	const float determinant = dot(rows[0], inverse[0]);
	return (inverse[0] * offset.x + inverse[1] * offset.y + inverse[2] * offset.z) / determinant;
}

[numthreads(64, 1, 1)] void main(uint3 a_thread : SV_DispatchThreadID) {
	const uint a_vertex = LinearThread(a_thread.xy, 64);
	if (a_vertex >= VertexCount)
		return;
	if (Flags & kDeformClear) {
		RWStructuredBuffer<uint> results = ResourceDescriptorHeap[ResultsIndex];
		results[a_vertex] = 0;
		return;
	}
	if (Flags & kDeformWeigh) {
		RWStructuredBuffer<uint> results = ResourceDescriptorHeap[ResultsIndex];
		const uint row = Flags >> kDeformRowShift;
		const float sum = BoneRows ? WeightSum(a_vertex) : 1.0f;
		if (sum >= kLeastWeight)
			InterlockedMax(results[row], asuint(abs(1.0f - sum)));
		if (ShadingIndex != 0)
			InterlockedMax(results[row + 1], asuint(SwayWeight(a_vertex)));
		return;
	}
	float3 position = Deformed(a_vertex);
	// A structure may only be refit while the same triangles are valid, and one with a NaN is not. An object scaled to nothing gets here.
	if (any(isnan(position)) || any(isinf(position)))
		position = 0.0f;
	if (ResultsIndex != 0) {
		if (BoneRows && WeightSum(a_vertex) < kLeastWeight)
			return;
		// How far apart they are in the world. The bits of floats that are not negative are in the floats' order.
		StructuredBuffer<DCLFPlacement> placements = ResourceDescriptorHeap[PlacementsIndex];
		const DCLFPlacement placement = placements[Slot];
		const float3 between = position - asfloat(DeviceLoadUniform(uint3, DeviceRefAdd(Positions, a_vertex * kPositionBytes)));
		const float off = length(float3(dot(placement.World[0].xyz, between), dot(placement.World[1].xyz, between), dot(placement.World[2].xyz, between)));
		RWStructuredBuffer<uint> results = ResourceDescriptorHeap[ResultsIndex];
		InterlockedMax(results[Flags >> kDeformRowShift], asuint(off));
		return;
	}
	DeviceStoreUniform(uint3, DeviceRefAdd(Positions, a_vertex * kPositionBytes), asuint(position));
}
