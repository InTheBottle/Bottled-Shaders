// Rays through the voxel clipmap. Include after ColorManagement and declaring Texture3D<uint> Geometry, StructuredBuffer<uint> VoxelAverages, and Texture3D<uint> VoxelRadiance with VOXEL_RADIANCE defined.

#ifndef RC_VOXEL_TRACE_HLSLI
#define RC_VOXEL_TRACE_HLSLI

#include "RadianceCascades/Voxel/Voxel.hlsli"

static const float kFoliageTransmittance = 0.5;  // share of light a voxel of leaves lets through
static const float kGlowThrough = 0.5;  // share of a glow voxel's light kept per glow voxel in front of it, so a deep fire saturates instead of adding up per voxel

// Share of light a voxel with faces lets through: what its surfaces leave uncovered, and half the rest for leaves.
float VoxelThrough(uint geometry)
{
	return 1.0 - VoxelOpacity(geometry) * ((geometry & kVoxelFoliage) ? 1.0 - kFoliageTransmittance : 1.0);
}

// Traces read a level only out to kTraceReach, so the light pass keeps a voxel's own level that far for its rays, without the handover dither.
float TraceReachDither(float3 origin, float3 dir)
{
#if defined(VOXEL_TRACE_FULL_REACH)
	return 0.0;
#else
	return TraceDither(origin, dir);
#endif
}

// Faces whose normal opposes dir: the ones a ray along dir can strike.
uint FacingMask(float3 dir)
{
	return (1u << (dir.x < 0 ? 0 : 1)) | (1u << (dir.y < 0 ? 2 : 3)) | (1u << (dir.z < 0 ? 4 : 5));
}

static const float kSurfaceLayerReach = 2.5;  // voxels from the surface point over which its own plane's voxels are passed through
static const float kSurfaceLayerFineSize = 2.0 * kVoxelSize0;  // widest voxel passed whatever it holds; wider ones only when all their faces are the plane's

// Faces a surface with normal n turns outward, with a looser threshold than the stamp so a plane's own voxels all match.
uint PlaneFaces(float3 n)
{
	return (n.x > 0.25 ? 1u : 0u) | (n.x < -0.25 ? 2u : 0u) | (n.y > 0.25 ? 4u : 0u) | (n.y < -0.25 ? 8u : 0u) | (n.z > 0.25 ? 16u : 0u) | (n.z < -0.25 ? 32u : 0u);
}

// Whether a ray leaving skip's surface passes the voxel: skip's own, or one its plane cuts close by (fine ones whole, coarse ones only if they hold no face but the plane's, as their slab spans walls on it).
bool OnOwnSurface(int3 voxel, float size, float3 skip, float3 skipNormal, uint geometry)
{
	const float3 offset = (voxel + 0.5) * size - skip;
	return all(voxel == (int3)floor(skip / size)) ||
	       (abs(dot(offset, skipNormal)) < 0.5 * size * dot(abs(skipNormal), 1.0) && dot(offset, offset) < kSurfaceLayerReach * kSurfaceLayerReach * size * size &&
	           (size <= kSurfaceLayerFineSize || !(geometry & kVoxelFaceMask & ~PlaneFaces(skipNormal))));
}

// Light let through along a ray read from the finest level at or above minLevel no wider than spread times the distance; voxels with a blockMask face other than skip's surface block it, the target's voxel and the clipmap's outside never do.
float VoxelTransmittance(float3 origin, float3 dir, float maxDistance, uint minLevel, float spread, uint maxSteps, float3 skip, float3 skipNormal, uint blockMask)
{
	const float3 safeDir = abs(dir) < 1e-6 ? (dir < 0 ? -1e-6 : 1e-6) : dir;
	const float dither = TraceReachDither(origin, dir);
	float transmittance = 1.0;
	float t = 0;
	[loop] for (uint i = 0; i < maxSteps; ++i)
	{
		const float3 p = origin + dir * t;
		uint level = max(minLevel, (uint)clamp(floor(log2(max(t * spread, kVoxelSize0) / kVoxelSize0)), 0.0, kVoxelLevels - 1.0));
		int3 voxel = 0;
		[loop] for (; level < kVoxelLevels; ++level)
		{
			voxel = (int3)floor(p / VoxelSize(level));
			if (InTraceReach(p, voxel, level, dither))
				break;
		}
		if (level >= kVoxelLevels)
			break;
		const float size = VoxelSize(level);
		if (t > maxDistance - size)
			break;
		const uint geometry = TraceGeometry(Geometry[VoxelTexel(voxel, level)]);
		if ((geometry & blockMask) && !OnOwnSurface(voxel, size, skip, skipNormal, geometry)) {
			transmittance *= VoxelThrough(geometry);
			if (transmittance < 0.05)
				return 0;
		}
		const float3 cellMin = voxel * size;
		const float3 exits = ((dir > 0 ? cellMin + size : cellMin) - p) / safeDir;
		t += max(min(exits.x, min(exits.y, exits.z)), 0) + 0.01 * size;
	}
	return transmittance;
}

static const float kEmitterSpread = 0.25;
static const uint kEmitterSteps = 32;

// Linear radiance of emitter i, its live emissive colour times its diffuse and glow map averages as Lighting.hlsl applies them, compressed above kEmitterMaxLuminance.
float3 EmitterRadiance(uint i)
{
	const uint slots = asuint(EmitterColor[i].w);
	const float3 diffuse = ColorManagement::SceneToLinear(ColorManagement::DiffuseToWorking(UnpackRGBA8(VoxelAverages[slots & 0xFFFFu]).rgb));
	const float3 L = diffuse * ColorManagement::SceneToLinear(EmitterColor[i].rgb * EmitterGain(i) * UnpackRGBA8(VoxelAverages[slots >> 16]).rgb);
	return L * (kEmitterMaxLuminance / max(dot(L, float3(0.2126, 0.7152, 0.0722)), kEmitterMaxLuminance));
}

// Point a ray toward dir leaves from to clear the voxel of the given size centred at centre.
float3 LeaveVoxel(float3 centre, float3 dir, float size)
{
	const float3 a = abs(dir);
	return centre + dir * (0.6 * size / max(max(a.x, a.y), max(a.z, 1e-3)));
}

// Light emitter i sends to origin before the receiver's cosine, no 1/pi: L * (r / d)^2 outside its sphere, falling to 0 at its centre inside, times its fade; the shadow ray aims at the point target (-1..1 per axis) of the sphere and ignores skip's surface and, with facingOnly, back faces.
float3 EmitterLight(uint i, float3 origin, uint minLevel, float3 skip, float3 skipNormal, bool facingOnly, float3 target, out float3 direction)
{
	const float4 sphere = EmitterSphere[i];
	const float3 toEmitter = sphere.xyz - origin;
	const float d = length(toEmitter);
	direction = toEmitter / max(d, 1e-3);
	float3 light = 0;
	[branch] if (d > 1e-3 && EmitterWeight(i) > 0)
	{
		const float3 toTarget = toEmitter + target * (0.5 * sphere.w);
		const float reach = length(toTarget);
		const float3 shadowDir = toTarget / max(reach, 1e-3);
		const float shadow = VoxelTransmittance(origin, shadowDir, reach * (1.0 - sphere.w / d), minLevel, kEmitterSpread, kEmitterSteps, skip, skipNormal, facingOnly ? FacingMask(shadowDir) : kVoxelFaceMask);
		const float ratio = d > sphere.w ? sphere.w / d : d / sphere.w;
		light = EmitterRadiance(i) * (EmitterWeight(i) * ratio * ratio * shadow);
	}
	return light;
}

#if defined(VOXEL_RADIANCE)
// Radiance a voxel sends back along dir from the faces it has turned toward the ray, weighted like an ambient cube; the caller has checked it has one.
float3 VoxelFaceRadiance(uint3 texel, uint geometry, float3 dir)
{
	const uint faces = geometry & kVoxelFaceMask;
	const uint3 facing = uint3(0, 2, 4) + (dir < 0 ? 0 : 1);
	const float3 w = dir * dir + 1e-3;
	float3 sum = 0;
	float wsum = 0;
	[unroll] for (uint a = 0; a < 3; ++a)
	{
		[branch] if (faces & (1u << facing[a]))
		{
			sum += w[a] * UnpackVoxelRadiance(VoxelRadiance[uint3(texel.x + facing[a] * kVoxelDim, texel.yz)]);
			wsum += w[a];
		}
	}
	return sum / max(wsum, 1e-4);
}

// Cone along dir: rgb the light of voxels hit with a face turned toward it (leaves pass some, glow adds without blocking), a the share escaped; skip's own surface is passed through at every level.
float4 VoxelCone(float3 origin, float3 dir, float spread, uint maxSteps, uint minLevel, float3 skip, float3 skipNormal)
{
	const float3 safeDir = abs(dir) < 1e-6 ? (dir < 0 ? -1e-6 : 1e-6) : dir;
	const uint facingMask = FacingMask(dir);
	float3 light = 0;
	const float dither = TraceReachDither(origin, dir);
	float glowThrough = 1.0;
	float transmittance = 1.0;
	float t = 0;
	[loop] for (uint i = 0; i < maxSteps; ++i)
	{
		const float3 p = origin + dir * t;
		uint level = max(minLevel, (uint)clamp(floor(log2(max(t * spread, kVoxelSize0) / kVoxelSize0)), 0.0, kVoxelLevels - 1.0));
		int3 voxel = 0;
		[loop] for (; level < kVoxelLevels; ++level)
		{
			voxel = (int3)floor(p / VoxelSize(level));
			if (InTraceReach(p, voxel, level, dither))
				break;
		}
		if (level >= kVoxelLevels)
			break;
		const float size = VoxelSize(level);
		const uint3 texel = VoxelTexel(voxel, level);
		uint geometry = TraceGeometry(Geometry[texel]);
		if (OnOwnSurface(voxel, size, skip, skipNormal, geometry))
			geometry = 0;
		const uint faces = geometry & kVoxelFaceMask;
		[branch] if (faces == 0 && (geometry & kVoxelGlow))
		{
			light += transmittance * glowThrough * UnpackVoxelRadiance(VoxelRadiance[texel]);
			glowThrough *= kGlowThrough;
		}
		else if (faces & facingMask)
		{
			const float through = VoxelThrough(geometry);
			light += transmittance * (1.0 - through) * VoxelFaceRadiance(texel, geometry, dir);
			transmittance *= through;
			if (transmittance < 0.05)
				return float4(light, 0);
		}
		const float3 cellMin = voxel * size;
		const float3 exits = ((dir > 0 ? cellMin + size : cellMin) - p) / safeDir;
		t += max(min(exits.x, min(exits.y, exits.z)), 0) + 0.01 * size;
	}
	return float4(light, transmittance);
}
#endif

#endif
