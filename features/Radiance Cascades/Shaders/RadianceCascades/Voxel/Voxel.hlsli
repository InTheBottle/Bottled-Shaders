// World-space voxel clipmap of the loaded scene, voxelized from the engine's mesh buffers; sizes mirror VoxelScene.h.

#ifndef RC_VOXEL_HLSLI
#define RC_VOXEL_HLSLI

static const uint kVoxelLevels = 6;
static const int kVoxelDim = 64;
static const float kVoxelSize0 = 32.0;

static const uint kVoxelFaceMask = 0x3Fu;  // +X -X +Y -Y +Z -Z: directions the voxel's surfaces face
static const uint kVoxelFoliage = 1u << 6;
static const uint kVoxelGlow = 1u << 7;
static const uint kVoxelLit = 1u << 8;  // radiance matches the voxel's current contents
static const uint kVoxelOpacityShift = 9;
static const uint kVoxelOpacity = 7u << kVoxelOpacityShift;  // thermometer bits, so OR over meshes keeps the most opaque: (1 + bits set) / 4 of light stopped
static const uint kVoxelContents = kVoxelFaceMask | kVoxelFoliage | kVoxelGlow | kVoxelOpacity;
static const uint kVoxelStale = 1u << 12;     // a lit voxel found empty by one relight while it still kept old contents; the next relight empties it
static const uint kVoxelPreviousShift = 16;  // a lit voxel cleared to be restamped keeps its contents here, so restamping the same surfaces keeps its light

// The engine's only general input layout (140e4bf20) reads POSITION as float4 at offset 0 and both landscape weight sets as R8G8B8A8_UNORM at the LANDDATA offset and 4 past it.
static const uint kItemNormals = 1u << 1;
static const uint kItemColors = 1u << 2;
static const uint kItemLandscape = 1u << 3;
static const uint kItemFoliage = 1u << 4;
static const uint kItemGlow = 1u << 5;
static const uint kItemGlowTexture = 1u << 6;
static const uint kItemAtlas = 1u << 7;     // colour from the diffuse thumbnail at the triangle's or cell's UV
static const uint kItemSubVoxel = 1u << 8;  // emitter below this level's voxel size: one coverage-scaled glow voxel at Origin.xyz
static const uint kItemTwoSided = 1u << 9;  // drawn from both sides (leaf cards, banners): every surface faces both ways
static const uint kItemAlphaCoverage = 1u << 10;  // LOD cut by alpha test: the texture's alpha thins its opacity

uint MirrorFaces(uint faces)
{
	return ((faces & 0x15u) << 1) | ((faces & 0x2Au) >> 1);
}

static const uint kThumbSize = 64;

static const float kEmissiveMax = 64.0;

static const int kReadMargin = 8;       // window-edge voxels traces leave to the next level; mirrors VoxelScene kScrollStep
static const uint kLightSun = 1u;        // the directional light lights the voxels
static const uint kLightSky = 2u;        // the ambient is the sky's, shadowed by sky rays; otherwise it lights every face unshadowed
static const uint kLightSunShadow = 4u;  // the directional light is shadowed by voxel rays; an interior cell's directional is unshadowed, as Lighting.hlsl draws it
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
	uint LightPeriod;       // frames between relights of a lit voxel, spread over voxels so no region steps at once
	uint LightFreshPeriod;  // frames between relight chances of a voxel whose contents changed
	uint LightCount;  // Light Limit Fix lights bound at t3
	uint LightFlags;
	float4 EmitterSphere[kMaxEmitters];  // absolute world centre, radius
	float4 EmitterColor[kMaxEmitters];   // rgb emissive colour in scene encoding, w bits: diffuse | glow average slot << 16
	uint EmitterCount;
	uint LightFrame;
	float LightBlend;  // share of a lit voxel's radiance replaced per update
	float Bounce;  // share of a voxel's gathered voxel light it sends on; mirrors PrepCS MultiBounce times the cascades' Strength
	float4 EmitterWeights[kMaxEmitters / 4];  // fade of each emitter as it joins or leaves the set
	float4 TraceCamera;                       // absolute camera position the windows were placed round
	float4 EmitterGains[kMaxEmitters / 4];    // live emissive over the stamped EmitterColor, as controllers animate it
};

float EmitterWeight(uint i)
{
	return EmitterWeights[i >> 2][i & 3];
}

float EmitterGain(uint i)
{
	return EmitterGains[i >> 2][i & 3];
}

// A lit voxel cleared for restamping keeps its old contents above kVoxelPreviousShift until relit, so traces never see a hole while a restamp spans frames.
uint TraceGeometry(uint geometry)
{
	return (geometry & kVoxelLit) ? geometry | ((geometry >> kVoxelPreviousShift) & kVoxelContents) : geometry;
}

uint OpacityBits(uint step)
{
	return ((1u << step) - 1u) << kVoxelOpacityShift;
}

// Scales opacity bits by the share alpha of a cut-out surface draws; false when under an eighth is left, so the voxel stays open.
bool CutoutOpacity(inout uint opacity, float alpha)
{
	const float covered = 0.25 * (1.0 + countbits(opacity & kVoxelOpacity)) * alpha;
	opacity = OpacityBits((uint)clamp(ceil(covered * 4.0) - 1.0, 0.0, 3.0));
	return covered >= 0.125;
}

float VoxelOpacity(uint geometry)
{
	return 0.25 * (1.0 + countbits(geometry & kVoxelOpacity));
}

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

bool InReadWindow(int3 voxel, uint level)
{
	const int margin = level + 1 < kVoxelLevels ? kReadMargin : 0;
	const int3 offset = voxel - LevelOrigin[level].xyz;
	return all(offset >= margin) && all(offset < kVoxelDim - margin);
}

static const float kTraceReach = 20.0;  // voxels round the camera inside every level's read window: the camera sits within half a scroll step of its centre
static const float kTraceBlend = 4.0;   // voxels inside that reach over which traces hand over to the next level, dithered so the switch follows the camera smoothly

// Whether a trace at p reads this level, by distance from the camera rather than the window, which jumps a scroll step at a time.
bool InTraceReach(float3 p, int3 voxel, uint level, float dither)
{
	const float3 d = abs(p - TraceCamera.xyz) / VoxelSize(level);
	return (level + 1 >= kVoxelLevels || max(d.x, max(d.y, d.z)) < kTraceReach - kTraceBlend * dither) && InReadWindow(voxel, level);
}

float TraceDither(float3 origin, float3 dir)
{
	const uint3 h = asuint(origin) ^ (asuint(dir) >> 7);
	uint x = h.x * 0x8da6b343u ^ h.y * 0xd8163841u ^ h.z * 0xcb1ab31fu;
	x ^= x >> 16;
	x *= 0x7feb352du;
	x ^= x >> 15;
	x *= 0x846ca68bu;
	x ^= x >> 16;
	return (x >> 8) * (1.0 / 16777216.0);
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

uint PackVoxelRadiance(float3 c)
{
	const uint3 h = f32tof16(clamp(c, 0.0, 65000.0));
	return ((h.x >> 4) & 0x7FFu) | (((h.y >> 4) & 0x7FFu) << 11) | (((h.z >> 5) & 0x3FFu) << 22);
}

float3 UnpackVoxelRadiance(uint p)
{
	return f16tof32(uint3((p & 0x7FFu) << 4, ((p >> 11) & 0x7FFu) << 4, (p >> 22) << 5));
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
