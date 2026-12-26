#ifndef UPSCALING_NEURALRENDERING_FRAMEDISPLAYTRANSFORM
#define UPSCALING_NEURALRENDERING_FRAMEDISPLAYTRANSFORM

// Included after TransferParams.hlsli by a pass whose resources hold VanillaAdaptation0/1 and LinearClampSampler.

/** The display transform this frame's constants describe, with the last tonemap's adaptation. */
NeuralDisplayTransform NeuralFrameDisplayTransform()
{
	// ISHDR's AvgTex: x adapted luminance, y target luminance. The texture is uniform, so its centre is read.
	float2 adaptation = 0;
	if (Params.DisplayParam.x > 0.5) {
		[branch] if (Params.DisplayParam.w > 0.5)
			adaptation = VanillaAdaptation1.SampleLevel(LinearClampSampler, float2(0.5, 0.5), 0);
		else adaptation = VanillaAdaptation0.SampleLevel(LinearClampSampler, float2(0.5, 0.5), 0);
	}
	return MakeNeuralDisplayTransform(Params.DisplayParam, Params.DisplayCinematic, Params.DisplayTint, Params.DisplayExposure, adaptation,
		Params.PreviousGuideJitter.z, Params.HighlightWhite, Params.ProxyCurve);
}

#endif
