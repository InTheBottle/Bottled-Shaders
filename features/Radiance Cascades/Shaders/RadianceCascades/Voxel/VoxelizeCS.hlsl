// One thread per tri of this frame's triangle batch (landscape and models the stamp path cannot hold): each item is one mesh voxelized into one box of one level.

#include "RadianceCascades/Voxel/VoxelWrite.hlsli"

struct VoxelItem
{
	float4 Transform[3];  // rows of rotation times scale, translation in w
	int4 BoxMin;          // w: level
	int4 BoxMax;
	uint VertexOffset;
	uint IndexOffset;
	uint Stride;
	uint Flags;
	uint UVOffset;
	uint ColorOffset;
	uint LandOffset;
	uint TriangleStart;
	uint TriangleCount;
	uint NormalOffset;
	uint ThumbSlot;
	uint Pad;
	uint4 TextureSlots;  // six 16-bit slots in Averages
	float4 Emissive;
};

StructuredBuffer<VoxelItem> Items : register(t0);
ByteAddressBuffer Vertices : register(t1);
ByteAddressBuffer Indices : register(t2);
StructuredBuffer<uint> Averages : register(t3);
StructuredBuffer<uint> Thumbs : register(t4);

static const uint kMaxColumns = 4096;

uint FindItem(uint tri)
{
	uint lo = 0;
	uint hi = ItemCount - 1;
	[loop] while (lo < hi)
	{
		const uint mid = (lo + hi + 1) / 2;
		if (Items[mid].TriangleStart <= tri)
			lo = mid;
		else
			hi = mid - 1;
	}
	return lo;
}

uint LoadIndex(VoxelItem item, uint i)
{
	const uint address = item.IndexOffset + i * 2;
	const uint word = Indices.Load(address & ~3u);
	return (address & 2) ? word >> 16 : word & 0xFFFF;
}

float3 Rotate(VoxelItem item, float3 v)
{
	return float3(dot(item.Transform[0].xyz, v), dot(item.Transform[1].xyz, v), dot(item.Transform[2].xyz, v));
}

float4 TextureAverage(VoxelItem item, uint i)
{
	const uint slot = (item.TextureSlots[i / 2] >> (16 * (i % 2))) & 0xFFFF;
	return UnpackRGBA8(Averages[slot]);
}

float3 SwizzleAxis(float3 v, uint axis)
{
	return axis == 0 ? v.yzx : (axis == 1 ? v.zxy : v.xyz);
}

int3 SwizzleAxis(int3 v, uint axis)
{
	return axis == 0 ? v.yzx : (axis == 1 ? v.zxy : v.xyz);
}

int3 UnswizzleAxis(int3 v, uint axis)
{
	return axis == 0 ? v.zxy : (axis == 1 ? v.yzx : v.xyz);
}

[numthreads(64, 1, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint tri = dtid.x;
	if (tri >= WorkCount || ItemCount == 0)
		return;
	const VoxelItem item = Items[FindItem(tri)];
	const uint local = tri - item.TriangleStart;
	if (local >= item.TriangleCount)
		return;
	const uint level = (uint)item.BoxMin.w;
	const float rcpSize = 1.0 / VoxelSize(level);
	const float3 translate = float3(item.Transform[0].w, item.Transform[1].w, item.Transform[2].w);

	uint base[3];
	float3 p[3];
	[unroll] for (uint k = 0; k < 3; ++k)
	{
		base[k] = item.VertexOffset + LoadIndex(item, local * 3 + k) * item.Stride;
		p[k] = (Rotate(item, asfloat(Vertices.Load3(base[k]))) + translate) * rcpSize;
	}

	float3 n = cross(p[1] - p[0], p[2] - p[0]);
	const float area = length(n);
	if (!(area > 1e-12))
		return;
	n /= area;

	uint faces;
	if (item.Flags & kItemNormals) {
		float3 vertexNormal = 0;
		[unroll] for (uint k = 0; k < 3; ++k)
			vertexNormal += UnpackRGBA8(Vertices.Load(base[k] + item.NormalOffset)).xyz * 2.0 - 1.0;
		vertexNormal = Rotate(item, vertexNormal);
		faces = FaceBits(dot(n, vertexNormal) < 0 ? -n : n);
		if (item.Flags & kItemTwoSided)
			faces |= MirrorFaces(faces);
	} else {
		faces = FaceBits(n) | FaceBits(-n);
	}

	float4 colour = 1;
	if (item.Flags & kItemColors) {
		colour = 0;
		[unroll] for (uint k = 0; k < 3; ++k)
			colour += UnpackRGBA8(Vertices.Load(base[k] + item.ColorOffset)) / 3.0;
	}

	float3 albedo;
	float alpha = 1.0;
	if (item.Flags & kItemLandscape) {
		float4 w1 = 0;
		float2 w2 = 0;
		[unroll] for (uint k = 0; k < 3; ++k)
		{
			const uint2 weights = Vertices.Load2(base[k] + item.LandOffset);
			w1 += UnpackRGBA8(weights.x);
			w2 += UnpackRGBA8(weights.y).xy;
		}
		const float total = max(dot(w1, 1.0) + w2.x + w2.y, 1e-4);
		albedo = (w1.x * TextureAverage(item, 0).rgb + w1.y * TextureAverage(item, 1).rgb + w1.z * TextureAverage(item, 2).rgb +
					 w1.w * TextureAverage(item, 3).rgb + w2.x * TextureAverage(item, 4).rgb + w2.y * TextureAverage(item, 5).rgb) /
		         total;
	} else if (item.Flags & kItemAtlas) {
		float2 uv = 0;
		[unroll] for (uint k = 0; k < 3; ++k)
		{
			const uint packed = Vertices.Load(base[k] + item.UVOffset);
			uv += float2(f16tof32(packed), f16tof32(packed >> 16)) / 3.0;
		}
		const float4 texel = UnpackRGBA8(Thumbs[ThumbIndex(item.ThumbSlot, uv)]);
		albedo = texel.rgb;
		alpha = texel.a;
	} else {
		const float4 average = TextureAverage(item, 0);
		albedo = average.rgb;
		alpha = average.a;
	}
	albedo *= colour.rgb;

	float3 emissive = item.Emissive.rgb;
	if (item.Flags & kItemGlowTexture)
		emissive *= TextureAverage(item, 1).rgb;
	const bool glow = (item.Flags & kItemGlow) != 0;
	if (glow) {
		const float4 source = TextureAverage(item, 0);
		emissive *= source.rgb * source.a * colour.rgb * colour.a;
	}
	const bool emits = any(emissive > 1e-3);
	if (glow && !emits)
		return;
	uint opacity = kVoxelOpacity;
	if (!glow && (item.Flags & kItemAlphaCoverage) && !CutoutOpacity(opacity, alpha))
		return;
	const uint bits = glow ? kVoxelGlow : (faces | opacity | ((item.Flags & kItemFoliage) ? kVoxelFoliage : 0));

	const float3 an = abs(n);
	const uint axis = an.x >= an.y && an.x >= an.z ? 0 : (an.y >= an.z ? 1 : 2);
	const float3 q0 = SwizzleAxis(p[0], axis);
	const float3 q1 = SwizzleAxis(p[1], axis);
	const float3 q2 = SwizzleAxis(p[2], axis);
	const float3 sn = SwizzleAxis(n, axis);
	const int3 boxMin = SwizzleAxis(item.BoxMin.xyz, axis);
	const int3 boxMax = SwizzleAxis(item.BoxMax.xyz, axis);

	const int2 cellMin = max((int2)floor(min(q0.xy, min(q1.xy, q2.xy))), boxMin.xy);
	const int2 cellMax = min((int2)floor(max(q0.xy, max(q1.xy, q2.xy))), boxMax.xy - 1);
	if (any(cellMax < cellMin))
		return;
	const float depthLo = min(q0.z, min(q1.z, q2.z));
	const float depthHi = max(q0.z, max(q1.z, q2.z));

	const float2 corners[3] = { q0.xy, q1.xy, q2.xy };
	const float winding = (q1.x - q0.x) * (q2.y - q0.y) - (q1.y - q0.y) * (q2.x - q0.x) >= 0 ? 1.0 : -1.0;
	const float2 slope = -sn.xy / sn.z;

	uint columns = 0;
	[loop] for (int v = cellMin.y; v <= cellMax.y; ++v)
	{
		[loop] for (int u = cellMin.x; u <= cellMax.x; ++u)
		{
			if (++columns > kMaxColumns)
				return;
			const float2 cell = float2(u, v);
			bool overlaps = true;
			[unroll] for (uint e = 0; e < 3; ++e)
			{
				const float2 a = corners[e];
				const float2 d = corners[(e + 1) % 3] - a;
				const float2 gradient = winding * float2(-d.y, d.x);
				const float2 corner = cell + float2(gradient.x > 0 ? 1 : 0, gradient.y > 0 ? 1 : 0);
				overlaps = overlaps && winding * (d.x * (corner.y - a.y) - d.y * (corner.x - a.x)) >= 0;
			}
			if (!overlaps)
				continue;
			const float2 offset = cell - q0.xy;
			const float depth00 = q0.z + dot(slope, offset);
			const float lo = clamp(depth00 + min(slope.x, 0) + min(slope.y, 0), depthLo, depthHi);
			const float hi = clamp(depth00 + max(slope.x, 0) + max(slope.y, 0), depthLo, depthHi);
			const int w0 = max((int)floor(lo), boxMin.z);
			const int w1 = min((int)floor(hi), boxMax.z - 1);
			for (int w = w0; w <= w1; ++w) {
				WriteVoxel(VoxelTexel(UnswizzleAxis(int3(u, v, w), axis), level), bits, albedo, !glow, emissive, emits);
			}
		}
	}
}
