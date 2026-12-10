// Relights a hashed share of the clipmap's voxels: each surface voxel gets the radiance leaving each of its six faces, from the sun and sky outdoors, the game's ambient indoors,
// Light Limit Fix's lights and its own emission, with every shadow and sky test traced through the clipmap. Faces are stacked along x.

#include "Common/ColorManagement.hlsli"
#include "Common/SharedData.hlsli"
#include "LightLimitFix/Attenuation.hlsli"
#if defined(PHYSICAL_SKY)
#	include "PhysicalSky/Common.hlsli"
SamplerState LinearSampler : register(s0);
#endif

RWTexture3D<uint> Geometry : register(u1);
Texture3D<uint> Albedo : register(t1);
Texture3D<uint> Emissive : register(t2);
StructuredBuffer<LightLimitFix::Light> Lights : register(t3);
StructuredBuffer<uint> VoxelAverages : register(t4);
RWTexture3D<uint> Radiance : register(u0);

#define VOXEL_RADIANCE
#define VOXEL_TRACE_FULL_REACH
#define VoxelRadiance Radiance
#include "RadianceCascades/Voxel/VoxelTrace.hlsli"

static const uint kSunSteps = 48;
static const uint kSkySteps = 24;
static const uint kLightSteps = 32;
static const float kSunSpread = 0.25;  // voxel width per unit of distance a sun or sky ray coarsens to, so it reaches the clipmap's edge
static const float kSkySpread = 0.5;
static const float kLightSpread = 0.25;
static const float kOffset = 0.6;  // voxels a ray starts off its own surface, along the face and the ray
static const float kBounceSpread = 0.5;
static const uint kBounceSteps = 16;
static const float kOwnEmissionTolerance = 0.1;
static const float kBounceMinCosine = 0.25;  // floor on the sampling density's cosine, so a face far off the mean normal cannot spike
static const uint kSkyRayCount = 5;
static const float3 kSkyRays[kSkyRayCount] = { float3(0, 0, 1), float3(0.7071, 0, 0.7071), float3(-0.7071, 0, 0.7071), float3(0, 0.7071, 0.7071), float3(0, -0.7071, 0.7071) };
static const float3 kFaceNormals[6] = { float3(1, 0, 0), float3(-1, 0, 0), float3(0, 1, 0), float3(0, -1, 0), float3(0, 0, 1), float3(0, 0, -1) };

void Store(uint3 texel, uint face, float3 value, float blend)
{
	const uint3 at = uint3(texel.x + face * kVoxelDim, texel.y, texel.z);
	Radiance[at] = PackVoxelRadiance(blend < 1.0 ? lerp(UnpackVoxelRadiance(Radiance[at]), value, blend) : value);
}

uint Hash(uint v)
{
	const uint state = v * 747796405u + 2891336453u;
	const uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
	return (word >> 22u) ^ word;
}

float3 Random3(uint3 texel, uint salt)
{
	const uint h = Hash(texel.x ^ Hash(texel.y ^ Hash(texel.z ^ Hash(LightFrame * 4u + salt))));
	return float3(h & 1023u, (h >> 10) & 1023u, h >> 20) / float3(1023.0, 1023.0, 4095.0);
}

float3 FaceJitter(float3 random, uint face, float size)
{
	float3 offset = (random - 0.5) * (0.8 * size);
	offset[face / 2] = 0;
	return offset;
}

// Each voxel relights on its own hashed frame of the period, so light changes a little everywhere instead of a region stepping at once; changed voxels relight within the fresh period.
[numthreads(4, 4, 4)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint level = dtid.z / kVoxelDim;
	const int3 voxel = LevelOrigin[level].xyz + int3(dtid.xy, dtid.z % kVoxelDim);
	const uint phase = Hash((uint)voxel.x ^ Hash((uint)voxel.y ^ Hash((uint)voxel.z ^ Hash(level)))) + LightFrame;
	if (phase % LightFreshPeriod != 0)
		return;
	const uint3 texel = VoxelTexel(voxel, level);
	const uint geometry = Geometry[texel];
	const bool filled = (geometry & (kVoxelFaceMask | kVoxelGlow)) != 0;
	const bool fresh = filled && !(geometry & kVoxelLit);
	if (!fresh && phase % LightPeriod != 0)
		return;
	// A zero voxel's radiance was zeroed with it, by a scroll clear or here. One still holding old contents may be mid-restamp: it waits a period first.
	if (!filled) {
		if ((geometry & kVoxelLit) && (geometry & (kVoxelContents << kVoxelPreviousShift)) && !(geometry & kVoxelStale)) {
			Geometry[texel] = geometry | kVoxelStale;
		} else if (geometry) {
			Geometry[texel] = 0;
			[unroll] for (uint f = 0; f < 6; ++f)
				Radiance[uint3(texel.x + f * kVoxelDim, texel.y, texel.z)] = 0;
		}
		return;
	}
	const float blend = fresh ? 1.0 : LightBlend;
	if (geometry != ((geometry & kVoxelContents) | kVoxelLit))
		Geometry[texel] = (geometry & kVoxelContents) | kVoxelLit;

	const float3 emission = UnpackEmissive(Emissive[texel]);
	const uint faces = geometry & kVoxelFaceMask;
	const float size = VoxelSize(level);
	const float3 centre = (voxel + 0.5) * size;
	float ownEmission = 1.0;
	[loop] for (uint o = 0; o < EmitterCount; ++o)
	{
		const float3 toEmitter = EmitterSphere[o].xyz - centre;
		const float overlap = EmitterSphere[o].w + 0.87 * size;
		const uint slots = asuint(EmitterColor[o].w);
		float3 own = min(EmitterColor[o].rgb * UnpackRGBA8(VoxelAverages[slots >> 16]).rgb, kEmissiveMax);
		if (faces == 0)
			own *= UnpackRGBA8(VoxelAverages[slots & 0xFFFFu]).rgb;
		// Only voxels holding the emitter's own emission, or a sub-voxel stamp's coverage share of it, hand it to the emitter, not other glowing meshes in its sphere.
		const float share = dot(emission, 1.0) / max(dot(own, 1.0), 1e-4);
		const bool same = share <= 1.0 + kOwnEmissionTolerance && (faces == 0 || share >= 1.0 - kOwnEmissionTolerance) &&
		                  all(abs(emission - own * share) <= kOwnEmissionTolerance * max(emission, own * share) + 1e-3);
		if (same && dot(toEmitter, toEmitter) < overlap * overlap && (faces != 0 || EmitterSphere[o].w < 0.25 * size))
			ownEmission = min(ownEmission, 1.0 - EmitterWeight(o));
	}
	if (faces == 0) {
		[unroll] for (uint f = 0; f < 6; ++f)
			Store(texel, f, ColorManagement::SceneToLinear(emission * ownEmission), blend);
		return;
	}

	float3 light[6] = { 0.0.xxx, 0.0.xxx, 0.0.xxx, 0.0.xxx, 0.0.xxx, 0.0.xxx };

	[branch] if (LightFlags & kLightSun)
	{
		const float3 L = SharedData::DirLightDirection.xyz;
		float3 sun = Color::DirectionalLight(SharedData::DirLightColor.rgb);
#if defined(PHYSICAL_SKY)
		[branch] if (SharedData::physSkyData.enabled)
			sun *= PhysSky::SampleDirLightTr(LinearSampler);
#endif
		const float3 random = Random3(texel, 0);
		[unroll] for (uint f = 0; f < 6; ++f)
		{
			const float cosine = dot(kFaceNormals[f], L);
			[branch] if ((faces & (1u << f)) && cosine > 0)
				light[f] += sun * cosine * (!(LightFlags & kLightSunShadow) ? 1.0 : VoxelTransmittance(centre + FaceJitter(random, f, size) + (kFaceNormals[f] + L) * kOffset * size, L, 1e9, level, kSunSpread, kSunSteps, centre, 0.0.xxx, kVoxelFaceMask));
		}
	}

	float3 up = 0;
	[unroll] for (uint g = 0; g < 6; ++g)
		up += (faces & (1u << g)) ? kFaceNormals[g] : 0.0;
	const bool oneSided = dot(up, up) > 0.25;
	up = dot(up, up) > 1e-4 ? normalize(up) : float3(0, 0, 1);

	[branch] if (LightFlags & kLightSky)
	{
		const float3 random = Random3(texel, 1);
		float sincos2[2];
		sincos(random.z * Math::TAU, sincos2[0], sincos2[1]);
		const float3 jitter = (random - 0.5) * (0.8 * size);
		float3 rays[kSkyRayCount];
		float sky[kSkyRayCount];
		[unroll] for (uint r = 0; r < kSkyRayCount; ++r)
		{
			rays[r] = float3(kSkyRays[r].x * sincos2[1] - kSkyRays[r].y * sincos2[0], kSkyRays[r].x * sincos2[0] + kSkyRays[r].y * sincos2[1], kSkyRays[r].z);
			sky[r] = VoxelTransmittance(centre + float3(jitter.xy, 0) + (up + rays[r]) * kOffset * size, rays[r], 1e9, level, kSkySpread, kSkySteps, centre, 0.0.xxx, kVoxelFaceMask);
		}
		[unroll] for (uint h = 0; h < 6; ++h)
		{
			float visible = 0;
			float weight = 0;
			[unroll] for (uint s = 0; s < kSkyRayCount; ++s)
			{
				const float w = saturate(dot(rays[s], kFaceNormals[h]));
				visible += w * sky[s];
				weight += w;
			}
			if (faces & (1u << h))
				light[h] += Color::Ambient(max(0, SharedData::GetAmbient(kFaceNormals[h]))) * (AmbientScale * (weight > 0 ? visible / max(weight, 1e-4) : 1.0));
		}
	}
	else
	{
		[unroll] for (uint h = 0; h < 6; ++h)
			light[h] += (faces & (1u << h)) ? Color::Ambient(max(0, SharedData::GetAmbient(kFaceNormals[h]))) * AmbientScale : 0.0;
	}

	const float3 lightJitter = Random3(texel, 2);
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
		const float shadow = reach > size ? VoxelTransmittance(LeaveVoxel(centre + 0.3 * (lightJitter - 0.5) * size, direction, size), direction, reach, level, kLightSpread, kLightSteps, centre, 0.0.xxx, kVoxelFaceMask) : 1.0;
		[unroll] for (uint g = 0; g < 6; ++g)
			light[g] += colour * saturate(dot(kFaceNormals[g], direction)) * shadow;
	}

	float3 emitted[6] = { 0.0.xxx, 0.0.xxx, 0.0.xxx, 0.0.xxx, 0.0.xxx, 0.0.xxx };
	const float3 emitterJitter = Random3(texel, 3) * 2.0 - 1.0;
	[loop] for (uint e = 0; e < EmitterCount; ++e)
	{
		const float3 toEmitter = EmitterSphere[e].xyz - centre;
		const float3 start = LeaveVoxel(centre, toEmitter * rsqrt(max(dot(toEmitter, toEmitter), 1e-6)), size);
		float3 direction;
		// Two shadow targets on opposite sides of the sphere, so a partly hidden emitter's light varies half as much per update.
		const float3 incoming = 0.5 * (EmitterLight(e, start, level, centre, 0.0.xxx, false, emitterJitter, direction) + EmitterLight(e, start, level, centre, 0.0.xxx, false, -emitterJitter, direction));
		[unroll] for (uint g = 0; g < 6; ++g)
			emitted[g] += (faces & (1u << g)) ? incoming * saturate(dot(kFaceNormals[g], direction)) : 0.0;
	}

	// Light bounced again, as PrepCS feeds last frame's irradiance into the screen radiance: one cosine-distributed cone per update, reweighted per face by its cosine over the density.
	[branch] if (Bounce > 0)
	{
		const float3 random = Random3(texel, 4);
		const float3 tangent = normalize(cross(abs(up.z) < 0.9 ? float3(0, 0, 1) : float3(1, 0, 0), up));
		const float3 bitangent = cross(up, tangent);
		float s, c;
		sincos(random.y * Math::TAU, s, c);
		// Faces on opposite sides (a thin two-sided wall) have no shared hemisphere: those sample the whole sphere uniformly, density 1 / (4 pi).
		const float elevation = oneSided ? sqrt(saturate(1.0 - random.x)) : random.x * 2.0 - 1.0;
		const float3 direction = (tangent * c + bitangent * s) * sqrt(saturate(1.0 - elevation * elevation)) + up * elevation;
		float3 gathered = VoxelCone(LeaveVoxel(centre, direction, size), direction, kBounceSpread, kBounceSteps, level, centre, oneSided ? up : 0.0.xxx).rgb;
		gathered *= Bounce * (kEmitterMaxLuminance / max(dot(gathered, float3(0.2126, 0.7152, 0.0722)), kEmitterMaxLuminance)) * (oneSided ? rcp(max(elevation, kBounceMinCosine)) : 4.0);
		[unroll] for (uint b = 0; b < 6; ++b)
			emitted[b] += (faces & (1u << b)) ? gathered * saturate(dot(kFaceNormals[b], direction)) : 0.0;
	}

	const float3 albedo = ColorManagement::SceneToLinear(ColorManagement::DiffuseToWorking(UnpackRGBA8(Albedo[texel]).rgb));
	[unroll] for (uint f = 0; f < 6; ++f)
		Store(texel, f, (faces & (1u << f)) ? albedo * (ColorManagement::SceneToLinear(light[f] + emission * ownEmission) + emitted[f]) : 0.0, blend);
}
