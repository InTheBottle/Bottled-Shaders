// Marches the voxel clipmap from the camera, finest level first, for the debug view.

#include "Common/FrameBuffer.hlsli"
#include "RadianceCascades/Voxel/Voxel.hlsli"

Texture3D<uint> Geometry : register(t0);
Texture3D<uint> Albedo : register(t1);
Texture3D<uint> Emissive : register(t2);
Texture3D<uint> Radiance : register(t3);
RWTexture2D<float4> Output : register(u0);

static const uint kMaxSteps = 1024;
static const float3 kLevelTint[kVoxelLevels] = { float3(1.0, 0.45, 0.45), float3(0.45, 1.0, 0.45), float3(0.45, 0.6, 1.0), float3(1.0, 1.0, 0.45), float3(1.0, 0.45, 1.0), float3(0.45, 1.0, 1.0) };

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= DebugSize))
		return;
	const float2 uv = (dtid.xy + 0.5) / (float2)DebugSize;
	float3 dir = normalize(FrameBuffer::ViewToWorld(float3(uv * DebugNDCToViewMul + DebugNDCToViewAdd, 1.0), false));
	if (DebugBehind)
		dir.xy = -dir.xy;
	const float3 safeDir = (abs(dir) < 1e-6 ? 1e-6 : dir);
	const float3 origin = FrameBuffer::CameraPosAdjust.xyz;

	float3 colour = float3(0.05, 0.05, 0.08);
	float3 glow = 0;
	float t = 0;
	[loop] for (uint i = 0; i < kMaxSteps; ++i)
	{
		const float3 p = origin + dir * t;
		uint level = kVoxelLevels;
		int3 voxel = 0;
		[unroll] for (uint l = 0; l < kVoxelLevels; ++l)
		{
			const int3 candidate = (int3)floor(p / VoxelSize(l));
			if (level == kVoxelLevels && InWindow(candidate, l)) {
				level = l;
				voxel = candidate;
			}
		}
		if (level == kVoxelLevels)
			break;
		const float size = VoxelSize(level);
		const uint3 texel = VoxelTexel(voxel, level);
		const uint geometry = Geometry[texel];
		if (geometry & kVoxelGlow)
			glow += UnpackEmissive(Emissive[texel]) * 0.1;
		if (geometry & kVoxelFaceMask) {
			const float3 local = p / size - (voxel + 0.5);
			const float3 al = abs(local);
			const float3 normal = al.x >= al.y && al.x >= al.z ? float3(sign(local.x), 0, 0) : (al.y >= al.z ? float3(0, sign(local.y), 0) : float3(0, 0, sign(local.z)));
			const float shade = 0.35 + 0.65 * saturate(dot(normal, normalize(float3(0.3, 0.5, 0.8))));
			const float3 albedo = UnpackRGBA8(Albedo[texel]).rgb;
			const float3 emissive = UnpackEmissive(Emissive[texel]);
			if (DebugMode == 1)
				colour = kLevelTint[level] * shade;
			else if (DebugMode == 2)
				colour = emissive;
			else if (DebugMode == 3)
				colour = float3((geometry & 3) ? 1 : 0, (geometry & 12) ? 1 : 0, (geometry & 48) ? 1 : 0) * shade;
			else if (DebugMode == 4) {
				const uint axis = al.x >= al.y && al.x >= al.z ? 0 : (al.y >= al.z ? 1 : 2);
				uint face = axis * 2 + (local[axis] < 0 ? 1 : 0);
				if (!(geometry & (1u << face)))
					face = firstbitlow(geometry & kVoxelFaceMask);
				const float3 radiance = UnpackVoxelRadiance(Radiance[uint3(texel.x + face * kVoxelDim, texel.y, texel.z)]);
				colour = pow(max(radiance, 0) / (1.0 + max(radiance, 0)), 1.0 / 2.2);
				glow = 0;
			} else
				colour = albedo * shade + emissive;
			break;
		}
		const float3 cellMin = voxel * size;
		const float3 exits = ((dir > 0 ? cellMin + size : cellMin) - p) / safeDir;
		t += max(min(exits.x, min(exits.y, exits.z)), 0) + 0.01 * size;
	}
	Output[dtid.xy] = float4(colour + glow, 1);
}
