#define CAMERA_FX_RESOURCES(X)                  \
	X(SRV, Texture2D<float4>, SceneTexture, 0)  \
	X(SRV, Texture2D<float>, DepthTexture, 1)   \
	X(SAMPLER, SamplerState, LinearSampler, 0)  \
	X(CBUFFER, CameraFXFrame, Frame, 0)

#include "CameraFX/Common.hlsli"

static const int RadialSteps = 4;
static const int HitSteps = 8;

float3 SampleScene(float2 uv, float mip)
{
	return CameraFX::ToWorking(SceneTexture.SampleLevel(LinearSampler, saturate(uv), mip).rgb);
}

float GetViewDepth(float2 uv)
{
	float depth = DepthTexture.Load(int3(uv * ORG_CB(Frame).DepthParams.xy, 0));
	float4 camera = ORG_CB(Frame).CameraData;
	return ORG_CB(Frame).DepthParams.z > 0.5 ? camera.w / (camera.y + depth * camera.z) : camera.w / (camera.x - depth * camera.z);
}

float GetCircleParam(float distance, float start, float ramp)
{
	float circle = max(0.0, distance - start);
	return circle > 0.0 ? ORG_CB(Frame).Radial.x * (1.0 - 1.0 / (ramp * circle + 1.0)) : 0.0;
}

float3 SampleRadial(float2 uv, float mip)
{
	float3 color = SampleScene(uv, mip);
	[branch] if (ORG_CB(Frame).Radial.x > 0.0)
	{
		float2 offset = ORG_CB(Frame).Radial2.yz - uv;
		float distance = length(offset);
		float amount = max(0.0, GetCircleParam(distance, ORG_CB(Frame).Radial.y, ORG_CB(Frame).Radial.z) - GetCircleParam(distance, ORG_CB(Frame).Radial.w, ORG_CB(Frame).Radial2.x));
		float2 delta = (amount / RadialSteps) * (offset / max(distance, 1e-4));
		[unroll] for (int i = 1; i <= RadialSteps; i++)
			color += SampleScene(uv + delta * i, mip) + SampleScene(uv - delta * i, mip);
		color /= 2.0 * RadialSteps + 1.0;
	}
	return color;
}

float GetBlurMip(float2 uv)
{
	float mip = ORG_CB(Frame).Blur.x > 0.0 ? log2(1.0 + ORG_CB(Frame).Blur.x) : 0.0;

	[branch] if (ORG_CB(Frame).Blur.z > 0.0 && ORG_CB(Frame).DepthParams.w > 0.5)
	{
		float viewDepth = GetViewDepth(uv);
		float range = max(ORG_CB(Frame).DepthOfField.y, 1.0);
		float back = saturate((viewDepth - ORG_CB(Frame).DepthOfField.x) / range);
		float front = saturate((ORG_CB(Frame).DepthOfField.x - viewDepth) / range);
		float mode = ORG_CB(Frame).DepthOfField.z;
		float coc = mode > 1.5 ? back : (mode > 0.5 ? front : max(front, back));
		mip = max(mip, coc * saturate(ORG_CB(Frame).Blur.z) * ORG_CB(Frame).Blur.w);
	}

	float exhaustion = saturate(ORG_CB(Frame).Themes.y);
	mip = max(mip, exhaustion * (0.25 + 2.4 * ORG_CB(Frame).ThemeParams.y));

	float edge = CameraFX::EdgeDistance(uv);
	float heartbeat = saturate(ORG_CB(Frame).Themes.x) * ORG_CB(Frame).Blurs.y;
	[branch] if (heartbeat > 0.0)
		mip = max(mip, smoothstep(0.5, 1.1, edge) * heartbeat * (0.2 + 0.6 * ORG_CB(Frame).ThemeParams.x));

	float beast = saturate(ORG_CB(Frame).Transform.x);
	[branch] if (beast > 0.0)
		mip = max(mip, smoothstep(0.2, 1.0, edge) * beast * (0.9 + 1.2 * ORG_CB(Frame).Transform.z));

	float hit = saturate(ORG_CB(Frame).HitBlur.x);
	[branch] if (hit > 0.0)
		mip = max(mip, hit * (0.3 + 1.2 * smoothstep(0.15, 0.9, edge)));
	return min(mip, ORG_CB(Frame).Blur.w);
}

float3 ApplyHitSmear(float3 color, float2 uv, float mip)
{
	float amount = saturate(ORG_CB(Frame).HitBlur.x);
	float2 away = uv - ORG_CB(Frame).HitBlur.yz;
	float edge = smoothstep(0.1, 0.9, CameraFX::EdgeDistance(uv));
	float2 delta = away * (amount * (0.35 + 0.65 * edge) * 0.035 / HitSteps);
	float spacing = length(delta * ORG_CB(Frame).Resolution.xy);
	float smearMip = min(max(mip, log2(1.0 + spacing * 0.6)), ORG_CB(Frame).Blur.w);
	float2 doubled = ORG_CB(Frame).Blur.y > 0.0 ? float2(ORG_CB(Frame).Blur.y, ORG_CB(Frame).Blur.y * 0.5) : 0.0;
	float3 sum = color;
	float total = 1.0;
	[unroll] for (int i = 1; i <= HitSteps; i++)
	{
		float weight = 1.0 - i / (HitSteps + 1.0);
		sum += SampleScene(uv - delta * i + doubled * ((i & 1) ? 1.0 : -1.0), smearMip) * weight;
		total += weight;
	}
	return sum / total;
}

float3 ApplyThemes(float3 color, float2 uv)
{
	float edge = CameraFX::EdgeDistance(uv);

	float lowHealth = saturate(ORG_CB(Frame).Themes.x);
	[branch] if (lowHealth > 0.0)
	{
		float pulse = ORG_CB(Frame).ThemeParams.x;
		float strength = smoothstep(0.45, 1.15, edge) * lowHealth * (0.75 + 0.25 * pulse);
		color = lerp(color, CameraFX::Luminance(color).xxx, 0.1 * lowHealth);
		color = lerp(color, color * float3(1.0, 0.4, 0.35), strength * 0.4);
		color *= 1.0 - strength * 0.2;
	}

	float exhaustion = saturate(ORG_CB(Frame).Themes.y);
	[branch] if (exhaustion > 0.0)
	{
		float lid = ORG_CB(Frame).ThemeParams.y;
		float curve = (uv.x - 0.5) * (uv.x - 0.5) * 0.35;
		float fromEdge = min(uv.y, 1.0 - uv.y) - curve * lid;
		float open = smoothstep(lid * 0.55 - 0.04, lid * 0.55 + 0.06, fromEdge);
		open = lerp(1.0, open, saturate(lid * 10.0));
		float vignette = 1.0 - smoothstep(0.45, 1.05, edge) * 0.4 * exhaustion;
		color *= open * vignette;
	}

	float hunger = saturate(ORG_CB(Frame).Themes.z);
	[branch] if (hunger > 0.0)
	{
		float amount = hunger * (0.2 + 0.25 * ORG_CB(Frame).ThemeParams.z);
		color = lerp(color, CameraFX::Luminance(color).xxx, amount);
		color *= 1.0 - smoothstep(0.5, 1.05, edge) * 0.2 * hunger;
	}

	float poison = saturate(ORG_CB(Frame).Themes.w);
	[branch] if (poison > 0.0)
	{
		float ring = smoothstep(0.3, 1.0, edge);
		color = lerp(color, color * float3(0.7, 1.0, 0.55) + float3(0.02, 0.05, 0.0), ring * poison * 0.55);
	}

	float beast = saturate(ORG_CB(Frame).Transform.x);
	[branch] if (beast > 0.0)
	{
		float pulse = ORG_CB(Frame).Transform.z;
		bool vampire = ORG_CB(Frame).Transform.y > 0.5;
		float ring = smoothstep(0.25, 1.0, edge);
		float3 haze = vampire ? float3(0.42, 0.12, 0.3) : float3(0.62, 0.16, 0.05);
		float luma = CameraFX::Luminance(color);
		color = lerp(color, luma * haze * 2.2 + haze * 0.04, ring * beast * (0.4 + 0.2 * pulse));
		color *= 1.0 - ring * beast * (0.22 + 0.15 * pulse);
		color = lerp(color, luma.xxx, beast * (vampire ? 0.35 : 0.15) * (1.0 - ring));
	}

	return color;
}

float3 ApplyGrade(float3 color)
{
	float luma = CameraFX::Luminance(color);
	color = lerp(luma.xxx, color, ORG_CB(Frame).Grade.x);
	color = lerp(color, luma * ORG_CB(Frame).TintColor.rgb, ORG_CB(Frame).TintColor.a);
	color *= ORG_CB(Frame).Grade.y;
	color = lerp(ORG_CB(Frame).Output.y.xxx, color, ORG_CB(Frame).Grade.z);
	return lerp(color, ORG_CB(Frame).FadeColor.rgb, ORG_CB(Frame).FadeColor.a);
}

float4 main(CameraFX::Interpolants input) : SV_Target
{
	float2 uv = input.TexCoord;
	float alpha = SceneTexture.SampleLevel(LinearSampler, uv, 0.0).a;

	float2 sampleUV = uv;
	float poison = saturate(ORG_CB(Frame).Themes.w);
	[branch] if (poison > 0.0)
	{
		float time = ORG_CB(Frame).ThemeParams.w;
		sampleUV += float2(sin(time * 1.3 + uv.y * 5.0), cos(time * 1.1 + uv.x * 4.0)) * 0.0022 * poison;
	}

	float blurMip = GetBlurMip(uv);
	float3 color;
	[branch] if (ORG_CB(Frame).Blur.y > 0.0)
	{
		float2 offset = float2(ORG_CB(Frame).Blur.y, ORG_CB(Frame).Blur.y * 0.5);
		color = 0.5 * (SampleRadial(sampleUV - offset, blurMip) + SampleRadial(sampleUV + offset, blurMip));
	}
	else
	{
		color = SampleRadial(sampleUV, blurMip);
	}

	[branch] if (ORG_CB(Frame).HitBlur.x > 0.0)
		color = ApplyHitSmear(color, sampleUV, blurMip);

	color = ApplyThemes(color, uv);
	color = ApplyGrade(color);
	return float4(CameraFX::FromWorking(color), alpha);
}
