#include "Common/OrgResources.hlsli"

// Stores the nearer of the main and the terrain depth, and the main depth in the terrain mask (t55). The handles come in the push
// block (Common/OrgResources.hlsli).
#if defined(REVERSE_Z)
#	define SCENE_DEPTH_TYPE float
#else
#	define SCENE_DEPTH_TYPE unorm float
#endif
#define DEPTH_BLEND_RESOURCES(X)                                    \
	X(UAV, RWTexture2D<float>, BlendedDepthTexture, 0)              \
	X(UAV, RWTexture2D<SCENE_DEPTH_TYPE>, BlendedDepthTexture16, 1) \
	X(UAV, RWTexture2D<float>, MaskTexture, 2)                      \
	X(SRV, Texture2D<SCENE_DEPTH_TYPE>, MainDepthTexture, 0)        \
	X(SRV, Texture2D<SCENE_DEPTH_TYPE>, TerrainDepthTexture, 1)
ORG_PUSH_BLOCK(DEPTH_BLEND_RESOURCES(ORG_HANDLE))
DEPTH_BLEND_RESOURCES(ORG_RESOURCE)

[numthreads(8, 8, 1)] void main(uint3 DTid : SV_DispatchThreadID) {
	// The pass dispatches the whole texture, rounded up to the group size: the threads past its edge do nothing.
	uint width, height;
	BlendedDepthTexture.GetDimensions(width, height);
	if (DTid.x >= width || DTid.y >= height)
		return;
	float mainDepth = MainDepthTexture[DTid.xy];
#if defined(REVERSE_Z)
	float mixedDepth = max(mainDepth, TerrainDepthTexture[DTid.xy]);
#else
	float mixedDepth = min(mainDepth, TerrainDepthTexture[DTid.xy]);
#endif
	BlendedDepthTexture[DTid.xy] = mixedDepth;
	BlendedDepthTexture16[DTid.xy] = mixedDepth;
	MaskTexture[DTid.xy] = mainDepth;
}
