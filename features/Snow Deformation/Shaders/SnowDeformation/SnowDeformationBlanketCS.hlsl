#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

#define SNOW_BLANKET_RESOURCES(X)                       \
	X(SHARED, ConstantBuffer, Shared, 0)                \
	X(SRV, Texture2D<float4>, LandGrid, 4)              \
	X(SRV, Texture2D<float>, SnowMapTexture, 1)         \
	X(EXTERN, Texture2D<float>, PlacedWater, 0)         \
	X(EXTERN, Texture3D<sh2>, SkylightingProbeArray, 2) \
	X(UAV, RWTexture2D<float>, Blanket, 0)              \
	X(SAMPLER, SamplerState, LinearSampler, 0)          \
	X(CBUFFER, SnowUpdate, Params, 0)                   \
	X(CBUFFER, SnowWorld, World, 1)
ORG_PUSH_BLOCK(SNOW_BLANKET_RESOURCES(ORG_HANDLE))

#include "SnowDeformation/UpdateParams.hlsli"
SNOW_BLANKET_RESOURCES(ORG_RESOURCE)

#include "SnowDeformation/Coverage.hlsli"

float4 LandAt(int2 world)
{
	return LandGrid.Load(int3(world & (BLANKET_TEXELS - 1), 0));
}

float NeighbourHeight(int2 world, float fallback)
{
	float4 land = LandAt(world);
	return land.y < 0.0 ? fallback : land.x;
}

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	const int2 slot = int2(dispatchID.xy);
	const int2 world = ORG_CB(Params).BlanketCell.xy + ((slot - ORG_CB(Params).BlanketCell.xy) & (BLANKET_TEXELS - 1));
	const float4 land = LandAt(world);

	float raise = 0.0;
	[branch] if (land.y >= 0.0)
	{
		const float slopeX = (NeighbourHeight(world + int2(1, 0), land.x) - NeighbourHeight(world - int2(1, 0), land.x)) / (2.0 * BLANKET_CELL);
		const float slopeY = (NeighbourHeight(world + int2(0, 1), land.x) - NeighbourHeight(world - int2(0, 1), land.x)) / (2.0 * BLANKET_CELL);
		const float normalZ = rsqrt(1.0 + slopeX * slopeX + slopeY * slopeY);

		const float2 windowPosition = float2(world * BLANKET_CELL) - float2(ORG_CB(Params).OriginCell.xy) * ORG_CB(Params).Control.z;
		const float2 worldPosition = float2(world) * BLANKET_CELL;
		const float snow = max(max(land.y - WaterFadeAt(worldPosition, land.x), 0.0), SnowCoverAt(worldPosition, windowPosition, land.x, normalZ));

		// the player fade is applied where the blanket is read, so this stays fixed in the world
		const float4 shape = ORG_CB(Params).BlanketShape;
		raise = min(shape.x * snow, shape.x * land.z) * (1.0 - saturate(land.w) * shape.y);
	}
	Blanket[slot] = raise;
}
