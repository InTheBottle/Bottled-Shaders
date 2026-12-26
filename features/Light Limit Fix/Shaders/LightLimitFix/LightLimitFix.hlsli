#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"

#include "Common/Game.hlsli"
#include "LightLimitFix/Attenuation.hlsli"
#include "Common/NamespacedCBuffer.hlsli"
#include "Common/OrgResources.hlsli"
#include "Common/DCLFObjects.hlsli"

namespace LightLimitFix
{

#include "LightLimitFix/Common.hlsli"

#if defined(CS_ORG_BINDLESS) && defined(ORG_HEADER_RESOURCES)
	// An ORG pass shader (ORG_HEADER_RESOURCES): the draw's strict lights are a latch region, an EXTERN_LATCH entry of the
	// shader's resource list (Common/OrgResources.hlsli), with the cbuffer's layout. The names below read it.
	struct StrictLightDataValues
	{
		uint NumStrictLights;
		int RoomIndex;
		uint ShadowBitMask;
		uint FirstPerson;
		float4 WorldEyePosition;
		Light StrictLights[15];
	};
	ORG_RESOURCE(LATCH, StrictLightDataValues, StrictLightData, 3)
	static const uint NumStrictLights = StrictLightData.NumStrictLights;
	static const int RoomIndex = StrictLightData.RoomIndex;
	static const uint ShadowBitMask = StrictLightData.ShadowBitMask;
	static const uint FirstPerson = StrictLightData.FirstPerson;
	static const float4 WorldEyePosition = StrictLightData.WorldEyePosition;
	static const Light StrictLights[15] = StrictLightData.StrictLights;
	int RoomIndexOf() { return RoomIndex; }
	uint ShadowBitMaskOf() { return ShadowBitMask; }
#else
	cbuffer StrictLightData : register(b3)
	{
		uint NSCB(LightLimitFix, NumStrictLights);
		int NSCB(LightLimitFix, RoomIndex);
		uint NSCB(LightLimitFix, ShadowBitMask);
		uint NSCB(LightLimitFix, FirstPerson);
		float4 NSCB(LightLimitFix, WorldEyePosition);
		Light NSCB(LightLimitFix, StrictLights)[15];
	};
	NSCB_ALIAS(LightLimitFix, uint, NumStrictLights)
#if defined(DCLF_BINDLESS_DRAW)
	// Drawcall Limit Fix supplies these two per object from its own record, so that the StrictLightData
	// buffer stops being what makes a draw's binding record unique - DCLF writes nothing else into it, and
	// with NumStrictLights at 0 the StrictLights tail is never read. The cbuffer above keeps its
	// declaration and its layout: only the names change source, and NSCB_ALIAS is already exactly this
	// shape of static under DXC. Every other includer of this header compiles the aliases unchanged.
	// Read where used, not as statics: a plain draw's object word (DCLF_PULLED) is its sequence's, which its main loads after the
	// statics are initialised.
	int RoomIndexOf() { return DCLFObjects[DCLFObjectIndex].RoomIndex; }
	// The shadow lights are the draw's, selected by BuildDrawsCS this frame (the object word), not the record's; as the host shader
	// narrows them (Lighting.hlsl: none for a pass without DefShadow).
#	if defined(DCLF_SHADOW_LIGHT_MASK)
	uint ShadowBitMaskOf() { return DCLF_SHADOW_LIGHT_MASK; }
#	else
	uint ShadowBitMaskOf() { return DCLFLocalShadowMask; }
#	endif
#else
	NSCB_ALIAS(LightLimitFix, int, RoomIndex)
	NSCB_ALIAS(LightLimitFix, uint, ShadowBitMask)
	int RoomIndexOf() { return RoomIndex; }
	uint ShadowBitMaskOf() { return ShadowBitMask; }
#endif  // DCLF_BINDLESS_DRAW
	NSCB_ALIAS(LightLimitFix, uint, FirstPerson)
	NSCB_ALIAS(LightLimitFix, float4, WorldEyePosition)
	NSCB_ARRAY_ALIAS(LightLimitFix, Light, StrictLights, 15)
#endif  // CS_ORG_BINDLESS && ORG_HEADER_RESOURCES

	// The first-person pass moves CameraPosAdjust near the world origin.
	float3 GetWorldEyePosition()
	{
		return FirstPerson ? WorldEyePosition.xyz : FrameBuffer::CameraPosAdjust.xyz;
	}

	ORG_HEADER_SRV(StructuredBuffer<Light>, lights, 35)
	ORG_HEADER_SRV(StructuredBuffer<uint>, lightList, 36)       //MAX_CLUSTER_LIGHTS * 16^3
	ORG_HEADER_SRV(StructuredBuffer<LightGrid>, lightGrid, 37)  //16^3

#include "LightLimitFix/LocalShadowProjection.hlsli"

	ORG_HEADER_SRV(StructuredBuffer<LocalShadowData>, LocalShadows, 102)
	ORG_HEADER_SRV(Texture2DArray<float>, LocalShadowMaps, 103)

	bool GetClusterIndex(in float2 uv, in float z, inout uint clusterIndex)
	{
		const uint3 clusterSize = SharedData::lightLimitFixSettings.ClusterSize.xyz;

		if (!FrameBuffer::FrameParams.y)  // Fix first person lights
			uv = 0.5;

		z = max(z, SharedData::CameraData.y);

		uint clusterZ = log(z / SharedData::CameraData.y) * clusterSize.z / log(SharedData::CameraData.x / SharedData::CameraData.y);
		uint3 cluster = uint3(uint2(uv * clusterSize.xy), clusterZ);

		// Bounds validation to prevent out-of-range cluster indices
		if (any(cluster >= clusterSize))
			return false;

		clusterIndex = cluster.x + (clusterSize.x * cluster.y) + (clusterSize.x * clusterSize.y * cluster.z);
		return true;
	}

	static const uint ROOM_FLAG_COUNT = 128;  // Bits in Light::roomFlags

	bool IsLightIgnored(Light light)
	{
		if (light.lightFlags & LightLimitFix::LightFlags::Shadow) {
			return !(ShadowBitMaskOf() & (1 << light.shadowLightIndex));
		}

		// The unsigned compare also rejects -1, which means no room
		const int roomIndex = RoomIndexOf();
		if (!(light.lightFlags & LightFlags::PortalStrict) || (uint)roomIndex >= ROOM_FLAG_COUNT)
			return false;

		// Index the word directly: NVIDIA drivers miscompile an unrolled loop here in unoptimized shaders
		return !(light.roomFlags[(uint)roomIndex >> 5] & (1u << (roomIndex & 31)));
	}

	float2x2 GetShadowRotationMatrix(float noise)
	{
		float angle = noise * Math::TAU;
		float sinAngle, cosAngle;
		sincos(angle, sinAngle, cosAngle);
		return float2x2(cosAngle, sinAngle, -sinAngle, cosAngle);
	}

	/** @brief Bilinear PCF tap equivalent to SampleCmpLevelZero; the host shaders have no comparison sampler bound, so this uses Gather. */
	float SampleLocalShadowTap(Texture2DArray<float> shadowMaps, SamplerState samp, uint slice, float2 uv, float receiverDepth, float texel)
	{
		float2 texelPosition = uv / texel - 0.5;
		float2 weight = frac(texelPosition);
		float4 lit = float4(shadowMaps.GatherRed(samp, float3((floor(texelPosition) + 1.0) * texel, slice)) >= receiverDepth);
		return lerp(lerp(lit.w, lit.z, weight.x), lerp(lit.x, lit.y, weight.x), weight.y);
	}

	float2 ClampToParaboloidRim(float2 uv, bool omni, bool lowerHalf, float rimRadius)
	{
		float2 q = float2(2.0 * uv.x - 1.0, omni ? (lowerHalf ? 3.0 - 4.0 * uv.y : 4.0 * uv.y - 1.0) : 2.0 * uv.y - 1.0);
		float q2 = dot(q, q);
		float2 clamped = uv;
		[branch] if (q2 > rimRadius * rimRadius)
		{
			q *= rimRadius * rsqrt(q2);
			clamped = float2(q.x * 0.5 + 0.5, omni ? (lowerHalf ? 3.0 - q.y : q.y + 1.0) * 0.25 : q.y * 0.5 + 0.5);
		}
		return clamped;
	}

	float SampleLocalShadowPCF(Texture2DArray<float> shadowMaps, SamplerState samp, uint slice, float2 uv, float receiverDepth, float noise, float2 clampMin, float2 clampMax, float texel, uint sampleCount, float radiusUV,
		bool paraboloid = false, bool omni = false, bool lowerHalf = false)
	{
		float shadow = 0.0;
		const float rimRadius = 1.0 - (omni ? 4.0 : 2.0) * texel;
		[branch] if (sampleCount <= 1)
		{
			float2 tapUV = paraboloid ? ClampToParaboloidRim(uv, omni, lowerHalf, rimRadius) : uv;
			shadow = SampleLocalShadowTap(shadowMaps, samp, slice, clamp(tapUV, clampMin, clampMax), receiverDepth, texel);
		}
		else
		{
			const float2x2 rotationMatrix = GetShadowRotationMatrix(noise);
			const uint stride = sampleCount >= 8 ? 1 : 2;
			float sum = 0.0;
			// Unrolled, so that each tap's offset is a constant. Indexing the table costs more than the longer code.
			[unroll] for (uint i = 0; i < 8; ++i)
			{
				[branch] if (stride == 2 && (i & 1) != 0)
					continue;
				float2 tapUV = uv + mul(Random::SpiralSampleOffset8(i), rotationMatrix) * radiusUV;
				if (paraboloid)
					tapUV = ClampToParaboloidRim(tapUV, omni, lowerHalf, rimRadius);
				sum += SampleLocalShadowTap(shadowMaps, samp, slice, clamp(tapUV, clampMin, clampMax), receiverDepth, texel);
			}
			shadow = sum * (stride == 1 ? 0.125 : 0.25);
		}
		return shadow;
	}

	float SampleLocalShadow(Texture2DArray<float> shadowMaps, SamplerState samp, uint slice, float4 positionLS, float4 params, float coneExponent, float noise, float texel, uint sampleCount, float radiusUV, float backHalfShadow)
	{
		const LocalShadowLookup lookup = GetLocalShadowLookup(positionLS, params, coneExponent, texel);
		// An unsampled hemisphere position is behind the light.
		const float unsampled = (uint)params.x == LOCAL_SHADOW_TYPE_HEMISPHERE ? backHalfShadow : lookup.unsampled;
		return lookup.sampled ? SampleLocalShadowPCF(shadowMaps, samp, slice, lookup.uv, lookup.receiverDepth, noise, lookup.clampMin, lookup.clampMax, texel,
									sampleCount, radiusUV, lookup.paraboloid, lookup.omni, lookup.lowerHalf) * lookup.scale :
		                        unsampled;
	}

	// position is relative to eyePosition; each cached projection is relative to its own Origin.
	// Shadow behind a hemisphere light; Skyrim's vanilla mask leaves it lit.
	float GetLocalShadow(Texture2DArray<float> shadowMaps, SamplerState samp, LocalShadowData data, uint slice, float3 position, float3 eyePosition, float3 towardLight, bool skinnedReceiver, float noise, float texel, uint sampleCount, float radiusUV, float backHalfShadow = 1.0)
	{
		float rawShadow = 1.0;
		float fade = 0.0;

		[branch] if (data.Params.y > 0.0)
		{
			fade = data.Params.w;
			const float3 shadowPosition = position + (eyePosition - data.Origin.xyz) + towardLight * (skinnedReceiver ? data.Params2.y : 0.0);
			rawShadow = SampleLocalShadow(shadowMaps, samp, slice, mul(data.ShadowProj, float4(shadowPosition, 1.0)), data.Params, data.Params2.x, noise, texel, sampleCount, radiusUV, backHalfShadow);
		}

		return lerp(1.0, rawShadow, fade);
	}

	// The cached shadow of a slot. A light loop has little room in registers, so this reads the record piece by piece instead of
	// holding its 28 values at once.
	float GetLocalShadow(SamplerState samp, uint slice, float3 position, float3 eyePosition, float3 towardLight, bool skinnedReceiver, float noise, float backHalfShadow = 1.0)
	{
		float rawShadow = 1.0;
		float fade = 0.0;
		const float4 params = LocalShadows[slice].Params;

		[branch] if (params.y > 0.0)
		{
			fade = params.w;
			const float2 params2 = LocalShadows[slice].Params2.xy;
			const float3 shadowPosition = position + (eyePosition - LocalShadows[slice].Origin.xyz) + towardLight * (skinnedReceiver ? params2.y : 0.0);
			float4 positionLS = LocalShadows[slice].ShadowProj._m00_m10_m20_m30 * shadowPosition.x;
			positionLS = LocalShadows[slice].ShadowProj._m01_m11_m21_m31 * shadowPosition.y + positionLS;
			positionLS = LocalShadows[slice].ShadowProj._m02_m12_m22_m32 * shadowPosition.z + positionLS;
			positionLS += LocalShadows[slice].ShadowProj._m03_m13_m23_m33;
			rawShadow = SampleLocalShadow(LocalShadowMaps, samp, slice, positionLS, params, params2.x, noise,
				SharedData::lightLimitFixSettings.LocalShadowTexelSize, SharedData::lightLimitFixSettings.LocalShadowSamples, SharedData::lightLimitFixSettings.LocalShadowFilterRadius, backHalfShadow);
		}

		return lerp(1.0, rawShadow, fade);
	}

	/** @brief Linearized depth below which the first-person viewmodel is drawn, in its compressed depth range; occluders there are not part of the world. */
	float GetFirstPersonMaxDepth()
	{
		return SharedData::CameraData.y * 1.1;
	}

	static const float CONTACT_SHADOW_REFERENCE_DEPTH = 100.0;

	static const float CONTACT_SHADOW_START_PIXELS = 1.0;

	static const float CONTACT_SHADOW_FADE_PIXELS = 2.0;

	static const float CONTACT_SHADOW_MIN_RAY_DEPTH = 1.0;

	static const float CONTACT_SHADOW_MARCH_EXPONENT = 2.0;

	static const float CONTACT_SHADOW_RAY_END_FADE = 4.0;

	static const float CONTACT_SHADOW_DEPTH_BIAS = 2.0 / 65536.0;

	// Share of the sun and sky light on a pixel below which a local light's shadow cannot be seen, and the share it reaches full strength at.
	static const float CONTACT_SHADOW_MIN_LIGHT_SHARE = 0.005;
	static const float CONTACT_SHADOW_FULL_LIGHT_SHARE = 0.02;

	// Rotated-grid sub-pixel offsets in pixels; 2x uses entries 0 and 2, 4x adds 1 and 3 where those two disagree.
	float2 GetContactShadowSubSampleOffset(uint index)
	{
		const float2 offset = (index & 1) ? float2(0.125, -0.375) : float2(-0.375, -0.125);
		return (index & 2) ? -offset : offset;
	}

	struct ContactShadowRay
	{
		float2 uvOrigin;
		float2 uvDelta;
		float2 inverseDepth;
		float tMax;
	};

	float2 ClipToUV(float4 clipPosition)
	{
		return (clipPosition.xy / clipPosition.w) * float2(0.5, -0.5) + 0.5;
	}

	ContactShadowRay GetContactShadowRay(float3 viewPosition, float3 endPosition)
	{
		ContactShadowRay ray;
		ray.uvOrigin = ClipToUV(mul(FrameBuffer::CameraProj, float4(viewPosition, 1.0)));
		ray.uvDelta = ClipToUV(mul(FrameBuffer::CameraProj, float4(endPosition, 1.0))) - ray.uvOrigin;
		ray.inverseDepth.x = rcp(viewPosition.z);
		ray.inverseDepth.y = rcp(endPosition.z) - ray.inverseDepth.x;

		const float2 room = saturate(lerp(ray.uvOrigin, 1.0 - ray.uvOrigin, step(0.0, ray.uvDelta)));
		const float2 axisT = room / max(abs(ray.uvDelta), 1e-7);
		ray.tMax = min(1.0, min(axisT.x, axisT.y));
		return ray;
	}

	float GetContactShadowRayT(ContactShadowRay ray, float u)
	{
		return ray.tMax * pow(u, CONTACT_SHADOW_MARCH_EXPONENT);
	}

	float GetContactShadowRayDepth(ContactShadowRay ray, float t)
	{
		return rcp(ray.inverseDepth.x + ray.inverseDepth.y * t);
	}

	float GetContactShadowRayPixels(ContactShadowRay ray)
	{
		const float2 pixelScale = FrameBuffer::DynamicResolutionParams1.xy * SharedData::BufferDim.xy;
		return length(ray.uvDelta * ray.tMax * pixelScale);
	}

	float2 GetContactShadowSceneDepths(SamplerState samp, float2 uv)
	{
		const float2 texel = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(uv) * SharedData::BufferDim.xy - 0.5;
		const float2 maxBase = floor(FrameBuffer::DynamicResolutionParams1.xy * SharedData::BufferDim.xy) - 2.0;
		const float2 base = clamp(floor(texel), 0.0, maxBase);
		const float2 weight = saturate(texel - base);
		const float2 gatherUV = (base + 1.0) * SharedData::BufferDim.zw;

		const float4 depths = SharedData::DepthTexture.GatherRed(samp, gatherUV);
		const float filtered = lerp(lerp(depths.w, depths.z, weight.x), lerp(depths.x, depths.y, weight.x), weight.y);
		const uint nearestIndex = weight.x < 0.5 ? (weight.y < 0.5 ? 3 : 0) : (weight.y < 0.5 ? 2 : 1);
		const float nearest = depths[nearestIndex];

		const float2 linearDepths = SharedData::GetScreenDepths(float4(filtered, nearest, 0, 0)).xy;
		return float2(max(linearDepths.x, linearDepths.y), min(linearDepths.x, linearDepths.y));
	}

	// Screen-space contact shadow for a local light: marches the depth buffer from the shaded
	// point toward the light and returns a visibility multiplier in [0, 1].
	float ContactShadows(SamplerState samp, float3 viewPosition, float noise, float3 lightVectorVS, float lightDistance, uint contactShadowSteps, float strengthScale)
	{
		float occlusion = 0.0;

		[branch] if (contactShadowSteps > 0)
		{
			const float thickness = SharedData::lightLimitFixSettings.ContactShadowDepthThickness;
			const float depthBias = CONTACT_SHADOW_DEPTH_BIAS * SharedData::CameraData.z / SharedData::CameraData.w;

			const float3 lightDirectionVS = lightVectorVS * rcp(max(lightDistance, 1e-3));
			const float perspectiveScale = max(viewPosition.z, CONTACT_SHADOW_REFERENCE_DEPTH) / CONTACT_SHADOW_REFERENCE_DEPTH;
			float rayLength = min(SharedData::lightLimitFixSettings.ContactShadowLength * perspectiveScale, lightDistance);
			rayLength = min(rayLength, (viewPosition.z - CONTACT_SHADOW_MIN_RAY_DEPTH) / max(-lightDirectionVS.z, 1e-6));

			const ContactShadowRay ray = GetContactShadowRay(viewPosition, viewPosition + lightDirectionVS * max(rayLength, 0.0));
			const float rayPixels = GetContactShadowRayPixels(ray);
			const float footprintFade = saturate((rayPixels - CONTACT_SHADOW_START_PIXELS) / CONTACT_SHADOW_FADE_PIXELS);

			[branch] if (footprintFade > 0.0)
			{
				const uint marchSteps = clamp((uint)ceil(rayPixels - CONTACT_SHADOW_START_PIXELS), 1u, contactShadowSteps);
				const uint subSamples = clamp(SharedData::lightLimitFixSettings.ContactShadowSubSamples, 1u, 4u);
				const float uStart = sqrt(CONTACT_SHADOW_START_PIXELS / rayPixels);
				const float uScale = (1.0 - uStart) / float(marchSteps);
				const float originDepth = rcp(ray.inverseDepth.x);
				const float2 pixelUV = rcp(FrameBuffer::DynamicResolutionParams1.xy * SharedData::BufferDim.xy);
				const float2x2 subSampleRotation = GetShadowRotationMatrix(noise);
				float occlusionSum = 0.0;
				uint hits = 0;
				uint traced = 0;
				uint sampleLimit = subSamples;
				[loop] for (uint s = 0; s < sampleLimit; s++)
				{
					float2 uvOrigin = ray.uvOrigin;
					[branch] if (subSamples > 1)
						uvOrigin += mul(GetContactShadowSubSampleOffset(subSamples == 2 ? s * 2 : (s << 1 | s >> 1)), subSampleRotation) * pixelUV;
					traced++;
					const float jitter = 1.0 - frac(noise + float(s) * 0.3819660113);
					float previousRayDepth = originDepth;
					[loop] for (uint i = 0; i < marchSteps; i++)
					{
						const float t = GetContactShadowRayT(ray, uStart + (float(i) + jitter) * uScale);
						const float rayDepth = GetContactShadowRayDepth(ray, t);
						const float2 sceneDepths = GetContactShadowSceneDepths(samp, uvOrigin + ray.uvDelta * t);
						const float stepDepth = abs(rayDepth - previousRayDepth);
						previousRayDepth = rayDepth;

						[branch] if (sceneDepths.y > GetFirstPersonMaxDepth() && rayDepth > sceneDepths.x * (1.0 + sceneDepths.x * depthBias))
						{
							if (rayDepth - sceneDepths.y < max(thickness, stepDepth)) {
								occlusionSum += saturate((1.0 - t) * CONTACT_SHADOW_RAY_END_FADE);
								hits++;
								break;
							}
						}
					}
					if (s == 1)
						sampleLimit = hits == 1 ? subSamples : 2;
				}
				occlusion = footprintFade * occlusionSum / float(traced);
			}
		}

		return 1.0 - occlusion * SharedData::lightLimitFixSettings.ContactShadowStrength * strengthScale;
	}

	float3 GetVisibleSurfacePositionFromDepth(float3 viewPosition, float visibleDepth)
	{
		[flatten] if (visibleDepth > GetFirstPersonMaxDepth() && visibleDepth < viewPosition.z)
			viewPosition *= visibleDepth / viewPosition.z;
		return viewPosition;
	}

	float3 GetVisibleSurfacePosition(float3 viewPosition, float2 pixelPosition)
	{
		return GetVisibleSurfacePositionFromDepth(viewPosition, SharedData::GetScreenDepth(SharedData::DepthTexture.Load(int3(pixelPosition, 0)).x));
	}

	float GetContactShadowLightWeight(float lightLuminance, float backgroundLuminance)
	{
		const float share = lightLuminance / max(backgroundLuminance, 1e-6);
		return saturate((share - CONTACT_SHADOW_MIN_LIGHT_SHARE) / (CONTACT_SHADOW_FULL_LIGHT_SHARE - CONTACT_SHADOW_MIN_LIGHT_SHARE));
	}

	uint GetContactShadowSteps(float viewDepth, out float strengthScale)
	{
		uint steps = 0;
		strengthScale = 0.0;
		[branch] if (SharedData::lightLimitFixSettings.EnableContactShadows)
		{
			const float requestedSteps = SharedData::lightLimitFixSettings.ContactShadowMaxSteps * (1.0 - saturate(viewDepth / SharedData::lightLimitFixSettings.ContactShadowMaxDistance));
			steps = (uint)round(requestedSteps);
			strengthScale = saturate(2.0 * requestedSteps - 1.0);
		}
		return steps;
	}

	// For receivers that skip a caster until it is cached: fades in the whole light, not just its shadow.
	float GetLocalShadowWithLightFade(SamplerState samp, uint slice, float3 position, float3 eyePosition, float3 towardLight, bool skinnedReceiver, float noise, float backHalfShadow = 1.0)
	{
		LocalShadowData data = LocalShadows[slice];
		const float fadeIn = data.Params.w;
		data.Params.w = 1.0;
		return fadeIn * GetLocalShadow(LocalShadowMaps, samp, data, slice, position, eyePosition, towardLight, skinnedReceiver, noise,
							SharedData::lightLimitFixSettings.LocalShadowTexelSize, SharedData::lightLimitFixSettings.LocalShadowSamples, SharedData::lightLimitFixSettings.LocalShadowFilterRadius, backHalfShadow);
	}
}
