// Derived from YtzyFvra/skyrim-community-shaders (feature/dlssnr-vr), GPL-3.0-or-later.

#include "Common/OrgResources.hlsli"

#define NEURAL_RESOURCES(X)                  \
	X(SRV, Texture2D<float>, SourceDepth, 0) \
	X(UAV, RWTexture2D<float>, DestinationDepth, 0)

ORG_PUSH_BLOCK(NEURAL_RESOURCES(ORG_HANDLE))
NEURAL_RESOURCES(ORG_RESOURCE)

[numthreads(8, 8, 1)] void main(uint3 dispatchThreadID : SV_DispatchThreadID) {
	uint width;
	uint height;
	uint sourceWidth;
	uint sourceHeight;
	DestinationDepth.GetDimensions(width, height);
	SourceDepth.GetDimensions(sourceWidth, sourceHeight);
	if (dispatchThreadID.x < min(width, sourceWidth) && dispatchThreadID.y < min(height, sourceHeight))
		DestinationDepth[dispatchThreadID.xy] = SourceDepth[dispatchThreadID.xy];
}
