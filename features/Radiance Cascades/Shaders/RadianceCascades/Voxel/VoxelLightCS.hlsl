// Lights one slab of one clipmap level: each surface voxel gets the radiance leaving each of its six faces, from the sun and sky outdoors, the game's ambient indoors,
// Light Limit Fix's lights and its own emission, with every shadow and sky test traced through the clipmap. Faces are stacked along x.

#include "Common/ColorManagement.hlsli"
#include "Common/SharedData.hlsli"
#include "LightLimitFix/Attenuation.hlsli"
#if defined(PHYSICAL_SKY)
#	include "PhysicalSky/Common.hlsli"
SamplerState LinearSampler : register(s0);
#endif

Texture3D<uint> Geometry : register(t0);
Texture3D<uint> Albedo : register(t1);
Texture3D<uint> Emissive : register(t2);
StructuredBuffer<LightLimitFix::Light> Lights : register(t3);
RWTexture3D<float3> Radiance : register(u0);

#include "RadianceCascades/Voxel/VoxelTrace.hlsli"

static const uint kSunSteps = 48;
static const uint kSkySteps = 24;
static const uint kLightSteps = 32;
static const float kSunSpread = 0.25;  // voxel width per unit of distance a sun or sky ray coarsens to, so it reaches the clipmap's edge
static const float kSkySpread = 0.5;
static const float kLightSpread = 0.25;
static const float kOffset = 0.6;  // voxels a ray starts off its own surface, along the face and the ray
static const uint kSkyRayCount = 5;
static const float3 kSkyRays[kSkyRayCount] = { float3(0, 0, 1), float3(0.7071, 0, 0.7071), float3(-0.7071, 0, 0.7071), float3(0, 0.7071, 0.7071), float3(0, -0.7071, 0.7071) };
static const float3 kFaceNormals[6] = { float3(1, 0, 0), float3(-1, 0, 0), float3(0, 1, 0), float3(0, -1, 0), float3(0, 0, 1), float3(0, 0, -1) };

void Store(uint3 texel, uint face, float3 value)
{
	Radiance[uint3(texel.x + face * kVoxelDim, texel.y, texel.z)] = value;
}

[numthreads(4, 4, 4)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint level = LightLevel;
	const int3 voxel = LevelOrigin[level].xyz + int3(dtid.xy, dtid.z + LightSlice * kLightSlabDepth);
	const uint3 texel = VoxelTexel(voxel, level);
	const uint geometry = Geometry[texel];
	if (!(geometry & (kVoxelFaceMask | kVoxelGlow)))
		return;

	const float3 emission = ColorManagement::SceneToLinear(UnpackEmissive(Emissive[texel]));
	const uint faces = geometry & kVoxelFaceMask;
	if (faces == 0) {
		[unroll] for (uint f = 0; f < 6; ++f)
			Store(texel, f, emission);
		return;
	}

	const float size = VoxelSize(level);
	const float3 centre = (voxel + 0.5) * size;
	float3 light[6] = { 0.0.xxx, 0.0.xxx, 0.0.xxx, 0.0.xxx, 0.0.xxx, 0.0.xxx };

	[branch] if (LightFlags & kLightSun)
	{
		const float3 L = SharedData::DirLightDirection.xyz;
		float3 sun = Color::DirectionalLight(SharedData::DirLightColor.rgb);
#if defined(PHYSICAL_SKY)
		[branch] if (SharedData::physSkyData.enabled)
			sun *= PhysSky::SampleDirLightTr(LinearSampler);
#endif
		[unroll] for (uint f = 0; f < 6; ++f)
		{
			const float cosine = dot(kFaceNormals[f], L);
			[branch] if ((faces & (1u << f)) && cosine > 0)
				light[f] += sun * cosine * VoxelTransmittance(centre + (kFaceNormals[f] + L) * kOffset * size, L, 1e9, level, kSunSpread, kSunSteps, centre, kVoxelFaceMask);
		}
	}

	[branch] if (LightFlags & kLightSky)
	{
		float3 up = 0;
		[unroll] for (uint g = 0; g < 6; ++g)
			up += (faces & (1u << g)) ? kFaceNormals[g] : 0.0;
		up = dot(up, up) > 1e-4 ? normalize(up) : float3(0, 0, 1);
		float sky[kSkyRayCount];
		[unroll] for (uint r = 0; r < kSkyRayCount; ++r)
			sky[r] = VoxelTransmittance(centre + (up + kSkyRays[r]) * kOffset * size, kSkyRays[r], 1e9, level, kSkySpread, kSkySteps, centre, kVoxelFaceMask);
		[unroll] for (uint h = 0; h < 6; ++h)
		{
			float visible = 0;
			float weight = 0;
			[unroll] for (uint s = 0; s < kSkyRayCount; ++s)
			{
				const float w = saturate(dot(kSkyRays[s], kFaceNormals[h]));
				visible += w * sky[s];
				weight += w;
			}
			if ((faces & (1u << h)) && weight > 0)
				light[h] += Color::Ambient(max(0, SharedData::GetAmbient(kFaceNormals[h]))) * (AmbientScale * visible / weight);
		}
	}
	else
	{
		[unroll] for (uint h = 0; h < 6; ++h)
			light[h] += (faces & (1u << h)) ? Color::Ambient(max(0, SharedData::GetAmbient(kFaceNormals[h]))) * AmbientScale : 0.0;
	}

	[loop] for (uint i = 0; i < LightCount; ++i)
	{
		const LightLimitFix::Light source = Lights[i];
		const float3 toLight = source.positionWS.xyz + FrameBuffer::CameraPosAdjust.xyz - centre;
		const float distance = length(toLight);
		if (distance >= source.radius || distance < 1e-3)
			continue;
		const float3 colour = Color::PointLight(source.color) * source.fade * LightLimitFix::GetAttenuation(distance, source);
		if (dot(colour, 1.0) < 1e-4)
			continue;
		const float3 direction = toLight / distance;
		float lit = 0;
		[unroll] for (uint f = 0; f < 6; ++f)
			lit = max(lit, (faces & (1u << f)) ? dot(kFaceNormals[f], direction) : 0.0);
		if (lit <= 0)
			continue;
		// Stops short of the light's own voxel, which is often the lamp or brazier holding it.
		const float reach = distance - 0.5 * size;
		const float shadow = reach > size ? VoxelTransmittance(LeaveVoxel(centre, direction, size), direction, reach, level, kLightSpread, kLightSteps, centre, kVoxelFaceMask) : 1.0;
		[unroll] for (uint g = 0; g < 6; ++g)
			light[g] += colour * saturate(dot(kFaceNormals[g], direction)) * shadow;
	}

	float3 emitted[6] = { 0.0.xxx, 0.0.xxx, 0.0.xxx, 0.0.xxx, 0.0.xxx, 0.0.xxx };
	[loop] for (uint e = 0; e < EmitterCount; ++e)
	{
		const float3 toEmitter = EmitterSphere[e].xyz - centre;
		const float3 start = LeaveVoxel(centre, toEmitter * rsqrt(max(dot(toEmitter, toEmitter), 1e-6)), size);
		float3 direction;
		const float3 incoming = EmitterLight(e, start, centre, false, direction);
		[unroll] for (uint g = 0; g < 6; ++g)
			emitted[g] += (faces & (1u << g)) ? incoming * saturate(dot(kFaceNormals[g], direction)) : 0.0;
	}

	const float3 albedo = ColorManagement::SceneToLinear(ColorManagement::DiffuseToWorking(UnpackRGBA8(Albedo[texel]).rgb));
	[unroll] for (uint f = 0; f < 6; ++f)
		Store(texel, f, (faces & (1u << f)) ? albedo * (ColorManagement::SceneToLinear(light[f]) + emitted[f]) + emission : 0.0);
}
