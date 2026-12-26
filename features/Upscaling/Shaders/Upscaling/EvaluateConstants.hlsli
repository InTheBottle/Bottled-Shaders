#ifndef __UPSCALING_EVALUATE_CONSTANTS_HLSLI__
#define __UPSCALING_EVALUATE_CONSTANTS_HLSLI__

// Must match EvaluateCB in Upscaling/ORGUpscaling.cpp.
struct EvaluateConstants
{
	float2 TrueSamplingDim;
	float Sharpness;
	float pad0;
};

#endif
