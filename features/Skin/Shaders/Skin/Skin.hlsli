#ifndef __SKIN_HLSLI__
#define __SKIN_HLSLI__

#include "Common/Color.hlsli"
#include "Common/LightingCommon.hlsli"
#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"
#include "Skin/SkinShading.hlsli"

namespace Skin
{
	float CalculateCurvature(float3 N)
	{
		const float3 dNdx = ddx(N);
		const float3 dNdy = ddy(N);
		return length(float2(dot(dNdx, dNdx), dot(dNdy, dNdy)));
	}

#if defined(PSHADER)
	cbuffer SkinPerGeometry : register(b7)
	{
		float4 skinPerGeometry;
		float4 skinMaterialFlags;
		SharedData::SkinData skinPerGeometryProfile;
		float4 skinGearParams;
	};

	SharedData::SkinData GetSkinData()
	{
		return skinPerGeometryProfile;
	}
#else
	SharedData::SkinData GetSkinData()
	{
		return SharedData::skinData;
	}
#endif
#if defined(CS_SKIN_SHADING)
	Texture2D<float4> TexSkinDetailNormal : register(t72);
	SamplerState DetailSampler : register(s15);

	Lobes GetLobes(MaterialProperties material)
	{
		Lobes lobes;
		lobes.Roughness = material.Roughness;
		lobes.RoughnessSecondary = material.RoughnessSecondary;
		lobes.SecondarySpecIntensity = material.SecondarySpecIntensity;
		lobes.F0 = material.F0;
		lobes.SpecularEnergyCompensation = material.DirectSpecularEnergyCompensation;
		lobes.FuzzWeight = material.FuzzWeight;
		lobes.FuzzRoughness = material.FuzzRoughness;
		lobes.FuzzColor = material.FuzzColor;
		return lobes;
	}

	float FilterRoughness(float roughness, float3 normalDx, float3 normalDy)
	{
		const float variance = 0.25 * (dot(normalDx, normalDx) + dot(normalDy, normalDy));
		const float alpha = roughness * roughness;
		return sqrt(sqrt(saturate(alpha * alpha + min(2.0 * variance, 0.18))));
	}

	float NormalMapShadow(Texture2D<float4> normalTexture, SamplerState normalSampler, float2 uv, float3x3 decode, float3x3 frame, float3 lightDir, float worldPerUV, float footprint, float4 shadowParams)
	{
		const float maxSlope = 2.7;
		const float3 localLight = mul(frame, lightDir);
		const float lengthXY = length(localLight.xy);
		if (lengthXY < 1e-3)
			return 1.0;
		const float tanElevation = max(localLight.z, 0.0) / lengthXY;
		if (tanElevation >= maxSlope)
			return 1.0;

		const float2 dir = localLight.xy / lengthXY;
		const float uvPerWorld = rcp(max(worldPerUV, 1e-4));
		const float traceLength = shadowParams.y;
		const float hardness = shadowParams.z;
		float2 dimensions;
		normalTexture.GetDimensions(dimensions.x, dimensions.y);
		const float texDim = max(dimensions.x, dimensions.y);

		const uint stepCount = 8;
		float height = 0.0;
		float occlusion = 0.0;
		float previousEnd = 0.0;
		[loop] for (uint i = 1; i <= stepCount; i++)
		{
			const float t = (float)i / (float)stepCount;
			const float end = traceLength * t * t;
			const float stepLength = end - previousEnd;
			const float2 sampleUV = uv + dir * ((previousEnd + stepLength * 0.5) * uvPerWorld);
			const float mipLevel = log2(max(max(footprint, stepLength * uvPerWorld) * texDim, 1.0));
			const float3 encoded = normalTexture.SampleLevel(normalSampler, sampleUV, mipLevel).xyz;
#	if defined(MODELSPACENORMALS)
			const float3 n = mul(frame, normalize(mul(decode, encoded.xzy * 2.0 - 1.0)));
#	else
			const float3 n = mul(frame, normalize(mul(decode, encoded * 2.0 - 1.0)));
#	endif
			const float slope = -dot(n.xy, dir) / max(n.z, 0.35);
			height += stepLength * (slope - tanElevation);
			occlusion = max(occlusion, height / end * (1.0 - t * t));
			if (occlusion * hardness >= 1.0 || height + (maxSlope - tanElevation) * (traceLength - end) <= 0.0)
				break;
			previousEnd = end;
		}
		return 1.0 - saturate(occlusion * hardness) * shadowParams.x;
	}

	float3 PenumbraScattering(float shadow)
	{
		const float3 bleed = float3(0.6, 0.15, 0.1);
		const float s = saturate(shadow);
		return s + bleed * s * (1.0 - s);
	}

	void SkinDirectLightInput(
		out DirectLightingOutput lightingOutput,
		DirectContext context,
		MaterialProperties material)
	{
		lightingOutput = (DirectLightingOutput)0;
		context.lightColor *= Color::PBRLightingCompensation * PenumbraScattering(context.detailedShadow);

		SharedData::SkinData skinData = GetSkinData();
#	if defined(DEFERRED)
		const float wrapStrength = 0.0;
#	else
		const float wrapStrength = saturate(skinData.sssParams.z);
#	endif
		DirectLight(GetLobes(material), context.worldNormal, context.viewDir, context.lightDir, context.halfVector, context.lightColor, context.lightDisk, wrapStrength, lightingOutput.diffuse, lightingOutput.specular);

		float3 sssTransmittance = SSSSTransmittance(
									  0.0f,
									  max(skinData.sssParams.y, 1e-4f),
									  dot(context.worldNormal, context.lightDir),
									  material.Thickness,
									  context.lightDisk) *
		                          skinData.sssParams.x * skinData.sssParams.w;
		lightingOutput.transmission = min(sssTransmittance * context.lightColor * context.softShadow * material.BaseColor, context.lightColor);
	}

	void SkinIndirectLobeWeights(
		out IndirectLobeWeights lobeWeights,
		MaterialProperties material,
		IndirectContext context)
	{
		lobeWeights = (IndirectLobeWeights)0;

		const float3 N = context.worldNormal;
		const float3 V = context.viewDir;

		float3 R = reflect(-V, N);
		float horizon = min(1.0 + dot(R, context.vertexNormal), 1.0);
		horizon *= horizon;

		IndirectLight(GetLobes(material), material.BaseColor, material.AO, saturate(dot(N, V)), horizon, lobeWeights.diffuse, lobeWeights.specular);
	}
#endif

	float2 GetWetness(float z, float3 modelNormal)
	{
#if defined(SKIN)
		static const bool sheltersUpward = false;
#else
		static const bool sheltersUpward = true;
#endif
		return GetWetness(skinPerGeometry, z, modelNormal, sheltersUpward);
	}

	/** @brief Random::perlinNoise as a loop, which keeps it out of the way of the many surfaces that never evaluate it. */
	float GearNoise(float3 position)
	{
		const float3 cell = floor(position);
		const float3 f = position - cell;
		const float3 u = f * f * (3.0 - 2.0 * f);
		float noise = 0.0;
		[loop] for (uint i = 0; i < 8; i++)
		{
			const uint3 corner = uint3(i, i >> 1, i >> 2) & 1;
			const float3 blend = float3(corner.y ? f.x : u.x, u.yz);
			const float3 weight = corner ? blend : 1.0 - blend;
			noise += weight.x * weight.y * weight.z * dot(Random::perlinGradient(Random::murmur3(asuint(int3(cell)) + corner, 0x578437ADu)), f - corner);
		}
		return noise;
	}
}

#endif  // __SKIN_HLSLI__
