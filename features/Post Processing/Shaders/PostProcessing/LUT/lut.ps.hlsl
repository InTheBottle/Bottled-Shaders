// LUT application: purely per-pixel lookup. SV_Position at pixel centers is
// tid + 0.5.

#include "PostProcessing/fullscreen.hlsli"

#include "Common/Color.hlsli"

Texture2D<float3> TexColor : register(t0);
Texture2D<float3> TexLut : register(t1);
Texture3D<float3> TexLut3D : register(t2);
// Scene LUTs: 2D in t3-t6, 3D in t7-t10
Texture2D<float3> TexSlot0 : register(t3);
Texture2D<float3> TexSlot1 : register(t4);
Texture2D<float3> TexSlot2 : register(t5);
Texture2D<float3> TexSlot3 : register(t6);
Texture3D<float3> TexSlot3D0 : register(t7);
Texture3D<float3> TexSlot3D1 : register(t8);
Texture3D<float3> TexSlot3D2 : register(t9);
Texture3D<float3> TexSlot3D3 : register(t10);
// Stacked layers: 2D in t11-t16, 3D in t17-t22
Texture2D<float3> TexLayer0 : register(t11);
Texture2D<float3> TexLayer1 : register(t12);
Texture2D<float3> TexLayer2 : register(t13);
Texture2D<float3> TexLayer3 : register(t14);
Texture2D<float3> TexLayer4 : register(t15);
Texture2D<float3> TexLayer5 : register(t16);
Texture3D<float3> TexLayer3D0 : register(t17);
Texture3D<float3> TexLayer3D1 : register(t18);
Texture3D<float3> TexLayer3D2 : register(t19);
Texture3D<float3> TexLayer3D3 : register(t20);
Texture3D<float3> TexLayer3D4 : register(t21);
Texture3D<float3> TexLayer3D5 : register(t22);

cbuffer LUTCB : register(b1)
{
	float3 InputMin : packoffset(c0.x);
	float Strength : packoffset(c0.w);
	float3 InputMax : packoffset(c1.x);
	int LutType : packoffset(c1.w);
	float4 SlotWeights : packoffset(c2);
	int4 SlotTypes : packoffset(c3);
	float BaseWeight : packoffset(c4.x);
	int GammaInput : packoffset(c4.y);
	int BaseTile : packoffset(c4.z);
	int BaseRow : packoffset(c4.w);
	float4 LayerWeights[2] : packoffset(c5);
	int4 LayerTypes[2] : packoffset(c7);
	int4 LayerTiles[2] : packoffset(c9);
	int4 LayerRows[2] : packoffset(c11);
	int4 LayerGamma[2] : packoffset(c13);
	int4 SlotTiles : packoffset(c15);
};

// ENB / Resolve LUTs index gamma-encoded colour
float3 GammaEncode(float3 color) { return pow(max(color, 0), 1.0 / 2.2); }
float3 GammaDecode(float3 color) { return pow(max(color, 0), 2.2); }

// x -> y -> z
float3 biLerp(in float3 values[8], in float3 lerpFactors)
{
	float3 x1 = lerp(values[0], values[1], lerpFactors.x);
	float3 x2 = lerp(values[2], values[3], lerpFactors.x);
	float3 x3 = lerp(values[4], values[5], lerpFactors.x);
	float3 x4 = lerp(values[6], values[7], lerpFactors.x);
	float3 y1 = lerp(x1, x2, lerpFactors.y);
	float3 y2 = lerp(x3, x4, lerpFactors.y);
	float3 z = lerp(y1, y2, lerpFactors.z);
	return z;
}

float3 ApplyLut1D(float3 color, bool perChannel, Texture2D<float3> lut, uint width)
{
	[branch] if (!perChannel)
	{
		float luma = Color::RGBToLuminance(color);
		float pxCoord = (luma - InputMin.x) / (InputMax.x - InputMin.x) * (width - 1);
		int px0 = clamp(int(pxCoord), 0, width - 1);
		int px1 = min(px0 + 1, width - 1);
		float targetLuma = lerp(lut[int2(px0, 0)].x, lut[int2(px1, 0)].x, saturate(pxCoord - px0));
		color *= targetLuma / (luma + 1e-8);
	}
	else
	{
		float3 pxCoord = (color - InputMin) / (InputMax - InputMin) * (width - 1);
		int3 px0 = clamp(int3(pxCoord), 0, width - 1);
		int3 px1 = min(px0 + 1, width - 1);
		float3 lerpFactors = saturate(pxCoord - px0);
		color.r = lerp(lut[int2(px0.x, 0)].x, lut[int2(px1.x, 0)].x, lerpFactors.x);
		color.g = lerp(lut[int2(px0.y, 0)].y, lut[int2(px1.y, 0)].y, lerpFactors.y);
		color.b = lerp(lut[int2(px0.z, 0)].z, lut[int2(px1.z, 0)].z, lerpFactors.z);
	}
	return color;
}

// strip: dims is (tile, tile, slices) and the strip starts rowOffset texels down (atlas rows)
float3 ApplyLut3D(float3 color, bool strip, Texture2D<float3> lut, Texture3D<float3> lut3D, uint3 dims, uint rowOffset = 0)
{
	float3 pxCoord = (color - InputMin) / (InputMax - InputMin) * (dims - 1);
	int3 px0 = clamp(int3(pxCoord), 0, dims - 1);
	int3 px1 = min(px0 + 1, dims - 1);
	float3 lerpFactors = saturate(pxCoord - px0);

	float3 lutSamples[8];
	[branch] if (strip)
	{
		lutSamples[0] = lut[int2(px0.x + dims.y * px0.z, px0.y + rowOffset)];
		lutSamples[1] = lut[int2(px1.x + dims.y * px0.z, px0.y + rowOffset)];
		lutSamples[2] = lut[int2(px0.x + dims.y * px0.z, px1.y + rowOffset)];
		lutSamples[3] = lut[int2(px1.x + dims.y * px0.z, px1.y + rowOffset)];
		lutSamples[4] = lut[int2(px0.x + dims.y * px1.z, px0.y + rowOffset)];
		lutSamples[5] = lut[int2(px1.x + dims.y * px1.z, px0.y + rowOffset)];
		lutSamples[6] = lut[int2(px0.x + dims.y * px1.z, px1.y + rowOffset)];
		lutSamples[7] = lut[int2(px1.x + dims.y * px1.z, px1.y + rowOffset)];
	}
	else
	{
		lutSamples[0] = lut3D[px0];
		lutSamples[1] = lut3D[int3(px1.x, px0.y, px0.z)];
		lutSamples[2] = lut3D[int3(px0.x, px1.y, px0.z)];
		lutSamples[3] = lut3D[int3(px1.x, px1.y, px0.z)];
		lutSamples[4] = lut3D[int3(px0.x, px0.y, px1.z)];
		lutSamples[5] = lut3D[int3(px1.x, px0.y, px1.z)];
		lutSamples[6] = lut3D[int3(px0.x, px1.y, px1.z)];
		lutSamples[7] = lut3D[px1];
	}

	return biLerp(lutSamples, lerpFactors);
}

// type: 0 - 1d luma, 1 - 1d per channel, 2 - 3d in 2d, 3 - 3d
// tile: cube edge of a 3d-in-2d strip (0 = the texture height); row: which strip of an atlas
float3 ApplyLut(float3 color, int type, Texture2D<float3> lut, Texture3D<float3> lut3D, int tile = 0, int row = 0)
{
	uint3 dims = 0;
	[branch] if (type == 3)
		lut3D.GetDimensions(dims.x, dims.y, dims.z);
	else lut.GetDimensions(dims.x, dims.y);

	const uint edge = tile > 0 ? uint(tile) : dims.y;
	const uint3 stripDims = uint3(edge, edge, dims.x / edge);

	float3 result;
	[branch] if (type <= 1)
		result = ApplyLut1D(color, type == 1, lut, dims.x);
	else result = ApplyLut3D(color, type == 2, lut, lut3D, type == 2 ? stripDims : dims, uint(row) * edge);
	return result;
}

float3 ApplyLutEncoded(float3 color, bool gamma, int type, Texture2D<float3> lut, Texture3D<float3> lut3D, int tile = 0, int row = 0)
{
	float3 result = ApplyLut(gamma ? GammaEncode(color) : color, type, lut, lut3D, tile, row);
	return gamma ? GammaDecode(result) : result;
}

// One stacked layer: color = lerp(color, LUT(color), weight)
float3 ApplyLayer(float3 color, float weight, int type, int tile, int row, bool gamma, Texture2D<float3> lut, Texture3D<float3> lut3D)
{
	return lerp(color, ApplyLutEncoded(color, gamma, type, lut, lut3D, tile, row), weight);
}

#define APPLY_LAYER(reg, comp, tex2D, tex3D) \
	[branch] if (LayerTypes[reg].comp >= 0 && LayerWeights[reg].comp > 0) \
		color = ApplyLayer(color, LayerWeights[reg].comp, LayerTypes[reg].comp, LayerTiles[reg].comp, LayerRows[reg].comp, LayerGamma[reg].comp != 0, tex2D, tex3D);

float4 main(FullscreenTriangleVSOutput input) : SV_Target
{
	uint2 tid = uint2(input.Position.xy);

	const float3 original = TexColor[tid].rgb;

	// Scene LUTs take their weights; the base LUT, or the ungraded image without one, takes the rest.
	const bool gamma = GammaInput != 0;
	float3 color = BaseWeight * original;
	[branch] if (LutType >= 0 && BaseWeight > 0)
		color = BaseWeight * ApplyLutEncoded(original, gamma, LutType, TexLut, TexLut3D, BaseTile, BaseRow);
	[branch] if (SlotTypes.x >= 0)
		color += SlotWeights.x * ApplyLutEncoded(original, gamma, SlotTypes.x, TexSlot0, TexSlot3D0, SlotTiles.x);
	[branch] if (SlotTypes.y >= 0)
		color += SlotWeights.y * ApplyLutEncoded(original, gamma, SlotTypes.y, TexSlot1, TexSlot3D1, SlotTiles.y);
	[branch] if (SlotTypes.z >= 0)
		color += SlotWeights.z * ApplyLutEncoded(original, gamma, SlotTypes.z, TexSlot2, TexSlot3D2, SlotTiles.z);
	[branch] if (SlotTypes.w >= 0)
		color += SlotWeights.w * ApplyLutEncoded(original, gamma, SlotTypes.w, TexSlot3, TexSlot3D3, SlotTiles.w);

	// Stacked layers, in order, each mixed in by its weight
	APPLY_LAYER(0, x, TexLayer0, TexLayer3D0)
	APPLY_LAYER(0, y, TexLayer1, TexLayer3D1)
	APPLY_LAYER(0, z, TexLayer2, TexLayer3D2)
	APPLY_LAYER(0, w, TexLayer3, TexLayer3D3)
	APPLY_LAYER(1, x, TexLayer4, TexLayer3D4)
	APPLY_LAYER(1, y, TexLayer5, TexLayer3D5)

	color = lerp(original, color, saturate(Strength));

	return float4(color, 1);
}
