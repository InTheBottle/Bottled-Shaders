#include "Common/OverlaySky.hlsli"

#if defined(AURORA_EVALUATE)
#	define AURORA_RESOURCES(X)              \
		X(SHARED, ConstantBuffer, Shared, 0) \
		X(SRV, Texture2D<float>, SceneDepth, 0)
#else
#	define AURORA_RESOURCES(X)                     \
		X(SHARED, ConstantBuffer, Shared, 0)        \
		X(SRV, Texture2D<float>, SceneDepth, 0)     \
		X(SRV, Texture2D<float4>, AuroraTex, 1)     \
		X(SAMPLER, SamplerState, LinearSampler, 0)  \
		X(LATCH, OverlaySkyTable, OverlaySky, 1)
#endif
ORG_PUSH_BLOCK(AURORA_RESOURCES(ORG_HANDLE))
#if !defined(AURORA_EVALUATE)
OVERLAY_SKY_RESOURCES
#elif defined(CS_ORG_BINDLESS)
ORG_RESOURCE(UNREAD, Texture2D<float4>, DepthTexture, 17)
#endif

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/SharedData.hlsli"
#include "ProceduralNightSky/ProceduralNightSky.hlsli"
AURORA_RESOURCES(OVERLAY_OWN_RESOURCE)

bool IsSkyDepth(float depth)
{
#if defined(REVERSE_Z)
	return FrameBuffer::IsReverseProjection() ? depth <= 0.000003 : depth >= 0.999997;
#else
	return depth >= 0.999997;
#endif
}

float3 GetViewDirection(float2 uv)
{
	float4 viewPoint = mul(FrameBuffer::CameraViewProjInverse, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.5, 1.0));
	return normalize(viewPoint.xyz / viewPoint.w);
}

#if defined(AURORA_EVALUATE)

// One texel per 2x2 screen pixels; skipped unless a sky pixel samples it, which bilinear upsampling does over 4x4
float4 main(float4 position : SV_POSITION) : SV_Target0
{
	float2 uv = position.xy * 2.0 * SharedData::BufferDim.zw;
	float3 view = GetViewDirection(uv);
	if (view.z <= 0.0)
		return 0.0;

	int2 firstPixel = int2(position.xy) * 2 - 1;
	bool sky = false;
	[unroll] for (int y = 0; y < 4; y++)
	{
		[unroll] for (int x = 0; x < 4; x++)
		{
			float2 pixelUv = (float2(firstPixel + int2(x, y)) + 0.5) * SharedData::BufferDim.zw;
			float2 depthUv = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(saturate(pixelUv));
			sky = sky || IsSkyDepth(SceneDepth.Load(int3(depthUv * SharedData::BufferDim.xy, 0)));
		}
	}
	if (!sky)
		return 0.0;

	return float4(ProceduralNightSky::EvaluateAurora(view), 0.0);
}

#else

#	if defined(EXP_HEIGHT_FOG)
#		define SampColorSampler LinearSampler
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif

#	if defined(PHYSICAL_SKY)
#		include "PhysicalSky/Common.hlsli"
#	endif

#	if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
#		include "Common/ViewMedium.hlsli"
#	endif

float4 main(float4 position : SV_POSITION) : SV_Target0
{
	if (!IsSkyDepth(SceneDepth.Load(int3(position.xy, 0))))
		discard;

	float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition(position.xy * SharedData::BufferDim.zw);
	float3 view = GetViewDirection(uv);
	if (view.z <= 0.0)
		discard;

	float2 auroraSize;
	AuroraTex.GetDimensions(auroraSize.x, auroraSize.y);
	float3 aurora = AuroraTex.SampleLevel(LinearSampler, uv * SharedData::BufferDim.xy / (2.0 * auroraSize), 0).xyz;
	if (all(aurora <= 0.0))
		discard;

	// The aurora sits above the atmosphere, so it takes the same losses as the stars and moons
	float3 transmittance = 1.0;
#	if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
	if (SharedData::PostWaterComposite)
		transmittance = ViewMedium::SampleViewMedium(view, uv, LinearSampler, true).transmittance;
#	endif
#	if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled)
		transmittance *= PhysSky::SampleViewCelestialTr(view, LinearSampler);
#	endif
	aurora = ColorManagement::SceneColor::ScaleByLinear(aurora, transmittance);

	return float4(PreExposure::Encode(aurora), 0.0);
}

#endif
