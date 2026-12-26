#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

#define CORTAO_PREPASS_RESOURCES(X)                  \
	X(SHARED, ConstantBuffer, Shared, 0)             \
	X(EXTERN, AOConstants, AOPerPass, 1)             \
	X(SRV, Texture2D<float>, SrcDepth, 0)            \
	X(SRV, Texture2D<float4>, SrcNormalRoughness, 1) \
	X(UAV, RWTexture2D<uint>, OutPacked0, 0)         \
	X(UAV, RWTexture2D<uint>, OutPacked1, 1)         \
	X(UAV, RWTexture2D<uint>, OutPacked2, 2)         \
	X(UAV, RWTexture2D<uint>, OutPacked3, 3)         \
	X(UAV, RWTexture2D<uint>, OutPacked4, 4)         \
	X(UAV, RWTexture2D<uint>, OutPacked5, 5)         \
	X(UAV, RWTexture2D<uint>, OutPacked6, 6)         \
	X(UAV, RWTexture2D<uint>, OutPacked7, 7)
ORG_PUSH_BLOCK(CORTAO_PREPASS_RESOURCES(ORG_HANDLE))

#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/SharedData.hlsli"

#define CORTAO_HLSL 1
#define CORTAO_PERSPECTIVE_PROJECTION 1

#pragma warning(disable : 3203)
#include "RadianceCascades/CORTAO/CORTAOPrepass.hlsli"
#pragma warning(default : 3203)

struct AOConstants
{
	CORTAOPrepassParameters Params;
};

struct AOConstantBuffer
{
	AOConstants frame;
};

ORG_RESOURCE(CBUFFER, AOConstantBuffer, AOPerPass, 1)
static const AOConstants AOFrame = ORG_CB(AOPerPass).frame;
static const CORTAOPrepassParameters Params = AOFrame.Params;

CORTAO_PREPASS_RESOURCES(ORG_RESOURCE)

float cortao_loadDepth(int2 pixelCoords)
{
	const float depth = SrcDepth[pixelCoords];
	return abs(depth - FrameBuffer::FarPlaneDepth()) > 1e-6 ? 1.0 / SharedData::GetScreenDepth(depth) : 0.0;
}

float3 cortao_loadNormal(int2 pixelCoords)
{
	const float3 normal = normalize(GBuffer::DecodeNormal(SrcNormalRoughness[pixelCoords].xy));
	return float3(normal.xy, -normal.z);
}

void cortao_writePackedData(int2 pixelCoords, int mipLevel, uint data)
{
	switch (mipLevel) {
	case 0:
		OutPacked0[pixelCoords] = data;
		break;
	case 1:
		OutPacked1[pixelCoords] = data;
		break;
	case 2:
		OutPacked2[pixelCoords] = data;
		break;
	case 3:
		OutPacked3[pixelCoords] = data;
		break;
	case 4:
		OutPacked4[pixelCoords] = data;
		break;
	case 5:
		OutPacked5[pixelCoords] = data;
		break;
	case 6:
		OutPacked6[pixelCoords] = data;
		break;
	default:
		OutPacked7[pixelCoords] = data;
		break;
	}
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	cortao_prepass(dtid.xy, Params);
}
