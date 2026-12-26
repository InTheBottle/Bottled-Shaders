#ifndef LIGHT_BLEED_FIX_HLSLI
#define LIGHT_BLEED_FIX_HLSLI

#include "Common/BottledRegisters.hlsli"

namespace LightBleedFix
{
	// A light's cube + 1 in its flags, 0 without one. LightLimitFix::kLightBleedShift
	static const uint CubeShift = 17;
	static const uint CubeMask = 31;

	struct OccluderLight
	{
		float3 PositionWS;
		float Radius;
		float Softness;
		float3 pad0;
	};

	// Distance / radius to the nearest wall, six slices a light: axis * 2, plus 1 for the negative side (OccluderCube.h).
	Texture2DArray<float> OccluderDepth : register(LIGHT_BLEED_DEPTH_REGISTER);
	StructuredBuffer<OccluderLight> OccluderLights : register(LIGHT_BLEED_LIGHTS_REGISTER);

	static const float FaceSize = 256.0;
	static const float Bias = 0.01;

	static const float2 PcfTaps[8] = {
		float2(-0.326212, -0.405805), float2(-0.840144, -0.073580),
		float2(-0.695914, 0.457137), float2(-0.203345, 0.620716),
		float2(0.962340, -0.194983), float2(0.473434, -0.480026),
		float2(0.519456, 0.767022), float2(0.185461, -0.893124)
	};

	uint GetCube(uint lightFlags)
	{
		return (lightFlags >> CubeShift) & CubeMask;
	}

	float GetOccluderDistance(float3 direction, uint cube)
	{
		const float3 size = abs(direction);
		const uint axis = size.x >= size.y && size.x >= size.z ? 0 : (size.y >= size.z ? 1 : 2);
		const float3 turned = axis == 0 ? direction : (axis == 1 ? direction.yzx : direction.zxy);
		const float2 uv = turned.yz / max(abs(turned.x), 1e-6) * 0.5 + 0.5;
		const uint2 texel = uint2(clamp(uv * FaceSize, 0.0, FaceSize - 1.0));
		return OccluderDepth.Load(int4(texel, cube * 6 + axis * 2 + (turned.x < 0.0 ? 1 : 0), 0));
	}

	float GetVisibility(uint lightFlags, float3 pixelWS)
	{
		const uint cube = GetCube(lightFlags) - 1;
		const OccluderLight light = OccluderLights[cube];
		const float3 toPixel = pixelWS - light.PositionWS;
		const float pixelDistance = length(toPixel);
		const float dist = min(pixelDistance / light.Radius, 1.0);

		float lit = 0.0;
		[branch] if (light.Softness <= 0.001)
		{
			lit = dist - Bias <= GetOccluderDistance(toPixel, cube) ? 1.0 : 0.0;
		}
		else
		{
			const float3 dir = toPixel / max(pixelDistance, 1e-6);
			const float3 right = normalize(cross(abs(dir.z) < 0.99 ? float3(0, 0, 1) : float3(1, 0, 0), dir));
			const float3 up = cross(dir, right);
			const float bias = Bias + 0.5 * light.Softness / light.Radius;
			[unroll] for (uint i = 0; i < 8; i++)
			{
				const float3 tap = toPixel + (right * PcfTaps[i].x + up * PcfTaps[i].y) * light.Softness;
				lit += dist - bias <= GetOccluderDistance(tap, cube) ? 0.125 : 0.0;
			}
		}
		return lit;
	}
}

#endif
