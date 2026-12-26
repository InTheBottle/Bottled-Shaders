#include "NeuralRendering/ColorTransfer.hlsli"

#define NEURAL_RESOURCES(X)                          \
	X(CBUFFER, NeuralTransferParams, Transfer, 0)    \
	X(SRV, Texture2D<float4>, SourceColor, 0)        \
	X(SRV, Texture2D<float2>, VanillaAdaptation0, 1) \
	X(SRV, Texture2D<float2>, VanillaAdaptation1, 2) \
	X(UAV, RWTexture2D<float4>, DestinationColor, 0) \
	X(SAMPLER, SamplerState, LinearClampSampler, 0)

#include "NeuralRendering/TransferParams.hlsli"

#include "NeuralRendering/FrameDisplayTransform.hlsli"

[numthreads(8, 8, 1)] void main(uint3 dispatchThreadID : SV_DispatchThreadID) {
	uint width;
	uint height;
	uint sourceWidth;
	uint sourceHeight;
	DestinationColor.GetDimensions(width, height);
	SourceColor.GetDimensions(sourceWidth, sourceHeight);
	// The source may be a natively allocated game target whose valid region is
	// the top-left ActiveSize; the destination is compact at the model raster.
	uint2 active = min(Params.ActiveSize, uint2(sourceWidth, sourceHeight));
	uint2 work = min(Params.WorkSize, uint2(width, height));
	if (any(dispatchThreadID.xy >= work) || any(active == 0))
		return;

	// Map unjittered model pixels into the source raster. Use area filtering on minified axes and Catmull-
	// Rom on native axes to suppress aliasing.
	float2 footprint = float2(active) / float2(work);
	float2 scenePosition = (float2(dispatchThreadID.xy) + 0.5) * footprint;
	float2 position = scenePosition + Params.JitterOffset;
	float3 color = any(footprint > 1.0) ? SampleNeuralSourceAreaMinify(SourceColor, position, footprint, float2(active)) : SampleNeuralSourceCatmullRom(SourceColor, LinearClampSampler, position, float2(active), float2(sourceWidth, sourceHeight));
	uint2 nearest = min(uint2(scenePosition), active - 1);
	float alpha = SourceColor[nearest].a;

	NeuralDisplayTransform display = NeuralFrameDisplayTransform();
	DestinationColor[dispatchThreadID.xy] = EncodeNeuralColor(float4(color, alpha), Params.ColorDomain, NeuralTransferModelSpace(), display);
}
