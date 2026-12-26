// The voxel interior's surface colours: averageTexture averages one diffuse or glow texture a group, cells gives every cell its mesh's colour times its vertex colour.

#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

// CellInstance: instance + 1 of the mesh covering the cell, 0 none
// CellTint: averaged vertex colour, RGB9E5
// CellAlbedo: RGB9E5, 0 for no surface
// CellInfo: takes the cell's cutout opening
#define RC_CELLS_RESOURCES(X)                            \
	X(SHARED, ConstantBuffer, Shared, 0)                  \
	X(EXTERN, RCVoxelConstants, RCVoxels, 2)              \
	X(SRV, StructuredBuffer<TextureJob>, TextureJobs, 0)  \
	X(SRV, StructuredBuffer<uint>, CellInstance, 1)       \
	X(SRV, StructuredBuffer<uint>, CellTint, 2)           \
	X(SRV, StructuredBuffer<uint>, InstanceTexture, 3)    \
	X(UAV, RWStructuredBuffer<float4>, TextureAlbedo, 0)  \
	X(UAV, RWStructuredBuffer<uint>, CellAlbedo, 1)       \
	X(UAV, RWStructuredBuffer<uint>, CellInfo, 2)
ORG_PUSH_BLOCK(RC_CELLS_RESOURCES(ORG_HANDLE))

#include "Common/ColorManagement.hlsli"
#include "RadianceCascades/Interior.hlsli"
#include "RadianceCascades/Voxels.hlsli"

struct TextureJob
{
	uint descriptor;  // the texture's place in the descriptor heap
	uint index;       // its row in TextureAlbedo
	uint flags;       // bit 0 true pbr, bit 1 glow map, bits 8-15 the alpha test's reference
	uint _pad;
};

RC_CELLS_RESOURCES(ORG_RESOURCE)

#if !defined(CS_ORG_BINDLESS)
Texture2D<float4> BoundDiffuse : register(t4);
#endif

static const uint kAverageSamples = 16;  // per axis, for a texture without a small mip
static const uint kCoverageSize = 64;    // mip the alpha test share is read from

// Share of the texture the alpha test keeps (Lighting.hlsl discards below AlphaTestRef); 1 without a test.
float AlphaCoverage(Texture2D<float4> diffuse, uint flags, uint levels)
{
	const uint ref = (flags >> 8) & 255u;
	if (ref == 0) {
		return 1.0;
	}
	uint width;
	uint height;
	uint count;
	uint mip = 0;
	diffuse.GetDimensions(0, width, height, count);
	[loop] while (mip + 1 < levels && max(width, height) > kCoverageSize)
	{
		++mip;
		diffuse.GetDimensions(mip, width, height, count);
	}
	const uint sx = min(width, kAverageSamples);
	const uint sy = min(height, kAverageSamples);
	uint kept = 0;
	[loop] for (uint y = 0; y < sy; ++y)
	{
		[loop] for (uint x = 0; x < sx; ++x)
		{
			kept += diffuse.Load(int3(x * width / sx, y * height / sy, mip)).a * 255.0 >= (float)ref ? 1u : 0u;
		}
	}
	return kept / (float)(sx * sy);
}

[numthreads(1, 1, 1)] void averageTexture(uint3 gid : SV_GroupID) {
	const TextureJob job = TextureJobs[gid.x];
#if defined(CS_ORG_BINDLESS)
	const Texture2D<float4> diffuse = ResourceDescriptorHeap[job.descriptor];
#else
	const Texture2D<float4> diffuse = BoundDiffuse;
#endif
	uint width;
	uint height;
	uint levels;
	diffuse.GetDimensions(0, width, height, levels);
	uint count;
	diffuse.GetDimensions(levels - 1, width, height, count);
	const uint sx = min(width, kAverageSamples);
	const uint sy = min(height, kAverageSamples);
	float3 sum = 0;
	[loop] for (uint y = 0; y < sy; ++y)
	{
		[loop] for (uint x = 0; x < sx; ++x)
			sum += diffuse.Load(int3(x * width / sx, y * height / sy, levels - 1)).rgb;
	}
	const float3 average = sum / (sx * sy);
	const bool pbr = (job.flags & 1u) != 0;
	const bool glow = (job.flags & 2u) != 0;
	// as glowColor and baseColor in Lighting.hlsl
	float3 color = glow ? ColorManagement::TextureToWorking(average, pbr) * SharedData::linearLightingSettings.glowmapMult : Color::EnbColorPow(ColorManagement::DiffuseToWorking(average, pbr));
	if (pbr)
		color = Color::LinearToPBRMaterial(color);
	TextureAlbedo[job.index] = float4(color, glow ? 1.0 : AlphaCoverage(diffuse, job.flags, levels));
}

	[numthreads(64, 1, 1)] void cells(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
	const uint id = gid.x * 64 + gi;
	const uint instance = CellInstance[id];
	if (instance == 0) {
		CellAlbedo[id] = 0;
		return;
	}
	const uint textureIndex = InstanceTexture[instance - 1];
	const float4 material = textureIndex == kNoTexture ? float4(Albedo.xxx, 1) : TextureAlbedo[textureIndex];
	CellAlbedo[id] = PackRadiance(max(material.rgb * UnpackRadiance(CellTint[id]), 1e-4));
	CellInfo[id] = (CellInfo[id] & 0x00FFFFFFu) | ((uint)round(saturate(1.0 - material.a) * 255.0) << 24);
}
