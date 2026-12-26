#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

struct MapWeatherGradeConstants
{
	float4 TintColor;
	float4 GradeParams;
};

#define MAP_WEATHER_GRADE_RESOURCES(X)           \
	X(SHARED, ConstantBuffer, Shared, 0)         \
	X(UAV, RWTexture2D<float4>, Scene, 0)        \
	X(LATCH, MapWeatherGradeConstants, Grade, 0)
ORG_PUSH_BLOCK(MAP_WEATHER_GRADE_RESOURCES(ORG_HANDLE))

#include "Common/Color.hlsli"

MAP_WEATHER_GRADE_RESOURCES(ORG_RESOURCE)

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	if (any(dispatchID.xy >= uint2(Grade.GradeParams.zw)))
		return;

	const float4 color = Scene[dispatchID.xy];
	const float luminance = Color::RGBToLuminance(color.rgb);
	const float3 tintHue = Grade.TintColor.rgb / max(Color::RGBToLuminance(Grade.TintColor.rgb), 1e-4f);
	float3 graded = lerp(luminance.xxx, color.rgb, Grade.GradeParams.x);
	graded = lerp(graded, luminance * tintHue, Grade.TintColor.w);
	Scene[dispatchID.xy] = float4(graded * Grade.GradeParams.y, color.a);
}
