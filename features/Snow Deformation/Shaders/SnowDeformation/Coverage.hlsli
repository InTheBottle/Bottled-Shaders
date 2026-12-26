#ifndef __SNOW_DEFORMATION_COVERAGE_HLSLI__
#define __SNOW_DEFORMATION_COVERAGE_HLSLI__

#include "Common/SharedData.hlsli"

#define ICE_COVER_LAND_ONLY
#define ICE_PLACED_WATER_EXTERN
#include "IceCover/IceCover.hlsli"

#if defined(SKYLIGHTING)
#	define SKYLIGHTING_PROBE_REGISTER t2
#	define SKYLIGHTING_SETTINGS ORG_CB(World).Skylighting
#	include "Skylighting/Skylighting.hlsli"
#endif

#define SNOW_COVER_SETTINGS ORG_CB(World).SnowCover

// zero past the blanket the texture was last built for, so no bounds test is needed
float BlanketFadeAt(float2 windowPosition)
{
	const float4 fade = ORG_CB(Params).BlanketFade;
	const float2 fromCentre = abs(windowPosition - fade.xy);
	return saturate(max(fromCentre.x, fromCentre.y) * fade.z + fade.w);
}

float WaterHeightOf(int2 cell)
{
	const int2 slot = cell - ORG_CB(World).WaterCell.xy + 3;
	float height = -2147483648;
	[flatten] if (all(slot >= 0) && all(slot < 7))
	{
		const uint index = uint(slot.x + slot.y * 7);
		height = ORG_CB(World).WaterHeights[index >> 2][index & 3];
	}
	return height;
}

// Mirrors SharedData::BlendWaterData, heights only
float WaterHeightAt(float2 worldPosition, float z)
{
	const float2 cellFloor = floor(worldPosition / 4096.0);
	const float2 cellFraction = worldPosition / 4096.0 - cellFloor;
	const int2 cell = int2(cellFloor);
	const int2 side = int2(cellFraction.x < 0.5 ? -1 : 1, cellFraction.y < 0.5 ? -1 : 1);
	const float2 edge = 0.5 - 0.5 * smoothstep(0.0, SharedData::WaterBlendWidth, min(cellFraction, 1.0 - cellFraction));
	const float4 weights = float4((1.0 - edge.x) * (1.0 - edge.y), edge.x * (1.0 - edge.y), (1.0 - edge.x) * edge.y, edge.x * edge.y);
	const float own = WaterHeightOf(cell);
	const float4 heights = float4(own, WaterHeightOf(cell + int2(side.x, 0)), WaterHeightOf(cell + int2(0, side.y)), WaterHeightOf(cell + side));
	const float4 above = clamp(z - heights, -SharedData::WaterBlendRange, SharedData::WaterBlendRange);
	return z - (dot(weights, above) + saturate(2.0 * weights.x - 1.0) * (z - own - above.x));
}

float WaterFadeAt(float2 worldPosition, float landHeight)
{
	float fade = smoothstep(-64.0, 8.0, WaterHeightAt(worldPosition, landHeight) - landHeight);
#if defined(SNOW_COVER)
	// placed rivers and ponds the cell water misses, traced only where their bed lies under them so they fade from the waterline down
	fade = max(fade, smoothstep(0.0, 8.0, IceCover::GetPlacedWater(worldPosition, LinearSampler) - landHeight));
#endif
	return fade;
}

float SnowCoverAt(float2 worldPosition, float2 windowPosition, float landHeight, float normalZ)
{
	float amount = 0.0;
#if defined(SNOW_COVER)
	const float4 options = ORG_CB(Params).Options;
	[branch] if (options.x > 0.5)
	{
		float2 uv = worldPosition * SNOW_COVER_SETTINGS.mapScale + SNOW_COVER_SETTINGS.mapOffset;
		float height = landHeight - SNOW_COVER_SETTINGS.SnowHeightOffset + (SnowMapTexture.SampleLevel(LinearSampler, uv, 0) - 0.5) * SNOW_COVER_SETTINGS.mapZscale;
		float environment = (height + SNOW_COVER_SETTINGS.SeasonalAltitude) / max(SNOW_COVER_SETTINGS.BlendSmoothness, 1.0);
		float weather = SNOW_COVER_SETTINGS.TimeSnowing;
		weather = clamp(weather * max(SNOW_COVER_SETTINGS.minAngle, normalZ), -1.0, 1.0);

		amount = max(saturate(max(environment, weather)) - WaterFadeAt(worldPosition, landHeight), 0.0) * smoothstep(SNOW_COVER_SETTINGS.minAngle, SNOW_COVER_SETTINGS.maxAngle, normalZ);
	}

#	if defined(SKYLIGHTING)
	[branch] if (amount > 0.0 && options.y > 0.5)
	{
		const float3 eyeOffset = ORG_CB(Params).EyeOffset.xyz;
		float3 cameraRelative = float3(windowPosition + eyeOffset.xy, landHeight + eyeOffset.z);
		sh2 skylighting = Skylighting::Sample(cameraRelative, float3(0.0, 0.0, 1.0));
		amount *= smoothstep(0.0, 0.75, saturate(SphericalHarmonics::Unproject(skylighting, float3(0.0, 0.0, 1.0))));
	}
#	endif

	float melt = 0.0;
	uint fireCount = amount > 0.0 ? min(SNOW_COVER_SETTINGS.FireMeltCount, 8u) : 0u;
	[loop] for (uint i = 0; i < fireCount; i++)
	{
		float4 fire = SNOW_COVER_SETTINGS.FireMeltSpheres[i];
		float radius = fire.w * SNOW_COVER_SETTINGS.FireMeltRadiusScale;
		float3 delta = float3(worldPosition, landHeight) - fire.xyz;
		melt = max(melt, 1.0 - smoothstep(radius * radius * 0.25, radius * radius, dot(delta, delta)));
	}
	amount = saturate(amount * (1.0 - melt * SNOW_COVER_SETTINGS.FireMeltStrength));
#endif
	return amount;
}

#endif
