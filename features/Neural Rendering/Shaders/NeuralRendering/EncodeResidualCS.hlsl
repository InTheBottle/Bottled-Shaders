// Encode signed scene-linear NR residuals around neutral gray for private DLSS-SR. Skyrim uses unit
// pre-exposure. Carrier encoding follows wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass (GPL-3.0).

#include "Common/OrgResources.hlsli"

#define NEURAL_RESOURCES(X)                     \
	X(SRV, Texture2D<float4>, OriginalColor, 0) \
	X(SRV, Texture2D<float4>, EditedColor, 1)   \
	X(UAV, RWTexture2D<float4>, ResidualCarrier, 0)

ORG_PUSH_BLOCK(NEURAL_RESOURCES(ORG_HANDLE))
NEURAL_RESOURCES(ORG_RESOURCE)

[numthreads(8, 8, 1)] void main(uint3 dispatchThreadID : SV_DispatchThreadID) {
	uint width;
	uint height;
	ResidualCarrier.GetDimensions(width, height);
	if (any(dispatchThreadID.xy >= uint2(width, height)))
		return;

	float3 original = OriginalColor[dispatchThreadID.xy].rgb;
	float3 edited = EditedColor[dispatchThreadID.xy].rgb;
	float3 delta = edited - original;
	if (!all(delta == delta))
		delta = 0.0;
	delta = clamp(delta, -65504.0, 65504.0);

	float3 signedUnit = delta / (1.0 + abs(delta));
	ResidualCarrier[dispatchThreadID.xy] = float4(0.5 + 0.5 * signedUnit, 1.0);
}
