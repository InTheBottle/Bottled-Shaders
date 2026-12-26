// Dual-target (Common/OrgResources.hlsli). Under ORG the shared constant buffers and SharedData's depth are
// heap reads through the push block (ORG_SHARED_CONSTANTS, ORG_HEADER_RESOURCES).
#define ORG_SHARED_CONSTANTS
#define ORG_HEADER_RESOURCES
#include "Common/OrgResources.hlsli"
#include "ExponentialHeightFog/VolumetricFogConstants.hlsli"

#define VOLUMETRIC_FOG_MATERIAL_RESOURCES(X)           \
	X(SHARED, ConstantBuffer, Shared, 0)               \
	X(LATCH, VolumetricFogConstants, VolumetricFog, 0) \
	X(UAV, RWTexture3D<float4>, VBufferA, 0)           \
	X(EXTERN, Texture2D<float4>, DepthTexture, 17)
#if defined(VALLEY_MIST)
#	define VALLEY_MIST_RESOURCES(X)               \
		X(SAMPLER, SamplerState, LinearSampler, 0) \
		X(EXTERN, Texture2D<float>, ValleyMistHeightMap, 74)
#else
#	define VALLEY_MIST_RESOURCES(X)
#endif
ORG_PUSH_BLOCK(VOLUMETRIC_FOG_MATERIAL_RESOURCES(ORG_HANDLE) VALLEY_MIST_RESOURCES(ORG_HANDLE))
VOLUMETRIC_FOG_MATERIAL_RESOURCES(ORG_RESOURCE)
VALLEY_MIST_RESOURCES(ORG_RESOURCE)

#include "ExponentialHeightFog/VolumetricFogCSCommon.hlsli"

[numthreads(8, 8, 4)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	if (!ExponentialHeightFog::IsInsideVolumetricGrid(dispatchID))
		return;

	float viewDepth;
	float3 positionWS = ExponentialHeightFog::ComputeCellWorldPosition(dispatchID, 0.5f.xxx, viewDepth);

	float extinction;
	[branch] if (SharedData::exponentialHeightFogSettings.useVanillaFogSettings != 0 && SharedData::exponentialHeightFogSettings.startDistance > 0.0f)
	{
		float boundaryDepth;
		float3 frontPositionWS = ExponentialHeightFog::ComputeCellWorldPosition(dispatchID, float3(0.5f, 0.5f, 0.0f), boundaryDepth);
		float3 backPositionWS = ExponentialHeightFog::ComputeCellWorldPosition(dispatchID, float3(0.5f, 0.5f, 1.0f), boundaryDepth);
#if defined(VOLUMETRIC_FOG_FAR_GRID)
		float nearDistance = length(frontPositionWS);
#else
		float nearDistance = dispatchID.z == 0u ? 0.0f : length(frontPositionWS);
#endif
		extinction = ExponentialHeightFog::EvaluateFogExtinctionSegment(
			nearDistance, length(backPositionWS), positionWS, FrameBuffer::CameraPosAdjust.xyz);
	}
	else
	{
		extinction = ExponentialHeightFog::EvaluateHeightFogExtinction(positionWS, FrameBuffer::CameraPosAdjust.xyz);
	}
#if defined(VALLEY_MIST)
	[branch] if (VolumetricFogHasValleyMist)
		extinction += ExponentialHeightFog::GetValleyMistDensity(positionWS + FrameBuffer::CameraPosAdjust.xyz, LinearSampler) * SharedData::exponentialHeightFogSettings.volumetricFogExtinctionScale * 0.5f;
#endif
	float3 scattering = extinction * saturate(SharedData::exponentialHeightFogSettings.volumetricFogAlbedo.rgb) *
	                    SharedData::exponentialHeightFogSettings.volumetricFogAlbedo.a;

	VBufferA[dispatchID] = float4(scattering, extinction);
}
