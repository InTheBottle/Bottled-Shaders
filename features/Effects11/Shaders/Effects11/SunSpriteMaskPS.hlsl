#include "Common/OrgResources.hlsli"

struct SunSpriteConstants
{
	float4 SunDirection;
	float2 SunUV;
	float2 Pad;
};

#if defined(SUN_SPRITE_CLOUDS)
#	define SUN_SPRITE_RESOURCES(X)                        \
		X(SRV, Texture2D<float>, SceneDepth, 0)            \
		X(SRV, TextureCube<float>, CloudShadowsTexture, 1) \
		X(SAMPLER, SamplerState, LinearSampler, 0)         \
		X(LATCH, SunSpriteConstants, SunSprite, 0)
#else
#	define SUN_SPRITE_RESOURCES(X)             \
		X(SRV, Texture2D<float>, SceneDepth, 0) \
		X(LATCH, SunSpriteConstants, SunSprite, 0)
#endif
ORG_PUSH_BLOCK(SUN_SPRITE_RESOURCES(ORG_HANDLE))

#include "Common/FlareOcclusion.hlsli"

SUN_SPRITE_RESOURCES(ORG_RESOURCE)

float4 main() : SV_Target
{
	uint width, height;
	SceneDepth.GetDimensions(width, height);

	uint visibleSamples = 0;
	[unroll] for (uint i = 0; i < FlareOcclusion::SampleCount; i++)
	{
		float2 sampleUV = SunSprite.SunUV + FlareOcclusion::GetSampleOffset(i);
		bool outsideFrame = any(sampleUV < 0.0) || any(sampleUV > 1.0);
		visibleSamples += !outsideFrame && SceneDepth.Load(int3(sampleUV * float2(width, height), 0)) >= 1.0;
	}

	float visibility = FlareOcclusion::GetVisibility(visibleSamples);
#if defined(SUN_SPRITE_CLOUDS)
	visibility *= saturate(1.0 - CloudShadowsTexture.SampleLevel(LinearSampler, SunSprite.SunDirection.xyz, 0));
#endif
	return visibility;
}
