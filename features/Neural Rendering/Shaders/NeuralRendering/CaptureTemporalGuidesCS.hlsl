#include "Common/NeuralRenderingCategories.hlsli"
#include "NeuralRendering/ColorTransfer.hlsli"

#define NEURAL_RESOURCES(X)                       \
	X(CBUFFER, NeuralTransferParams, Transfer, 0) \
	X(SRV, Texture2D<float2>, MotionVectors, 0)   \
	X(SRV, Texture2D<float>, Depth, 1)            \
	X(SRV, Texture2D<float>, Categories, 2)       \
	X(UAV, RWTexture2D<float4>, TemporalGuides, 0)

#include "NeuralRendering/TransferParams.hlsli"

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= Params.GuideSize))
		return;
	TemporalGuides[id.xy] = float4(MotionVectors[id.xy], Depth[id.xy],
		float(NeuralRenderingCategories::Unpack(Categories[id.xy])));
}
