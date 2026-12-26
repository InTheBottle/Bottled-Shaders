// Decode the signed SR carrier onto the clean DLSS result. Clamp away from inverse poles; invalid
// samples leave color unchanged. Preserve renderer alpha. Follows wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass
// (GPL-3.0).

#include "Common/OrgResources.hlsli"

#define NEURAL_RESOURCES(X)                       \
	X(SRV, Texture2D<float4>, CleanColor, 0)      \
	X(SRV, Texture2D<float4>, ResidualCarrier, 1) \
	X(UAV, RWTexture2D<float4>, DestinationColor, 0)

ORG_PUSH_BLOCK(NEURAL_RESOURCES(ORG_HANDLE))
NEURAL_RESOURCES(ORG_RESOURCE)

[numthreads(8, 8, 1)] void main(uint3 dispatchThreadID : SV_DispatchThreadID) {
	uint width;
	uint height;
	DestinationColor.GetDimensions(width, height);
	if (any(dispatchThreadID.xy >= uint2(width, height)))
		return;

	float4 clean = CleanColor[dispatchThreadID.xy];
	float3 carrier = ResidualCarrier[dispatchThreadID.xy].rgb;
	float3 signedUnit = clamp((carrier - 0.5) * 2.0, -0.999, 0.999);
	float3 delta = signedUnit / max(1.0 - abs(signedUnit), 0.001);
	if (!all(carrier == carrier) || !all(delta == delta))
		delta = 0.0;

	DestinationColor[dispatchThreadID.xy] = float4(max(clean.rgb + delta, 0.0), clean.a);
}
