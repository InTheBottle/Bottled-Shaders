#include "ProceduralLightning/Common.hlsli"

struct FlashFrame
{
	float4 Source[4];  // xyz world position, w radius of even light under the cloud
	float4 Color[4];   // rgb linear, w unused
	uint Count;
	float3 pad;
};

#define LIGHTNING_FLASH_RESOURCES(X)                           \
	X(SHARED, ConstantBuffer, Shared, 0)                       \
	X(SRV, Texture2D<float>, SceneDepth, 0)                    \
	X(SRV, Texture2D<unorm float3>, AlbedoTexture, 1)          \
	X(SRV, Texture2D<unorm float3>, NormalRoughnessTexture, 2) \
	X(EXTERN, Texture3D<sh2>, SkylightingProbeArray, 3)        \
	X(EXTERN, Texture3D<uint>, SkylightingProbeCoverage, 4)    \
	X(EXTERN, Texture2D<float>, SkylightingZenithDepth, 5)     \
	X(SAMPLER, SamplerState, LinearSampler, 0)                 \
	X(CBUFFER, FlashFrame, Flash, 0)
ORG_PUSH_BLOCK(LIGHTNING_FLASH_RESOURCES(ORG_HANDLE))

#include "Common/Color.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"
LIGHTNING_FLASH_RESOURCES(ORG_RESOURCE)

#define SKYLIGHTING_PROBE_REGISTER t3
#define SKYLIGHTING_COVERAGE_REGISTER t4
#define SKYLIGHTING_ZENITH_REGISTER t5
#include "Skylighting/Skylighting.hlsli"

float4 main(float4 position : SV_POSITION) : SV_Target
{
	int3 pixel = int3(position.xy, 0);
	float depth = SceneDepth.Load(pixel);
	if (abs(depth - FrameBuffer::FarPlaneDepth()) < 1e-6)
		discard;

	float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition(position.xy * SharedData::BufferDim.zw);
	float4 positionWS = mul(FrameBuffer::CameraViewProjInverse, float4(2.0 * float2(uv.x, 1.0 - uv.y) - 1.0, depth, 1.0));
	positionWS.xyz /= positionWS.w;

	float3 normalWS = normalize(mul(FrameBuffer::CameraViewInverse, float4(GBuffer::DecodeNormal(NormalRoughnessTexture.Load(pixel).xy), 0.0)).xyz);
	sh2 skylightingSH = Skylighting::Sample(positionWS.xyz, normalWS);
	float fadeOut = Skylighting::GetFadeOutFactor(positionWS.xyz);

	float3 irradiance = 0.0;
	[loop] for (uint i = 0; i < ORG_CB(Flash).Count; ++i)
	{
		float3 toSource = ORG_CB(Flash).Source[i].xyz - FrameBuffer::CameraPosAdjust.xyz - positionWS.xyz;
		float distance = length(toSource);
		float3 lightDirection = toSource / max(distance, 1.0);
		float spread = distance / ORG_CB(Flash).Source[i].w;
		// The lit cloud base is a broad source: part comes from its direction, part from the whole open sky.
		float facing = 0.6 * saturate(dot(normalWS, lightDirection)) + 0.4 * saturate(normalWS.z * 0.5 + 0.5);
		float visibility = Skylighting::CosineLobeVisibility(skylightingSH, normalize(lightDirection + normalWS), fadeOut);
		irradiance += ORG_CB(Flash).Color[i].rgb * facing * visibility / (1.0 + spread * spread);
	}

	float3 albedo = ColorManagement::SceneToLinear(AlbedoTexture.Load(pixel) / Color::PBRLightingScale);
	float3 radiance = albedo * irradiance;
	if (all(radiance <= 0.0))
		discard;
	return float4(PreExposure::Encode(radiance), 0.0);
}
