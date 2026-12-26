// Dual-target (Common/OrgResources.hlsli). D3D11 binds the registers below. The ORG composite
// (src/ORGDeferredComposite.cpp) passes heap handles in the push block, those of
// the shared constant buffers too (ORG_SHARED_CONSTANTS).
#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

// 24/32-bit depth: TerrainBlending ON -> R32_FLOAT (no unorm),
// OFF -> R24_UNORM_X8_TYPELESS game depth (unorm).
#if defined(TERRAIN_BLENDING)
#	define DEFERRED_COMPOSITE_DEPTH_TEXTURE Texture2D<float>
#else
#	define DEFERRED_COMPOSITE_DEPTH_TEXTURE Texture2D<unorm float>
#endif

// Every permutation's resources: a permutation leaves out what it does not read. The skylighting
// probes (t8) and coverage (t21, t22) and the IBL SH (t14, t15) are declared by their headers.
#define DEFERRED_COMPOSITE_RESOURCES(X)                         \
	X(SHARED, ConstantBuffer, Shared, 0)                        \
	X(SRV, Texture2D<float3>, SpecularTexture, 0)               \
	X(SRV, Texture2D<unorm float3>, AlbedoTexture, 1)           \
	X(SRV, Texture2D<unorm float3>, NormalRoughnessTexture, 2)  \
	X(SRV, Texture2D<float3>, MasksTexture, 3)                  \
	X(SRV, Texture2D<unorm float>, Masks2Texture, 9)            \
	X(UAV, RWTexture2D<float4>, MainRW, 0)                      \
	X(UAV, RWTexture2D<float4>, NormalTAAMaskSpecularMaskRW, 1) \
	X(UAV, RWTexture2D<float2>, MotionVectorsRW, 2)             \
	X(SRV, DEFERRED_COMPOSITE_DEPTH_TEXTURE, DepthTexture, 4)   \
	X(SRV, Texture2D<float3>, ReflectanceTexture, 5)            \
	X(SRV, TextureCube<float3>, EnvTexture, 6)                  \
	X(SRV, TextureCube<float3>, EnvReflectionsTexture, 7)       \
	X(SAMPLER, SamplerState, LinearSampler, 0)                  \
	X(EXTERN, Texture3D<sh2>, SkylightingProbeArray, 8)         \
	X(SRV, Texture2D<float4>, SsgiAoTexture, 10)                \
	X(SRV, Texture2D<float4>, SsgiYTexture, 11)                 \
	X(SRV, Texture2D<float4>, SsgiCoCgTexture, 12)              \
	X(SRV, Texture2D<float4>, SsgiSpecularTexture, 13)          \
	X(EXTERN, Texture2D<sh2>, EnvIBLTexture, 14)                \
	X(EXTERN, Texture2D<sh2>, SkyIBLTexture, 15)                \
	X(EXTERN, Texture3D<uint>, SkylightingProbeCoverage, 21)    \
	X(EXTERN, Texture2D<float>, SkylightingZenithDepth, 22)     \
	X(SRV, Texture2D<unorm float2>, CapsuleOcclusionTexture, 26) \
	X(SRV, Texture2D<float4>, RcTexture, 23)                    \
	X(SRV, Texture2D<unorm float3>, RcAmbientTexture, 24)       \
	X(SRV, Texture2D<float4>, RcBentNormalTexture, 25)          \
	X(SRV, Texture2D<float4>, RrTexture, 27)                    \
	X(PUSH, uint, DebugView, 13)
ORG_PUSH_BLOCK(DEFERRED_COMPOSITE_RESOURCES(ORG_HANDLE))

#include "Common/BRDF.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/Shading.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"
DEFERRED_COMPOSITE_RESOURCES(ORG_RESOURCE)

#if defined(CAPSULE_SHADOWS)
float2 UpsampleCapsuleOcclusion(uint2 pixel)
{
	uint2 size;
	CapsuleOcclusionTexture.GetDimensions(size.x, size.y);
	uint2 base = pixel >> 1;
	uint2 span = pixel & 1;
	float centerDepth = SharedData::GetScreenDepth(DepthTexture[pixel]);

	float2 occlusion = 0.0;
	float totalWeight = 0.0;
	[unroll] for (uint i = 0; i < 4; i++)
	{
		uint2 offset = uint2(i & 1, i >> 1);
		if (any(offset > span))
			continue;
		uint2 texel = min(base + offset, size - 1);
		float tapDepth = SharedData::GetScreenDepth(DepthTexture[texel * 2]);
		float difference = abs(tapDepth - centerDepth) / max(centerDepth * 0.02, 1.0);
		float weight = exp2(-difference * difference) + 1e-4;
		occlusion += CapsuleOcclusionTexture[texel] * weight;
		totalWeight += weight;
	}
	return occlusion / totalWeight;
}
#endif

#if defined(SKYLIGHTING)
#	define SKYLIGHTING_PROBE_REGISTER t8
#	define SKYLIGHTING_COVERAGE_REGISTER t21
#	define SKYLIGHTING_ZENITH_REGISTER t22
#	include "Skylighting/Skylighting.hlsli"
#endif

#if defined(SSGI)
/** @brief Diffuse bounce luma (irradiance / PI) for a normal. */
float GetSSGIDiffuseY(float4 ilYSh, float3 normalWS)
{
	return max(0, SphericalHarmonics::FuncProductIntegral(ilYSh, SphericalHarmonics::EvaluateCosineLobe(normalWS)) / Math::PI);
}

/** @brief Bounce color from decoded luma; CoCg is stored at the scale of the diffuse luma. */
float3 GetSSGIColor(uint2 pixCoord, float4 ilYSh, float3 normalWS, float ilY)
{
	// Every hit decodes to at least its band 0 share, which bounds the ratio when the normal differs from the GI pass.
	const float minDiffuseY = max(GetSSGIDiffuseY(ilYSh, 0), EPSILON_DIVISION);
	const float2 coCg = SsgiCoCgTexture[pixCoord].xy * (ilY / max(GetSSGIDiffuseY(ilYSh, normalWS), minDiffuseY));
	return max(0, Color::YCoCgToRGB(float3(ilY, coCg)));
}

void SampleSSGI(uint2 pixCoord, float3 normalWS, out float ao, out float3 il)
{
	ao = 1 - SsgiAoTexture[pixCoord];
	float4 ssgiIlYSh = SsgiYTexture[pixCoord];
	// Linear decode: the GI pass cancels the cosine lobe per hit, which ZH3's nonlinear term would offset.
	il = GetSSGIColor(pixCoord, ssgiIlYSh, normalWS, GetSSGIDiffuseY(ssgiIlYSh, normalWS));
}

void SampleSSGISpecular(uint2 pixCoord, sh2 lobe, inout float ao, out float3 il, in float3 normal, in float3 view, in float roughness)
{
	float NdotV = dot(normal, view);
	float alpha = roughness * roughness;
	ao = SpecularOcclusion(saturate(NdotV), alpha, ao);

#	if defined(SSGI_SPECULAR)
	float4 hq_spec = SsgiSpecularTexture[pixCoord];
	ao *= 1 - hq_spec.a;
	il = hq_spec.rgb;
#	else
	float4 ssgiIlYSh = SsgiYTexture[pixCoord];
	float ssgiIlY = SphericalHarmonics::FuncProductIntegral(ssgiIlYSh, lobe);
	il = GetSSGIColor(pixCoord, ssgiIlYSh, normal, ssgiIlY);
#	endif
}
#endif

#if defined(RADIANCE_REFLECTIONS)
// RrTexture is Radiance Reflections at full resolution: rgb traced specular radiance already weighted by its
// confidence (linear), w the weight left for the cubemap (lowered where rays hit the back of a
// surface). It is one texel while nothing reflects.
bool RrActive()
{
	uint w, h;
	RrTexture.GetDimensions(w, h);
	return w > 1;
}
#endif

bool IsSkinMask(float2 mask)
{
	return mask.x > 0.0 && mask.y < 1.5;
}

#if defined(RADIANCE_CASCADES)
float GetSpecularOcclusionFromAmbientOcclusion(float NdotV, float ao, float roughness)
{
	return saturate(pow(abs(NdotV + ao), exp2(-16.0 * roughness - 1.0)) - 1.0 + ao);
}

// Raises or lowers the occlusion by how far the reflection leans toward the open side of the hemisphere; fades out as AO nears 1.
float GetSpecularOcclusionFromBentNormal(float3 N, float3 V, float3 R, float3 bentNormal, float ao, float roughness)
{
	const float occlusion = GetSpecularOcclusionFromAmbientOcclusion(saturate(dot(N, V)), ao, roughness);
	return saturate(occlusion + 2.0 * sqrt(saturate(1.0 - ao)) * dot(bentNormal - N, R));
}

// RcTexture is Radiance Cascades GI at full resolution: rgb irradiance / pi (linear), AO in w.
// It is one texel while it does not light the scene, which turns the whole path off.
bool RcActive()
{
	uint w, h;
	RcTexture.GetDimensions(w, h);
	return w > 1;
}

// Visibility of the game's ambient traced by Radiance Cascades; one texel unless it stands in for the AO there.
bool RcAmbientActive()
{
	uint w, h;
	RcAmbientTexture.GetDimensions(w, h);
	return w > 1;
}

// Traced AO with its world-space bent normal in zw; one texel without the traced AO.
bool RcBentNormalActive()
{
	uint w, h;
	RcBentNormalTexture.GetDimensions(w, h);
	return w > 1 && SharedData::HasBentNormals();
}

float4 SampleRcSkin(uint2 pixCoord, out float3 ambient)
{
	const int2 maxCoord = int2(SharedData::BufferDim.xy) - 1;
	const float centerDepth = SharedData::GetScreenDepth(DepthTexture[pixCoord]);
	float4 sum = 0.0;
	ambient = 0.0;
	float totalWeight = 0.0;
	[unroll] for (int y = -3; y <= 3; y += 3)
	{
		[unroll] for (int x = -3; x <= 3; x += 3)
		{
			const int2 tap = clamp(int2(pixCoord) + int2(x, y), 0, maxCoord);
			const float difference = abs(SharedData::GetScreenDepth(DepthTexture[tap]) - centerDepth) / max(centerDepth * 0.01, 1.0);
			const float weight = exp2(-difference * difference) * (IsSkinMask(MasksTexture[tap].xy) ? 1.0 : 0.05);
			sum += RcTexture[tap] * weight;
			ambient += RcAmbientTexture[tap] * weight;
			totalWeight += weight;
		}
	}
	ambient /= max(totalWeight, EPSILON_DIVISION);
	return sum / max(totalWeight, EPSILON_DIVISION);
}
#endif

#if defined(IBL)
#	if !defined(DYNAMIC_CUBEMAPS)
#		undef IBL
#	else
#		define IBL_DEFERRED
#		include "IBL/IBL.hlsli"
#	endif
#endif

#if defined(PHYSICAL_SKY)
#	define PS_DEFERRED_RSRCS
#	define PS_DEFERRED_SAMPLERS
// t16 TexApLut, t17 TexApShadow, t18 TexVolTr, t19 TexVolLum, t20 TexShadowVolume, s1 SampSv
#	include "PhysicalSky/Common.hlsli"
#endif

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	// Early exit if dispatch thread is outside screen bounds
	if (any(dispatchID.xy >= uint2(SharedData::BufferDim.xy)))
		return;

	float2 uv = float2(dispatchID.xy + 0.5) * SharedData::BufferDim.zw;
#if defined(CAPSULE_SHADOWS)
	float2 capsuleVisibility = 1.0 - UpsampleCapsuleOcclusion(dispatchID.xy);
#endif
	uv *= FrameBuffer::DynamicResolutionParams2.xy;  // adjust for dynamic res

	float3 normalGlossiness = NormalRoughnessTexture[dispatchID.xy];
	float3 normalVS = GBuffer::DecodeNormal(normalGlossiness.xy);

	float3 diffuseColor = PreExposure::Decode(MainRW[dispatchID.xy].xyz);
#if defined(DEBUG_VIEW)
	const float3 inputDiffuseColor = diffuseColor;
#endif
	float3 specularColor = PreExposure::Decode(SpecularTexture[dispatchID.xy]);
#if defined(CAPSULE_SHADOWS)
	specularColor *= capsuleVisibility.y;
#endif
	float3 albedo = AlbedoTexture[dispatchID.xy];
#if defined(SSGI) || defined(RADIANCE_CASCADES) || defined(DEBUG)
	// Masks2 is 1 - vertex AO, or on SSS skin 1 - the skin AO Lighting kept out of the albedo (FaceGen has no vertex AO).
	const bool subsurfaceSkin = IsSkinMask(MasksTexture[dispatchID.xy].xy);
	const float masks2AO = 1.0 - Masks2Texture[dispatchID.xy].x;
	if (subsurfaceSkin)
		albedo *= masks2AO;
#endif

	float depth = DepthTexture[dispatchID.xy];
	float4 positionWS = float4(2 * float2(uv.x, -uv.y + 1) - 1, depth, 1);
	positionWS = mul(FrameBuffer::CameraViewProjInverse, positionWS);
	positionWS.xyz = positionWS.xyz / positionWS.w;

#ifdef REVERSE_Z
	if (depth == 0.0)
#else
	if (depth == 1.0)
#endif
		MotionVectorsRW[dispatchID.xy] = MotionBlur::GetSSMotionVector(positionWS, positionWS);  // Apply sky motion vectors

	float glossiness = normalGlossiness.z;

#if defined(DEBUG_VIEW)
	float3 debugCubemapIrradiance = 0;
#endif

	float3 linDiffuseColor = ColorManagement::SceneToLinear(diffuseColor);
	float3 normalWS = normalize(mul(FrameBuffer::CameraViewInverse, float4(normalVS, 0)).xyz);

#if defined(DYNAMIC_CUBEMAPS)
	float3 reflectance = ReflectanceTexture[dispatchID.xy];
	const bool hasReflectance = any(reflectance > 0.0);
	// Eyes (mask profile 4) skip the interior reflection floor: it outshines the light on a face in the dark.
	const bool eyePixel = MasksTexture[dispatchID.xy].y > 3.5;
#endif

#if defined(RADIANCE_CASCADES)
	const bool rcActive = abs(depth - FrameBuffer::FarPlaneDepth()) > 1e-6 && RcActive();
#endif

#if defined(SKYLIGHTING)
	float3 positionMS = positionWS.xyz;
	// Normal-biased, like forward Lighting.hlsl: a reflection-vector bias slides along grazing surfaces and shows the probe grid.
#	if defined(SSGI)
	sh2 skylightingSH = Skylighting::Sample(positionMS, normalWS);
#	elif defined(DYNAMIC_CUBEMAPS)
	sh2 skylightingSH = 0;
	[branch] if (hasReflectance)
		skylightingSH = Skylighting::Sample(positionMS, normalWS);
#	endif
#endif

#if defined(SSGI)

	float ssgiAo;
	float3 ssgiIl;
	SampleSSGI(dispatchID.xy, normalWS, ssgiAo, ssgiIl);

	// Masks2 is cleared to 0 for pixels with no vertex AO contribution, so vertexAO defaults to 1.
	float vertexAO = subsurfaceSkin ? 1.0 : masks2AO;
	ssgiAo = saturate(ssgiAo / max(vertexAO, EPSILON_DIVISION));

	float3 linAlbedo = ColorManagement::SceneToLinear(albedo / Color::PBRLightingScale);
	float3 multiBounceSSGIAo = MultiBounceAO(linAlbedo, ssgiAo);

	float3 directionalAmbientColor = Color::Ambient(max(0, SharedData::GetAmbient(normalWS)));

#	if defined(IBL)
	if (SharedData::iblSettings.EnableIBL) {
#		if defined(SKYLIGHTING)
		float skylightingDiffuse = Skylighting::EvaluateDiffuse(skylightingSH, normalWS, Skylighting::GetFadeOutFactor(positionMS));
		directionalAmbientColor = ImageBasedLighting::GetDiffuseIBLOccluded(directionalAmbientColor, -normalWS, skylightingDiffuse, positionWS.xyz);
#		else
		directionalAmbientColor = ImageBasedLighting::GetDiffuseIBL(directionalAmbientColor, -normalWS, positionWS.xyz);
#		endif
	}
#	endif

	float3 ambientYCoCg = Color::RGBToYCoCg(directionalAmbientColor * albedo);
	ambientYCoCg.x = MasksTexture[dispatchID.xy].z;
	directionalAmbientColor = max(0, Color::YCoCgToRGB(ambientYCoCg));

	{
		float maxScale = 1.0;
		if (directionalAmbientColor.x > 0.0)
			maxScale = min(maxScale, diffuseColor.x / directionalAmbientColor.x);
		if (directionalAmbientColor.y > 0.0)
			maxScale = min(maxScale, diffuseColor.y / directionalAmbientColor.y);
		if (directionalAmbientColor.z > 0.0)
			maxScale = min(maxScale, diffuseColor.z / directionalAmbientColor.z);
		directionalAmbientColor *= maxScale;

		diffuseColor = max(0.0, diffuseColor - directionalAmbientColor);
		diffuseColor = ColorManagement::SceneColor::ScaleByLinear(diffuseColor, sqrt(multiBounceSSGIAo));

		directionalAmbientColor = ColorManagement::SceneColor::ScaleByLinear(directionalAmbientColor, multiBounceSSGIAo);
		diffuseColor += directionalAmbientColor;
		linDiffuseColor = ColorManagement::SceneToLinear(diffuseColor);
	}

	linDiffuseColor += ssgiIl * linAlbedo;
#endif

#if defined(RADIANCE_CASCADES)
	float ao = 1.0;
	float4 rc = float4(0.0, 0.0, 0.0, 1.0);
	if (rcActive) {
		float3 tracedAmbient = RcAmbientTexture[dispatchID.xy];
		[branch] if (IsSkinMask(MasksTexture[dispatchID.xy].xy))
			rc = SampleRcSkin(dispatchID.xy, tracedAmbient);
		else rc = RcTexture[dispatchID.xy];
		float3 linAlbedo = ColorManagement::SceneToLinear(albedo / Color::PBRLightingScale);
		float vertexAO = subsurfaceSkin ? 1.0 : masks2AO;
		ao = saturate(rc.a / max(vertexAO, EPSILON_DIVISION));
#	if defined(CAPSULE_SHADOWS)
		ao *= capsuleVisibility.x;
#	endif
		float3 multiBounceAo = MultiBounceAO(linAlbedo, ao);
		// Replace Ambient: the cascades supply the bounced light themselves, so the ambient gets the plain
		// traced visibility and only the kept share of the game's term.
		const bool replaceAmbient = SharedData::ReplacesAmbient();
		float3 ambientVisibility = replaceAmbient ? ao : multiBounceAo;
		[branch] if (RcAmbientActive())
		{
			float tracedLuminance = max(Color::RGBToLuminance(tracedAmbient), EPSILON_DIVISION);
			float tracedVisibility = saturate(tracedLuminance / max(vertexAO, EPSILON_DIVISION));
#	if defined(CAPSULE_SHADOWS)
			tracedVisibility *= capsuleVisibility.x;
#	endif
			ambientVisibility = min(1.0, (replaceAmbient ? tracedVisibility : MultiBounceAO(linAlbedo, tracedVisibility)) * (tracedAmbient / tracedLuminance));
		}
		if (replaceAmbient)
			ambientVisibility *= SharedData::GetAmbientKept(positionWS.xyz);

		// The ambient's share of the diffuse target is its luminance (Masks.z) over the target's, split off with the target's own colour so no chroma is left behind as direct light.
		const float diffuseLuma = Color::RGBToYCoCg(diffuseColor).x;
		const float ambientShare = diffuseLuma > 0.0 ? saturate(MasksTexture[dispatchID.xy].z / diffuseLuma) : 0.0;
		float3 directionalAmbientColor = diffuseColor * ambientShare;
		diffuseColor -= directionalAmbientColor;
#	if defined(CAPSULE_SHADOWS)
		diffuseColor = ColorManagement::SceneColor::ScaleByLinear(diffuseColor, capsuleVisibility.y);
#	endif

		directionalAmbientColor = ColorManagement::SceneColor::ScaleByLinear(directionalAmbientColor, ambientVisibility);
		diffuseColor += directionalAmbientColor;
		linDiffuseColor = ColorManagement::SceneToLinear(diffuseColor);
	}
#	if defined(CAPSULE_SHADOWS)
	else
		linDiffuseColor *= capsuleVisibility.x * capsuleVisibility.y;
#	endif
#elif defined(CAPSULE_SHADOWS)
	linDiffuseColor *= capsuleVisibility.x * capsuleVisibility.y;
#endif

#if defined(RADIANCE_CASCADES)
	// Radiance Cascades' indirect light, after the AO above: its trace already accounts for occlusion.
	if (rcActive)
		linDiffuseColor += rc.rgb * ColorManagement::SceneToLinear(albedo / Color::PBRLightingScale);
#endif

	float3 color = linDiffuseColor + specularColor;

#if defined(DEBUG_VIEW)
	float3 debugDiffuseLighting = linDiffuseColor / max(ColorManagement::SceneToLinear(albedo / Color::PBRLightingScale), 0.02);
#endif

#if defined(DYNAMIC_CUBEMAPS)

	if (hasReflectance) {
		float3 V = -normalize(positionWS.xyz);
		float3 R = reflect(-V, normalWS);

		float roughness = 1.0 - glossiness;
		float level = roughness * 8.0;

		sh2 specularLobe = SphericalHarmonics::FauxSpecularLobe(normalWS, V, roughness);

		float3 finalIrradiance = 0;

		float directionalAmbientColorSpecular = Color::RGBToLuminance(Color::Ambient(max(0, SharedData::GetAmbient(R)))) * Color::ReflectionNormalisationScale;

#	if defined(SKYLIGHTING)
		sh2 skylightingSpecularSH = Skylighting::SampleSpecular(skylightingSH, positionMS);
		float skylightingFadeOut = Skylighting::GetHorizontalFadeOutFactor(positionMS);
		float skylightingSpecular = Skylighting::EvaluateSpecular(skylightingSpecularSH, specularLobe, skylightingFadeOut);
		float skylightingVisibility = Skylighting::EvaluateVisibility(skylightingSpecularSH, skylightingFadeOut);
#	endif

#	if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			float3 envSample = EnvTexture.SampleLevel(LinearSampler, R, level);
			float3 fullSample = EnvReflectionsTexture.SampleLevel(LinearSampler, R, level);
			float3 envSpecular, skySpecular;

			if (SharedData::iblSettings.DALCMode >= 2) {
				float envLum = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, R, 15));
				float3 envRadiance = (envSample / max(envLum, 0.001)) * directionalAmbientColorSpecular;
				if (SharedData::InInterior && !eyePixel)
					envRadiance = max(envRadiance, envSample);
				envSpecular = ColorManagement::SceneToLinear(envRadiance) * SharedData::iblSettings.DALCAmount;
				skySpecular = ColorManagement::SceneToLinear(max(0, fullSample - envSample)) * SharedData::iblSettings.SkySpecularIBLScale;
			} else {
				float3 ratio = ImageBasedLighting::GetCachedIBLRatio();
				envSpecular = ColorManagement::SceneToLinear(envSample * ratio) * SharedData::iblSettings.EnvIBLScale;
				skySpecular = ColorManagement::SceneToLinear(max(0, fullSample - envSample)) * SharedData::iblSettings.SkySpecularIBLScale;
			}
#		if defined(SKYLIGHTING)
			envSpecular *= (SharedData::iblSettings.DALCMode == 3) ? skylightingVisibility : 1.0;
			skySpecular *= skylightingSpecular;
#		elif defined(INTERIOR)
			skySpecular = 0;
#		endif
			if (SharedData::InInterior) {
				skySpecular = 0;
			}

			float3 reflectionsSpecular = ColorManagement::SceneToLinear(fullSample) * SharedData::iblSettings.SkySpecularIBLScale;
#		if defined(SKYLIGHTING)
			reflectionsSpecular *= skylightingSpecular;
#		endif
			finalIrradiance = ImageBasedLighting::ApplyAmbientReflectionFallback(envSpecular, skySpecular, reflectionsSpecular, positionWS.xyz);
		} else
#	endif
		{
#	if defined(INTERIOR)
			float3 envSample = EnvTexture.SampleLevel(LinearSampler, R, level);
			float specularIrradianceLuminance = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, R, 15));
			float3 specularIrradiance = (envSample / max(specularIrradianceLuminance, 0.001)) * directionalAmbientColorSpecular;
			if (!eyePixel)
				specularIrradiance = max(specularIrradiance, envSample);
			finalIrradiance = ColorManagement::SceneToLinear(specularIrradiance);
#	elif defined(SKYLIGHTING)
			float3 specularIrradianceReflections = 0.0;
			if (skylightingSpecular > 0.0) {
				specularIrradianceReflections = EnvReflectionsTexture.SampleLevel(LinearSampler, R, level);
				float lum = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(LinearSampler, R, 15));
				specularIrradianceReflections = (specularIrradianceReflections / max(lum, 0.001)) * directionalAmbientColorSpecular;
				specularIrradianceReflections = ColorManagement::SceneToLinear(specularIrradianceReflections);
			}
			float3 specularIrradiance = 0.0;
			if (skylightingSpecular < 1.0) {
				specularIrradiance = EnvTexture.SampleLevel(LinearSampler, R, level);
				float lum = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, R, 15));
				float dalcScaled = ColorManagement::SceneColor::ScaleByLinear(directionalAmbientColorSpecular, skylightingSpecular);
				specularIrradiance = (specularIrradiance / max(lum, 0.001)) * dalcScaled;
				specularIrradiance = ColorManagement::SceneToLinear(specularIrradiance);
			}
			finalIrradiance = lerp(specularIrradiance, specularIrradianceReflections, skylightingSpecular);
#	else
			float3 envSample = EnvReflectionsTexture.SampleLevel(LinearSampler, R, level);
			float specularIrradianceLuminance = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(LinearSampler, R, 15));
			float3 specularIrradiance = (envSample / max(specularIrradianceLuminance, 0.001)) * directionalAmbientColorSpecular;
			if (SharedData::InInterior && !eyePixel)
				specularIrradiance = max(specularIrradiance, envSample);
			finalIrradiance = ColorManagement::SceneToLinear(specularIrradiance);
#	endif
		}

#	if defined(DEBUG_VIEW)
		debugCubemapIrradiance = finalIrradiance;
#	endif

#	if defined(SSGI)
		float3 ssgiIlSpecular;
		SampleSSGISpecular(dispatchID.xy, specularLobe, ssgiAo, ssgiIlSpecular, normalWS, V, roughness);

		finalIrradiance = (finalIrradiance * ssgiAo);

		ssgiIlSpecular = Color::RGBToYCoCg(ssgiIlSpecular);
		if (ssgiIlSpecular.x > 0.0) {
			ssgiIlSpecular = max(0, Color::YCoCgToRGB(float3(ssgiIlSpecular.x, lerp(ssgiIlSpecular.yz, Color::RGBToYCoCg(finalIrradiance).yz, 0.5))));
		} else {
			ssgiIlSpecular = 0;
		}

		finalIrradiance += ssgiIlSpecular;
#	endif

#	if defined(RADIANCE_CASCADES)
		if (rcActive) {
			float specularOcclusion;
			[branch] if (RcBentNormalActive())
				specularOcclusion = GetSpecularOcclusionFromBentNormal(normalWS, V, R, GBuffer::DecodeNormal(RcBentNormalTexture[dispatchID.xy].zw), ao, roughness);
			else specularOcclusion = GetSpecularOcclusionFromAmbientOcclusion(saturate(dot(normalWS, V)), ao, roughness);
			finalIrradiance *= specularOcclusion;
		}
#		if defined(CAPSULE_SHADOWS)
		else
			finalIrradiance *= capsuleVisibility.x;
#		endif
#		if defined(INTERIOR)
		// metals have no diffuse albedo: the gathered light reaches them through their reflectance, in place of the same share of the ambient
		finalIrradiance = max(finalIrradiance, finalIrradiance * SharedData::GetAmbientKept(positionWS.xyz) + rc.rgb);
#		endif
#	elif defined(CAPSULE_SHADOWS)
		finalIrradiance *= capsuleVisibility.x;
#	endif

#	if defined(RADIANCE_REFLECTIONS)
		// Traced and probe light carry their own visibility; only the cubemap share takes the occlusion above.
		if (RrActive()) {
			const float4 rr = RrTexture[dispatchID.xy];
			finalIrradiance = finalIrradiance * rr.a + rr.rgb;
		}
#	endif

		color += reflectance * finalIrradiance;
	}

#endif

	color = ColorManagement::LinearToScene(color);

#if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled && FrameBuffer::ToStandardDepth(depth) < 1 - 1e-6) {
		color.xyz = PhysSky::CompositeAerialPerspective(color.xyz, normalize(positionWS.xyz), dispatchID.xy, length(positionWS.xyz), PhysSky::SampSv);
	}
#endif

#if defined(DEBUG)

	if (uv.x < 0.5 && uv.y < 0.5) {
		color = color;
	} else if (uv.x < 0.5) {
		color = albedo;
	} else if (uv.y < 0.5) {
		color = normalVS;
	} else {
		color = glossiness;
	}

#endif

#if defined(DEBUG_VIEW)

	if (DebugView != 0) {
		float roughness = 1.0 - glossiness;

		if (DebugView == 1) {
			color = albedo;
		} else if (DebugView == 2) {
#	if defined(DYNAMIC_CUBEMAPS)
			color = ReflectanceTexture[dispatchID.xy];
#	else
			color = 0;
#	endif
		} else if (DebugView == 3) {
			color = normalVS;
		} else if (DebugView == 4) {
			color = roughness;
		} else if (DebugView == 5) {
			color = MasksTexture[dispatchID.xy];
		} else if (DebugView == 6) {
			color = inputDiffuseColor;
		} else if (DebugView == 7) {
			color = ColorManagement::LinearToScene(max(specularColor, 0));
		} else if (DebugView == 8) {
#	if defined(RADIANCE_CASCADES)
			color = rcActive ? ColorManagement::LinearToScene(max(RcTexture[dispatchID.xy].rgb, 0)) : 0;
#	elif defined(SSGI)
			color = ColorManagement::LinearToScene(max(ssgiIl, 0));
#	else
			color = 0;
#	endif
		} else if (DebugView == 9) {
#	if defined(RADIANCE_REFLECTIONS)
			color = RrActive() ? ColorManagement::LinearToScene(max(RrTexture[dispatchID.xy].rgb, 0)) : 0;
#	else
			color = 0;
#	endif
		} else if (DebugView == 10) {
#	if defined(DYNAMIC_CUBEMAPS)
			color = ColorManagement::LinearToScene(max(debugCubemapIrradiance, 0));
#	else
			color = 0;
#	endif
		} else if (DebugView == 11) {
			color = ColorManagement::LinearToScene(max(debugDiffuseLighting, 0));
		} else if (DebugView == 12) {
#	if defined(RADIANCE_CASCADES)
			color = ao;
#	elif defined(SSGI)
			color = ssgiAo;
#	else
			color = 1.0;
#	endif
		}
	}

#endif

	MainRW[dispatchID.xy] = float4(PreExposure::Encode(color), 1.0);
	NormalTAAMaskSpecularMaskRW[dispatchID.xy] = float4(GBuffer::EncodeNormalVanilla(normalVS), 0.0, 0.0);
}
