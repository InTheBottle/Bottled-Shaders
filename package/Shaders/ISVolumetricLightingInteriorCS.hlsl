#define VL_INTERIOR_SLICES
#include "ISVolumetricLightingAccumulateCS.hlsl"

#include "Common/InteriorVolumetricSlices.hlsli"

#if defined(CS_ORG_BINDLESS)
static const float IterationIndex = PerTechnique.Rows[22].w;
#endif

static const float InteriorReferenceStep = 24.0;
static const float InteriorWindowFade = 300.0;
static const float InteriorTapSpacing = 8.0;
static const uint InteriorMinTaps = 2;
static const uint InteriorMaxTaps = 12;
static const float InteriorFineTapSpacing = 1.0;
static const uint InteriorMaxFineTaps = 64;
static const uint InteriorVoteBlock = 8;
static const float InteriorFilterRadius = 1.0;

groupshared uint InteriorShaftVotes;

uint SelectCascade(float shadowMapDepth)
{
	return ShadowMapCount >= 3.0f && shadowMapDepth > EndSplitDistances.y ? 2 : shadowMapDepth > EndSplitDistances.x ? 1 :
	                                                                                                                   0;
}

#if defined(INTERIOR_SUN_WINDOWS) && defined(CS_ORG_BINDLESS)
float PaneTexel(Texture2D<float> entries, int2 texel, float receiver, float depthScale)
{
	float entry = entries.Load(int3(texel, 0));
	[branch] if (!WindowShadow::ReachesPane(receiver, entry))
		return 0;
	float code = WindowShadow::EntryDepthCode(entry);
	float paneDepth = code < WindowShadow::SunwardCodes ? 1.0 - WindowShadow::SunwardCodes * rcp(max(code, 1.0)) :
	                                                      (code - WindowShadow::SunwardCodes) * rcp(WindowShadow::DepthCodes - WindowShadow::SunwardCodes);
	// Light thins out as it travels into the room, so a shaft fades with its distance from the window.
	return WindowShadow::Coverage(entry) * exp(-max(receiver - paneDepth, 0.0) / (depthScale * InteriorWindowFade));
}

float4 PaneTexels(Texture2D<float> entries, int2 texel, float2 shadowSize, float receiver, float depthScale)
{
	uint width, height;
	entries.GetDimensions(width, height);
	if (WINDOW_ENTRIES_MISSING(width))
		return WindowShadow::AnyActive() ? 0.0 : 1.0;
	// An entry covers a block of the cascade's texels.
	float2 scale = float2(width, height) / shadowSize;
	int2 first = int2((texel + 0.5) * scale);
	int2 last = int2((texel + 1.5) * scale);
	return float4(PaneTexel(entries, int2(first.x, last.y), receiver, depthScale), PaneTexel(entries, last, receiver, depthScale),
		PaneTexel(entries, int2(last.x, first.y), receiver, depthScale), PaneTexel(entries, first, receiver, depthScale));
}
#endif

/** @brief The share of the sun a window pane lets through at each of a gathered footprint's texels, in Gather's order. */
float4 PaneVisibility(uint cascadeIndex, float receiver, float depthScale, int2 texel, float2 shadowSize)
{
#if defined(INTERIOR_SUN_WINDOWS) && defined(CS_ORG_BINDLESS)
	[branch] if (cascadeIndex == 0)
		return PaneTexels(WindowShadow::NearEntry, texel, shadowSize, receiver, depthScale);
	else if (cascadeIndex == 1)
		return PaneTexels(WindowShadow::FarEntry, texel, shadowSize, receiver, depthScale);
	else
		return PaneTexels(WindowShadow::DistantEntry, texel, shadowSize, receiver, depthScale);
#else
	return 1.0;
#endif
}

float InteriorSunVisibility(float3 positionWS, float2 texelOffset)
{
	float4 positionCS = mul(CameraViewProj, float4(positionWS, 1));
	float shadowMapDepth = FrameBuffer::ToStandardDepth(positionCS.z * rcp(positionCS.w));
	if (EndSplitDistances.z < shadowMapDepth)
		return 0;

	uint cascadeIndex = SelectCascade(shadowMapDepth);
	float4x3 lightProjectionMatrix = ShadowMapProjAt(cascadeIndex);
	float3 positionLS = mul(transpose(lightProjectionMatrix), float4(positionWS, 1)).xyz;
	float depthScale = length(float3(lightProjectionMatrix[0].z, lightProjectionMatrix[1].z, lightProjectionMatrix[2].z));
	// Interior walls are thin, so undo the raster bias to keep sunlit air from showing through them.
	float receiver = positionLS.z + CascadeRasterDepthBias[cascadeIndex];

	float3 dimensions;
	ShadowmapTex.GetDimensions(dimensions.x, dimensions.y, dimensions.z);
	float2 texel = positionLS.xy * dimensions.xy + texelOffset - 0.5;
	float2 weight = frac(texel);
	float2 uv = (floor(texel) + 1.0) / dimensions.xy;

	float4 lit = float4(ShadowmapTex.Gather(ShadowmapSampler, float3(uv, cascadeIndex)) >= receiver);
	[branch] if (any(lit > 0))
	{
		if (EnableShadowCasting < 0.5)
			lit *= ShadowmapVLTex.SampleLevel(ShadowmapVLSampler, float3(positionLS.xy, cascadeIndex), 0) >= receiver ? 1.0 : 0.0;
		lit *= PaneVisibility(cascadeIndex, positionLS.z, depthScale, int2(floor(texel)), dimensions.xy);
	}
	return lerp(lerp(lit.w, lit.z, weight.x), lerp(lit.x, lit.y, weight.x), weight.y);
}

float InteriorSunFraction(float3 ray, float nearDepth, float farDepth, uint tapCount, float3 seed)
{
	float lit = 0;
	[loop] for (uint i = 0; i < tapCount; ++i)
	{
		float viewDepth = lerp(nearDepth, farDepth, (i + seed.z) / tapCount);
		lit += InteriorSunVisibility(ray * viewDepth, (2 * Random::R2Sequence(i, seed.xy) - 1) * InteriorFilterRadius);
	}
	return lit / tapCount;
}

// One slice a group, holding its own light alone; ISVolumetricLightingRaymarchCS accumulates them.
[numthreads(32, 32, 1)] void main(uint3 dispatchID : SV_DispatchThreadID, uint3 groupThreadID : SV_GroupThreadID) {
	// The iteration shifts the volume by a thousandth of the screen, in x for its third bit and in y for its second.
	uint iteration = uint(IterationIndex);
	float2 uv = (dispatchID.xy + 0.5) * rcp(TextureDimensions.xy) + 0.001 * float2((iteration >> 2) & 1u, (iteration >> 1) & 1u);

	// Each cell integrates the sun along its own stretch of the view ray, so its weight is the lit length.
	float3 ray = normalize(GetPositionWS(uv, 0.5));
	ray *= rcp(dot(ray, normalize(GetPositionWS(0.5, 0.5))));
	float nearDepth = InteriorVolumetricSlices::EdgeDepth(dispatchID.z, TextureDimensions.z);
	float farDepth = InteriorVolumetricSlices::EdgeDepth(dispatchID.z + 1.0, TextureDimensions.z);
	float span = (farDepth - nearDepth) * length(ray);
	// The jitter steps through a fixed cycle so the temporal blend converges on the cell's mean.
	float3 seed = frac(Random::pcg3d(dispatchID.xyz) * rcp(4294967296.0) + iteration * float3(0.625, 0.875, 0.375));
	if (all(groupThreadID.xy == 0))
		InteriorShaftVotes = 0;
	GroupMemoryBarrierWithGroupSync();

	float lit = InteriorSunFraction(ray, nearDepth, farDepth, clamp(uint(ceil(span / InteriorTapSpacing)), InteriorMinTaps, InteriorMaxTaps), seed);
	uint2 block = groupThreadID.xy / InteriorVoteBlock;
	uint vote = 1u << (block.y * (32 / InteriorVoteBlock) + block.x);
	if (lit > 0)
		InterlockedOr(InteriorShaftVotes, vote);
	GroupMemoryBarrierWithGroupSync();

	// Sparse taps can step over a window's lattice, so a block of cells shares one vote on taking the dense taps.
	[branch] if (InteriorShaftVotes & vote)
		lit = InteriorSunFraction(ray, nearDepth, farDepth, clamp(uint(ceil(span / InteriorFineTapSpacing)), InteriorMinTaps, InteriorMaxFineTaps), seed);

	DensityRW[dispatchID] = GetScattering(ray * (0.5 * (nearDepth + farDepth)), lit * span / InteriorReferenceStep);
}
