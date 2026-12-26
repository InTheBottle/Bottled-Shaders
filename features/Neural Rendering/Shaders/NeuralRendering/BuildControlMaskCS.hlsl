// Per-pixel DLSSNR.ControlMask, after theosw/theosrenderpipeline (TRP, GPL-3.0). The runtime multiplies
// the mask's RGB by the global intensity, local tone and local structure parameters, which the backend
// sets to one while the mask is bound, so the mask carries the absolute values.

#include "Common/NeuralRenderingCategories.hlsli"
#include "NeuralRendering/CategoryStrengths.hlsli"
#include "NeuralRendering/ColorTransfer.hlsli"

#define NEURAL_RESOURCES(X)                         \
	X(CBUFFER, NeuralTransferParams, Transfer, 0)   \
	X(SRV, Texture2D<float>, MaterialCategories, 0) \
	X(UAV, RWTexture2D<float4>, ControlMask, 0)

#include "NeuralRendering/TransferParams.hlsli"

[numthreads(8, 8, 1)] void main(uint3 dispatchThreadID : SV_DispatchThreadID) {
	if (any(dispatchThreadID.xy >= Params.WorkSize))
		return;
	float tone = Params.ControlMaskParams.y;
	float structure = Params.ControlMaskParams.z;
	if (all(Params.GuideSize > 0) && all(Params.ActiveSize > 0)) {
		// The model texel's unjittered scene position, as EncodeColorCS samples it, carried into the guide
		// raster the way NeuralGuidePosition carries a colour pixel.
		float2 colorPosition = (float2(dispatchThreadID.xy) + 0.5) * float2(Params.ActiveSize) / float2(Params.WorkSize) + Params.JitterOffset;
		float2 guideCoord = colorPosition * float2(Params.GuideSize) / float2(Params.ActiveSize) + Params.GuideJitterOffset - 0.5;

		// Tent-filter each tap's resolved value (material times object group), as the decode does.
		tone = 0.0;
		structure = 0.0;
		float totalTapWeight = 0.0;
		[unroll] for (uint tap = 0; tap < 9; ++tap)
		{
			NeuralCategoryCode code;
			float tapWeight = NeuralCategoryTap(MaterialCategories, guideCoord, Params.GuideSize, tap, code);
			// Without the automatic skin mask, the Skin category carries Skin Structure Strength.
			bool skinStructure = code.material == NeuralRenderingCategories::Skin && Params.ControlMaskParams.w >= 0.0;
			float baseStructure = skinStructure ? Params.ControlMaskParams.w : Params.ControlMaskParams.z;
			tone += tapWeight * clamp(Params.ControlMaskParams.y * NeuralCategoryStrength(Params.CategoryLocalTone, code), 0.0, 2.0);
			structure += tapWeight * clamp(baseStructure * NeuralCategoryStrength(Params.CategoryLocalStructure, code), 0.0, 2.0);
			totalTapWeight += tapWeight;
		}
		tone /= max(totalTapWeight, 1e-5);
		structure /= max(totalTapWeight, 1e-5);
	}
	ControlMask[dispatchThreadID.xy] = float4(Params.ControlMaskParams.x, tone, structure, 1.0);
}
