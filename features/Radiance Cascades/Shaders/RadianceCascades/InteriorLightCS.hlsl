// Lights the faces of the voxel interior's surface cells: lights, sun, glow and the light last gathered; one group per brick, one thread per cell.

#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

// Lights, Cones: by slot
// CellVisibility: per cell, kVisibilityWords words: each brick light's arriving share, four bits
// CellAlbedo: RGB9E5
// CellBounce: RGB9E5, kCellSides per cell
// CellInstance: instance + 1 of the mesh covering the cell
// InstanceEmit: rgb the emit colour, w the glow map's index into TextureAlbedo, with kUntintedGlow for true pbr
// CellSun: per cell, the sun's share reaching each side, a byte each
// CellRadiance: per cell and face, RGB9E5
#define RC_LIGHT_RESOURCES(X)                                 \
	X(SHARED, ConstantBuffer, Shared, 0)                       \
	X(EXTERN, RCVoxelConstants, RCVoxels, 2)                   \
	X(SRV, StructuredBuffer<uint>, BrickCoords, 0)             \
	X(SRV, StructuredBuffer<uint>, CellInfo, 1)                \
	X(SRV, StructuredBuffer<LightLimitFix::Light>, Lights, 2)  \
	X(SRV, StructuredBuffer<uint>, SlotKeys, 3)                \
	X(SRV, StructuredBuffer<uint>, BrickLights, 4)             \
	X(SRV, StructuredBuffer<uint>, CellVisibility, 5)          \
	X(SRV, StructuredBuffer<uint>, CellAlbedo, 6)              \
	X(SRV, StructuredBuffer<LightCone>, Cones, 7)              \
	X(SRV, StructuredBuffer<uint>, CellBounce, 8)              \
	X(SRV, StructuredBuffer<uint>, CellInstance, 9)            \
	X(SRV, StructuredBuffer<float4>, InstanceEmit, 10)         \
	X(SRV, StructuredBuffer<float4>, TextureAlbedo, 11)        \
	X(SRV, StructuredBuffer<uint>, CellSun, 12)                \
	X(UAV, RWStructuredBuffer<uint>, CellRadiance, 0)          \
	X(UAV, RWStructuredBuffer<uint>, VoxelStats, 1)
#if defined(CS_ORG_BINDLESS) && defined(INTERIOR_SUN_WINDOWS)
#	define RC_LIGHT_WINDOW_RESOURCES(X)                   \
		X(SRV, Texture2D<float>, WindowEntriesNear, 58) \
		X(SRV, Texture2D<float>, WindowEntriesFar, 59)  \
		X(SRV, Texture2D<float>, WindowEntriesDistant, 68)
#else
#	define RC_LIGHT_WINDOW_RESOURCES(X)
#endif
ORG_PUSH_BLOCK(RC_LIGHT_RESOURCES(ORG_HANDLE) RC_LIGHT_WINDOW_RESOURCES(ORG_HANDLE))

#include "Common/ColorManagement.hlsli"
#include "LightLimitFix/Attenuation.hlsli"
#include "RadianceCascades/Interior.hlsli"
#include "RadianceCascades/Voxels.hlsli"

// A spot shadow light's cone, zero for every other light; its axes are the engine camera's (NiCamera::UpdateWorldData).
struct LightCone
{
	float4 Forward;  // w: falloff exponent
	float4 Right;    // w: 1 / semi width
	float4 Up;       // w: 1 / semi height
};

RC_LIGHT_RESOURCES(ORG_RESOURCE)
RC_LIGHT_WINDOW_RESOURCES(ORG_RESOURCE)

#include "Common/WindowShadow.hlsli"

static const uint kUntintedGlow = 0x80000000u;

groupshared uint gSlot[kBrickLights];  // slot + 1, 0 for an entry whose light is gone

// The game's spot shadow mask: dark behind the light, 1 - |ndc.xy|^falloff inside its frustum.
float SpotCone(LightCone cone, float3 fromLight)
{
	const float z = dot(fromLight, cone.Forward.xyz);
	const float2 ndc = float2(dot(fromLight, cone.Right.xyz) * cone.Right.w, dot(fromLight, cone.Up.xyz) * cone.Up.w) / max(z, 1e-6);
	const float inside = z > 0 ? saturate(1 - pow(length(ndc), cone.Forward.w)) : 0.0;
	return cone.Right.w == 0 ? 1.0 : inside;
}

// Mirrors Lighting.hlsl's windowVisibility: outside every cascade, and in a distant cascade without a map, the sun is shut out
float SunWindowVisibility(float3 positionWS)
{
	float visibility = 0.0;
	bool found = false;
	[unroll] for (uint i = 0; i < 3; ++i)
	{
		const float3 ls = positionWS.x * SunWindowRows[i * 4].xyz + positionWS.y * SunWindowRows[i * 4 + 1].xyz + positionWS.z * SunWindowRows[i * 4 + 2].xyz + SunWindowRows[i * 4 + 3].xyz;
		if (!found && all(ls.xy >= 0.0) && all(ls.xy < 1.0)) {
			found = true;
			visibility = (i < 2 || (SunWindows & 4u)) ? WindowShadow::Visibility(i, ls, false) : 0.0;
		}
	}
	return visibility;
}

[numthreads(kBrickCells, 1, 1)] void main(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
	const uint brick = gid.x;
	if (gi < kBrickLights) {
		const uint key = BrickLights[brick * kBrickLights + gi];
		const bool live = key != 0 && SlotOf(key) < LightCount && SlotKeys[SlotOf(key)] == key;
		gSlot[gi] = live ? SlotOf(key) + 1 : 0;
	}
	GroupMemoryBarrierWithGroupSync();
	if (Stats && gi == 0) {
		InterlockedAdd(VoxelStats[kStatBricks], 1u);
	}

	const uint cell = brick * kBrickCells + gi;
	const uint info = CellInfo[cell];
	const uint front = CellFront(info);
	if (front == 0)
		return;
	if (Stats) {
		InterlockedAdd(VoxelStats[kStatSurfaceCells], 1u);
		[loop] for (uint s = 0; s < kBrickLights; ++s)
		{
			if (gSlot[s] != 0) {
				InterlockedAdd(VoxelStats[kStatSlots + (gSlot[s] - 1) * 3], 1u);
			}
		}
	}
	const float3 p = GridOrigin + (CellCoord(BrickCoords[brick], cell) * 2 + VoxelCentre(CellSolid(info))) * kVoxelSize;

	float3 sum[6] = { float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0) };
	bool anyLit = false;
	[loop] for (uint w = 0; w < kVisibilityWords; ++w)
	{
		uint reached = CellVisibility[cell * kVisibilityWords + w];
		[loop] while (reached != 0)
		{
			const uint nibble = firstbitlow(reached) >> 2;
			const float share = ((reached >> (nibble * 4)) & 15u) / 15.0;
			reached &= ~(15u << (nibble * 4));
			const uint e = w * 8 + nibble;
			if (gSlot[e] == 0) {
				continue;
			}
			if (Stats) {
				InterlockedAdd(VoxelStats[kStatSlots + (gSlot[e] - 1) * 3 + 1], 1u);
			}
			const LightLimitFix::Light light = Lights[gSlot[e] - 1];
			const float3 toLight = light.positionWS.xyz - p;
			const float distance = length(toLight);
			const float attenuation = LightLimitFix::GetAttenuation(distance, light) * SpotCone(Cones[gSlot[e] - 1], -toLight) * share;
			if (attenuation < 1e-5) {
				continue;
			}
			if (Stats) {
				InterlockedAdd(VoxelStats[kStatSlots + (gSlot[e] - 1) * 3 + 2], 1u);
			}
			anyLit = true;
			const float3 color = Color::PointLight(light.color) * attenuation * light.fade;
			const float3 l = toLight / max(distance, 1e-3);
			[unroll] for (uint f = 0; f < kCellFaces; ++f)
			{
				sum[f] += color * saturate(dot(kFaceNormal[f], l));
			}
		}
	}
	if (Stats && !anyLit) {
		InterlockedAdd(VoxelStats[kStatUnlitCells], 1u);
	}
	const uint packedAlbedo = CellAlbedo[cell];
	if (Stats && packedAlbedo == 0) {
		InterlockedAdd(VoxelStats[kStatDefaultAlbedo], 1u);
	}
	const float3 albedo = packedAlbedo != 0 ? UnpackRadiance(packedAlbedo) : Albedo.xxx;

	// as emitColor in Lighting.hlsl: tinted by the base colour, except for true pbr
	float3 emit = 0;
	float3 glow = 0;
	const uint instance = CellInstance[cell];
	if (instance != 0) {
		const float4 material = InstanceEmit[instance - 1];
		const uint map = asuint(material.w);
		if (map == kNoTexture)
			emit = material.rgb;
		else if (map & kUntintedGlow)
			glow = material.rgb * TextureAlbedo[map & ~kUntintedGlow].rgb;
		else
			emit = material.rgb * TextureAlbedo[map].rgb;
	}
	// Interior Sun: the sun's colour and direction as the lighting shaders take them, through the share the sun pass found
	const uint sunShares = SunOn ? CellSun[cell] : 0u;
	const float sunWindow = (sunShares != 0 && (SunWindows & 1u)) ? SunWindowVisibility(p) : 1.0;
	const float3 sunColor = Color::DirectionalLight(SharedData::DirLightColor.xyz) * sunWindow;
	[unroll] for (uint f = 0; f < kCellFaces; ++f)
	{
		if (front & (1u << f)) {
			const uint side = SideFacing(front, kFaceNormal[f]);
			const float3 bounce = UnpackRadiance(CellBounce[cell * kCellSides + side]) * BounceScale;
			const float3 sunLight = sunColor * saturate(dot(kFaceNormal[f], SharedData::DirLightDirection.xyz)) * (((sunShares >> (8 * side)) & 255u) / 255.0);
			CellRadiance[cell * kCellFaces + f] = PackRadiance((sum[f] + sunLight + bounce + emit) * albedo + glow);
		}
	}
}
