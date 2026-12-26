#include "Common/NeuralRenderingCategories.hlsli"
#include "NeuralRendering/ColorTransfer.hlsli"
#include "NeuralRendering/TemporalReprojection.hlsli"

#define NEURAL_RESOURCES(X)                       \
	X(CBUFFER, NeuralTransferParams, Transfer, 0) \
	X(SRV, Texture2D<float2>, MotionVectors, 0)   \
	X(SRV, Texture2D<float4>, PreviousGuides, 1)  \
	X(SRV, Texture2D<float>, Depth, 2)            \
	X(SRV, Texture2D<float>, Categories, 3)       \
	X(UAV, RWTexture2D<float2>, ComposedMotion, 0)

#include "NeuralRendering/TransferParams.hlsli"

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= Params.GuideSize))
		return;
	float2 currentJitter = Params.JitterOffset * float2(Params.GuideSize) / float2(Params.ActiveSize) + Params.GuideJitterOffset;
	float2 uv = (float2(id.xy) + 0.5 - currentJitter) / float2(Params.GuideSize);
	float2 motion = MotionVectors[id.xy];
	int2 previousTexel;
	float2 composed = float2(2.0, 2.0);  // Outside history: tell NGX to reject this pixel's temporal sample.
	if (NeuralPreviousGuideTexel(uv + motion, Params.GuideSize, Params.PreviousGuideJitter.xy, previousTexel)) {
		float4 previous = PreviousGuides.Load(int3(previousTexel, 0));
		uint category = NeuralRenderingCategories::Unpack(Categories[id.xy]);
		if (NeuralTemporalSurfaceWeight(Depth[id.xy], category, previous) > 0.5)
			composed = motion + previous.xy;
	}
	ComposedMotion[id.xy] = composed;
}
