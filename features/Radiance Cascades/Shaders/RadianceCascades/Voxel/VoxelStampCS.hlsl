// One thread per cached surface cell of this frame's instances: each item stamps one model's cells for one level into one box.

#include "RadianceCascades/Voxel/VoxelWrite.hlsli"

struct StampItem
{
	float4 Transform[3];  // rows of rotation times scale, translation in w
	int4 BoxMin;          // w: level
	int4 BoxMax;
	float4 Origin;  // xyz: object-space corner of the model's cell grid, w: cell size in object units
	uint EntryOffset;
	uint EntryStart;
	uint EntryCount;
	uint Flags;
	uint DiffuseSlot;
	uint GlowSlot;
	uint ThumbSlot;
	uint Pad;
	float4 Emissive;
};

StructuredBuffer<StampItem> Items : register(t0);
StructuredBuffer<uint2> Entries : register(t1);
StructuredBuffer<uint> Averages : register(t3);
StructuredBuffer<uint> Thumbs : register(t4);

// Half of each cell's world box is shrunk to this share so a cell straddling a voxel face marks one side only, while cells one apart still leave no gap.
static const float kStampShrink = 0.75;
static const int kMaxSpan = 4;

uint FindItem(uint index)
{
	uint lo = 0;
	uint hi = ItemCount - 1;
	[loop] while (lo < hi)
	{
		const uint mid = (lo + hi + 1) / 2;
		if (Items[mid].EntryStart <= index)
			lo = mid;
		else
			hi = mid - 1;
	}
	return lo;
}

[numthreads(64, 1, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint index = dtid.x;
	if (index >= WorkCount || ItemCount == 0)
		return;
	const StampItem item = Items[FindItem(index)];
	const uint local = index - item.EntryStart;
	if (local >= item.EntryCount)
		return;
	const uint level = (uint)item.BoxMin.w;
	[branch] if (item.Flags & kItemSubVoxel)
	{
		const int3 voxel = (int3)floor(item.Origin.xyz / VoxelSize(level));
		const float4 diffuse = UnpackRGBA8(Averages[item.DiffuseSlot]);
		float3 glowEmissive = item.Emissive.rgb * diffuse.rgb * ((item.Flags & kItemGlow) ? diffuse.a : 1.0);
		if (item.Flags & kItemGlowTexture)
			glowEmissive *= UnpackRGBA8(Averages[item.GlowSlot]).rgb;
		if (all(voxel >= item.BoxMin.xyz) && all(voxel < item.BoxMax.xyz) && any(glowEmissive > 1e-3))
			WriteVoxel(VoxelTexel(voxel, level), kVoxelGlow, 0, false, glowEmissive, true);
		return;
	}
	const uint2 entry = Entries[item.EntryOffset + local];
	const float3 cell = float3(entry.x & 1023u, (entry.x >> 10) & 1023u, (entry.x >> 20) & 1023u);
	uint objectFaces = entry.y & kVoxelFaceMask;
	if (item.Flags & kItemTwoSided)
		objectFaces |= MirrorFaces(objectFaces);

	const float rcpSize = 1.0 / VoxelSize(level);
	const float3x3 m = float3x3(item.Transform[0].xyz, item.Transform[1].xyz, item.Transform[2].xyz);
	const float3 translate = float3(item.Transform[0].w, item.Transform[1].w, item.Transform[2].w);
	const float3 centre = mul(m, item.Origin.xyz + (cell + 0.5) * item.Origin.w) + translate;
	const float3 reach = 0.5 * kStampShrink * item.Origin.w * float3(dot(abs(m[0]), 1.0), dot(abs(m[1]), 1.0), dot(abs(m[2]), 1.0));
	const int3 lo = max((int3)floor((centre - reach) * rcpSize), item.BoxMin.xyz);
	const int3 hi = min(min((int3)floor((centre + reach) * rcpSize), item.BoxMax.xyz - 1), lo + kMaxSpan - 1);
	if (any(hi < lo))
		return;

	uint faces = 0;
	[unroll] for (uint k = 0; k < 3; ++k)
	{
		const float3 axis = normalize(float3(m[0][k], m[1][k], m[2][k]));
		if (objectFaces & (1u << (2 * k)))
			faces |= FaceBits(axis);
		if (objectFaces & (2u << (2 * k)))
			faces |= FaceBits(-axis);
	}

	// Atlas models carry each cell's UV in place of its vertex colour.
	const bool atlas = (item.Flags & kItemAtlas) != 0;
	const float3 colour = (item.Flags & kItemColors) ? float3((entry.y >> 8) & 0xFF, (entry.y >> 16) & 0xFF, entry.y >> 24) / 255.0 : 1.0;
	const float2 uv = float2((entry.y >> 8) & 4095u, entry.y >> 20) / 4096.0;
	const float4 diffuse = UnpackRGBA8(atlas ? Thumbs[ThumbIndex(item.ThumbSlot, uv)] : Averages[item.DiffuseSlot]);
	const float3 albedo = diffuse.rgb * colour;
	float3 emissive = item.Emissive.rgb;
	if (item.Flags & kItemGlowTexture)
		emissive *= UnpackRGBA8(Averages[item.GlowSlot]).rgb;
	const bool glow = (item.Flags & kItemGlow) != 0;
	if (glow)
		emissive *= diffuse.rgb * diffuse.a * colour;
	const bool emits = any(emissive > 1e-3);
	if (glow && !emits)
		return;
	// Coverage thins only coarse voxels, where a pole or fence fills a sliver; at level 0 a misjudged wall would leak between rooms.
	uint opacity = level == 0 ? kVoxelOpacity : OpacityBits((entry.y >> 6) & 3u);
	if ((item.Flags & kItemAlphaCoverage) && !CutoutOpacity(opacity, diffuse.a))
		return;
	const uint bits = glow ? kVoxelGlow : (faces | opacity | ((item.Flags & kItemFoliage) ? kVoxelFoliage : 0));

	[loop] for (int z = lo.z; z <= hi.z; ++z)
	{
		[loop] for (int y = lo.y; y <= hi.y; ++y)
		{
			[loop] for (int x = lo.x; x <= hi.x; ++x)
				WriteVoxel(VoxelTexel(int3(x, y, z), level), bits, albedo, !glow, emissive, emits);
		}
	}
}
