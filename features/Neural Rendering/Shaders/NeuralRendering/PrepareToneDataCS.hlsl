#include "NeuralRendering/ColorTransfer.hlsli"

#define NEURAL_RESOURCES(X)                       \
	X(CBUFFER, NeuralTransferParams, Transfer, 0) \
	X(SRV, Texture2D<float4>, ProxyColor, 0)      \
	X(SRV, Texture2D<float4>, ModelColor, 1)      \
	X(UAV, RWTexture2D<float2>, ToneData, 0)

#include "NeuralRendering/TransferParams.hlsli"

// Prepare proxy log luminance and edit stops at the model raster. Retain this data with its
// proxy/answer pair across skipped evaluations.

[numthreads(8, 8, 1)] void main(uint3 dispatchThreadID : SV_DispatchThreadID) {
	uint width;
	uint height;
	ToneData.GetDimensions(width, height);
	uint2 work = min(Params.WorkSize, uint2(width, height));
	if (any(dispatchThreadID.xy >= work) || any(work == 0))
		return;

	const uint space = NeuralTransferModelSpace();
	float3 proxy = NeuralModelToLinear(ProxyColor[dispatchThreadID.xy].rgb, space);
	float3 model = NeuralModelToLinear(ModelColor[dispatchThreadID.xy].rgb, space);

	float proxyLuma = dot(proxy, kNeuralLuma);
	float modelLuma = dot(model, kNeuralLuma);
	// Use the resolve floor. Black pixels may be valid shadows; empty output is rejected per frame.
	float delta = log2((modelLuma + kNeuralRatioFloor) / (proxyLuma + kNeuralRatioFloor));

	ToneData[dispatchThreadID.xy] = float2(log2(proxyLuma + kNeuralRatioFloor), delta);
}
