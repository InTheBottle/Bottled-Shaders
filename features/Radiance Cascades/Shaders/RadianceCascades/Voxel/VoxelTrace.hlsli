// Rays through the voxel clipmap. Include after ColorManagement and declaring Texture3D<uint> Geometry, and Texture3D<float3> VoxelRadiance with VOXEL_RADIANCE defined.

#ifndef RC_VOXEL_TRACE_HLSLI
#define RC_VOXEL_TRACE_HLSLI

#include "RadianceCascades/Voxel/Voxel.hlsli"

static const float kFoliageTransmittance = 0.5;  // share of light a voxel of leaves lets through

// Faces whose normal opposes dir: the ones a ray along dir can strike.
uint FacingMask(float3 dir)
{
	return (1u << (dir.x < 0 ? 0 : 1)) | (1u << (dir.y < 0 ? 2 : 3)) | (1u << (dir.z < 0 ? 4 : 5));
}

// Whether the voxel holds skip, the surface a ray leaves from, at whatever level it is read.
bool HoldsPoint(int3 voxel, float size, float3 skip)
{
	return all(voxel == (int3)floor(skip / size));
}

// Light let through along a ray read from the finest level at or above minLevel no wider than spread times the distance; voxels with a blockMask face other than skip's block it, the target's voxel and the clipmap's outside never do.
float VoxelTransmittance(float3 origin, float3 dir, float maxDistance, uint minLevel, float spread, uint maxSteps, float3 skip, uint blockMask)
{
	const float3 safeDir = abs(dir) < 1e-6 ? (dir < 0 ? -1e-6 : 1e-6) : dir;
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
			if (InWindow(voxel, level))
				break;
		}
		if (level >= kVoxelLevels)
			break;
		const float size = VoxelSize(level);
		if (t > maxDistance - size)
			break;
		const uint geometry = Geometry[VoxelTexel(voxel, level)];
		if ((geometry & blockMask) && !HoldsPoint(voxel, size, skip)) {
			transmittance *= (geometry & kVoxelFoliage) ? kFoliageTransmittance : 0.0;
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

// Linear radiance of emitter i, compressed above kEmitterMaxLuminance.
float3 EmitterRadiance(uint i)
{
	const float3 L = ColorManagement::SceneToLinear(EmitterColor[i].rgb);
	return L * (kEmitterMaxLuminance / max(dot(L, float3(0.2126, 0.7152, 0.0722)), kEmitterMaxLuminance));
}

// Point a ray toward dir leaves from to clear the voxel of the given size centred at centre.
float3 LeaveVoxel(float3 centre, float3 dir, float size)
{
	const float3 a = abs(dir);
	return centre + dir * (0.6 * size / max(max(a.x, a.y), max(a.z, 1e-3)));
}

// Light emitter i sends to origin before the receiver's cosine, no 1/pi: L * (r / d)^2; the shadow ray ignores skip's voxel and, with facingOnly, back faces.
float3 EmitterLight(uint i, float3 origin, float3 skip, bool facingOnly, out float3 direction)
{
	const float4 sphere = EmitterSphere[i];
	const float3 toEmitter = sphere.xyz - origin;
	const float d = length(toEmitter);
	direction = toEmitter / max(d, 1e-3);
	float3 light = 0;
	[branch] if (d > sphere.w)
	{
		const float shadow = VoxelTransmittance(origin, direction, d - sphere.w, 0, kEmitterSpread, kEmitterSteps, skip, facingOnly ? FacingMask(direction) : kVoxelFaceMask);
		light = EmitterRadiance(i) * (sphere.w * sphere.w / (d * d) * shadow);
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
			sum += w[a] * VoxelRadiance[uint3(texel.x + facing[a] * kVoxelDim, texel.yz)];
			wsum += w[a];
		}
	}
	return sum / max(wsum, 1e-4);
}

// Cone along dir: rgb the light of voxels hit with a face turned toward it (leaves pass some, glow adds without blocking), a the share escaped; skip's own voxel is passed through at every level.
float4 VoxelCone(float3 origin, float3 dir, float spread, uint maxSteps, float3 skip)
{
	const float3 safeDir = abs(dir) < 1e-6 ? (dir < 0 ? -1e-6 : 1e-6) : dir;
	const uint facingMask = FacingMask(dir);
	float3 light = 0;
	float transmittance = 1.0;
	float t = 0;
	[loop] for (uint i = 0; i < maxSteps; ++i)
	{
		const float3 p = origin + dir * t;
		uint level = (uint)clamp(floor(log2(max(t * spread, kVoxelSize0) / kVoxelSize0)), 0.0, kVoxelLevels - 1.0);
		int3 voxel = 0;
		[loop] for (; level < kVoxelLevels; ++level)
		{
			voxel = (int3)floor(p / VoxelSize(level));
			if (InWindow(voxel, level))
				break;
		}
		if (level >= kVoxelLevels)
			break;
		const float size = VoxelSize(level);
		const uint3 texel = VoxelTexel(voxel, level);
		const uint geometry = HoldsPoint(voxel, size, skip) ? 0 : Geometry[texel];
		const uint faces = geometry & kVoxelFaceMask;
		[branch] if (faces == 0 && (geometry & kVoxelGlow))
			light += transmittance * VoxelRadiance[texel];
		else if (faces & facingMask)
		{
			const float through = (geometry & kVoxelFoliage) ? kFoliageTransmittance : 0.0;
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
