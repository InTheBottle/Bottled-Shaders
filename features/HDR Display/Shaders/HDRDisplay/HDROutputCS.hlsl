/**
 * @file HDROutputCS.hlsl
 * @brief HDR: gamma 2.2 decode, paper-white × (nits/203), BT.2020, PQ. SDR: passthrough + UI.
 */

// Dual-target (Common/OrgResources.hlsli). D3D11 binds the registers below. The ORG pass
// (ORGHDRDisplay.cpp) gives heap handles in the push block, the shared constant buffers' too
// (ORG_SHARED_CONSTANTS), and the per-frame values as a latch region.
#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

// HDRDisplay::HDRDataCB.
struct HDROutputConstants
{
	float enableHDR;
	float paperWhite;
	float peakNits;
	float hdrPad0;
	float uiBrightness;
	float isSceneLinear;
	float isMainOrLoadingMenu;
	float omitUI;  ///< 1.0 = the scene alone, without UITex (a screenshot's clean composite)
	float applyAutoHDR;              ///< 1.0 = expand SDR tonemap (Effects11 or PP SDR+AutoHDR) into HDR
};

#define HDR_OUTPUT_RESOURCES(X)               \
	X(SHARED, ConstantBuffer, Shared, 0)      \
	X(SRV, Texture2D<float4>, SceneTex, 0)    \
	X(SRV, Texture2D<float4>, UITex, 1)       \
	X(UAV, RWTexture2D<float4>, HDROutput, 0) \
	X(LATCH, HDROutputConstants, PerFrame, 0)
ORG_PUSH_BLOCK(HDR_OUTPUT_RESOURCES(ORG_HANDLE))

#include "Common/Color.hlsli"
#include "Common/DisplayMapping.hlsli"
#include "Common/SharedData.hlsli"
HDR_OUTPUT_RESOURCES(ORG_RESOURCE)

float3 CompositeUI(float3 scene, float4 ui, bool sceneIsLinear, bool sceneIsBT2020, float brightness)
{
	[branch] if (ui.a != 0.0 || any(ui.rgb != 0.0))
	{
		if (sceneIsBT2020)
			scene = Color::BT2020ToBT709(scene);
		if (sceneIsLinear)
			scene = TransferFunctions::LinearToSignedGamma22(scene);
		scene = ui.rgb * TransferFunctions::LinearToGamma22(max(0.0, brightness).xxx) + scene * (1.0 - saturate(ui.a));
		if (sceneIsLinear)
			scene = TransferFunctions::SignedGamma22ToLinear(scene);
		if (sceneIsBT2020)
			scene = Color::BT709ToBT2020(scene);
	}
	return scene;
}

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	uint width, height;
	HDROutput.GetDimensions(width, height);
	if (dispatchID.x >= width || dispatchID.y >= height)
		return;

	float4 scene = SceneTex[dispatchID.xy];
	float4 ui = PerFrame.omitUI > 0.5 ? float4(0.0, 0.0, 0.0, 0.0) : UITex[dispatchID.xy];

	bool hdrEnabled = PerFrame.enableHDR > 0.5;
	bool isMainLoading = PerFrame.isMainOrLoadingMenu > 0.5;
	bool postProcessOutput = SharedData::TonemapOwner == SharedData::TonemapOwnerPostProcessing && !isMainLoading;

	float3 finalColor;

	if (hdrEnabled) {
		bool sceneIsLinear = PerFrame.isSceneLinear > 0.5 || postProcessOutput;

		if (PerFrame.applyAutoHDR > 0.5) {
			float3 outputColor = sceneIsLinear ? scene.xyz : TransferFunctions::SignedGamma22ToLinear(scene.xyz);
			outputColor = DisplayMapping::PumboAutoHDR(outputColor, PerFrame.peakNits, PerFrame.paperWhite, 2.75, 1.0);
			scene.xyz = sceneIsLinear ? outputColor : TransferFunctions::LinearToSignedGamma22(outputColor);
		}

		float3 compositedColor = sceneIsLinear ? max(0.0, scene.rgb) : scene.rgb;
		compositedColor = CompositeUI(compositedColor, ui, sceneIsLinear, postProcessOutput, isMainLoading ? 1.0 : PerFrame.uiBrightness);
		float3 compositedColorLinear = sceneIsLinear ? compositedColor : TransferFunctions::SignedGamma22ToLinear(compositedColor);

		if (!postProcessOutput)
			compositedColorLinear = Color::BT709ToBT2020(compositedColorLinear);
		finalColor = saturate(Color::pq::Encode(max(0.0, compositedColorLinear), PerFrame.paperWhite));
	} else {
		float3 sceneGamma22 = scene.rgb;
		finalColor = ui.rgb + sceneGamma22 * (1.0 - ui.a);
		finalColor = saturate(finalColor);
	}

	HDROutput[dispatchID.xy] = float4(finalColor, 1.0);
}
