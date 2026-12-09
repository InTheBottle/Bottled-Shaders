// World-space voxel clipmap of the loaded scene, voxelized from the engine's mesh buffers; sizes mirror VoxelScene.h.

#ifndef RC_VOXEL_HLSLI
#define RC_VOXEL_HLSLI

static const uint kVoxelLevels = 6;
static const int kVoxelDim = 64;
static const float kVoxelSize0 = 32.0;

static const uint kVoxelFaceMask = 0x3Fu;  // +X -X +Y -Y +Z -Z: directions the voxel's surfaces face
static const uint kVoxelFoliage = 1u << 6;
static const uint kVoxelGlow = 1u << 7;

// The engine's only general input layout (140e4bf20) reads POSITION as float4 at offset 0 and both landscape weight sets as R8G8B8A8_UNORM at the LANDDATA offset and 4 past it.
static const uint kItemNormals = 1u << 1;
static const uint kItemColors = 1u << 2;
static const uint kItemLandscape = 1u << 3;
static const uint kItemFoliage = 1u << 4;
static const uint kItemGlow = 1u << 5;
static const uint kItemGlowTexture = 1u << 6;
static const uint kItemAtlas = 1u << 7;  // colour from the diffuse thumbnail at the triangle's or cell's UV

static const uint kThumbSize = 64;

static const float kEmissiveMax = 64.0;

static const int kLightSlabDepth = 32;  // z voxels of one level lit per dispatch
static const uint kLightSun = 1u;        // the directional light lights the voxels (any worldspace)
static const uint kLightSky = 2u;        // the ambient is the sky's, shadowed by sky rays; otherwise it lights every face unshadowed
static const uint kMaxEmitters = 8;
static const float kEmitterMaxLuminance = 8.0;  // mirrors CascadeCS kMaxSampleLuminance, so an emitter lights as brightly as the screen trace sees it

cbuffer VoxelCB : register(b0)
{
	int4 LevelOrigin[kVoxelLevels];  // lowest voxel of each level's window
	int4 ClearMin;                   // xyz first voxel, w level
	int4 ClearMax;                   // xyz past the last voxel
	uint ItemCount;
	uint WorkCount;  // triangles or stamp entries in this dispatch
	uint TextureSlot;
	uint DebugMode;
	float2 DebugNDCToViewMul;
	float2 DebugNDCToViewAdd;
	uint2 DebugSize;
	uint DebugBehind;
	float AmbientScale;  // share of the game's ambient lighting the voxels; mirrors the cascades' AmbientBounce
	uint LightLevel;
	uint LightSlice;
	uint LightCount;  // Light Limit Fix lights bound at t3
	uint LightFlags;
	float4 EmitterSphere[kMaxEmitters];  // absolute world centre, radius
	float4 EmitterColor[kMaxEmitters];   // emissive colour in scene encoding
	uint EmitterCount;
	uint3 EmitterPad;
};

float VoxelSize(uint level)
{
	return kVoxelSize0 * (float)(1u << level);
}

uint3 VoxelTexel(int3 voxel, uint level)
{
	return uint3(voxel & (kVoxelDim - 1)) + uint3(0, 0, level * kVoxelDim);
}

bool InWindow(int3 voxel, uint level)
{
	const int3 offset = voxel - LevelOrigin[level].xyz;
	return all(offset >= 0) && all(offset < kVoxelDim);
}

float4 UnpackRGBA8(uint p)
{
	return float4(p & 0xFF, (p >> 8) & 0xFF, (p >> 16) & 0xFF, p >> 24) / 255.0;
}

uint ThumbIndex(uint slot, float2 uv)
{
	const uint2 texel = min((uint2)(frac(uv) * kThumbSize), kThumbSize - 1);
	return slot * kThumbSize * kThumbSize + texel.y * kThumbSize + texel.x;
}

uint PackRGBA8(float4 v)
{
	const uint4 q = (uint4)(saturate(v) * 255.0 + 0.5);
	return q.x | (q.y << 8) | (q.z << 16) | (q.w << 24);
}

uint PackEmissive(float3 e)
{
	const uint3 q = (uint3)(saturate(log2(1.0 + max(e, 0)) / log2(1.0 + kEmissiveMax)) * 1023.0 + 0.5);
	return q.x | (q.y << 10) | (q.z << 20);
}

float3 UnpackEmissive(uint p)
{
	const float3 q = float3(p & 1023, (p >> 10) & 1023, (p >> 20) & 1023) / 1023.0;
	return exp2(q * log2(1.0 + kEmissiveMax)) - 1.0;
}

#endif
