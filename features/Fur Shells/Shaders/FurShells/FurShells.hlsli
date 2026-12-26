#ifndef __FUR_SHELLS_HLSLI__
#define __FUR_SHELLS_HLSLI__

#include "Common/BottledRegisters.hlsli"

// Only Drawcall Limit Fix draws shells: a pass layer whose draws each name a row here and a shell (ShellLayers.h), and a menu model's
// instanced draw, which latches its row (MenuScenesNative.cpp).
namespace FurShells
{
	struct Row  // Mirrors Integrations/FurShells/FurShells.h, ShellRow
	{
		float Length;
		float Droop;
		float RootThreshold;
		float TipThreshold;
		float RootDarkening;
		float ShellColor;
		float ShellEncoding;
		float FadeStart;
		float FadeEnd;
		uint ShellCount;
		uint Flags;
		uint ShellTexture;   // heap index
		uint NormalTexture;  // heap index, for model space normals
		uint3 Pad;
	};
	static const uint SingleChannel = 1u << 0;
	static const uint RootTest = 1u << 1;
	static const uint Overlay = 1u << 2;

#if defined(LIGHTING_ORG)
	Row LoadRow(uint)
	{
		const uint4 words[4] = LightingDraw.FurRow;
		Row row;
		row.Length = asfloat(words[0].x);
		row.Droop = asfloat(words[0].y);
		row.RootThreshold = asfloat(words[0].z);
		row.TipThreshold = asfloat(words[0].w);
		row.RootDarkening = asfloat(words[1].x);
		row.ShellColor = asfloat(words[1].y);
		row.ShellEncoding = asfloat(words[1].z);
		row.FadeStart = asfloat(words[1].w);
		row.FadeEnd = asfloat(words[2].x);
		row.ShellCount = words[2].y;
		row.Flags = words[2].z;
		row.ShellTexture = words[2].w;
		row.NormalTexture = words[3].x;
		row.Pad = words[3].yzw;
		return row;
	}
#else
	StructuredBuffer<Row> Rows : register(FUR_SHELLS_REGISTER);

	Row LoadRow(uint row) { return Rows[row]; }
#endif

	static Row Fur;           // the draw's row
	static float ShellCount;  // the shells drawn at the draw's distance

	// The parts of a shell's word (ShellCull::Pack).
	uint GetRow(uint word) { return word >> 16; }
	uint GetIndex(uint word) { return word & 0x7FFFu; }

#if defined(PSHADER)
	Texture2D<float4> GetTexture()
	{
		return ResourceDescriptorHeap[NonUniformResourceIndex(Fur.ShellTexture)];
	}

	float4 SampleShell(SamplerState shellSampler, float2 uv)
	{
		return GetTexture().SampleBias(shellSampler, uv, SharedData::MipBias);
	}

	float GetStrandAlpha(float4 shellSample)
	{
		return (Fur.Flags & SingleChannel) != 0 ? shellSample.r : shellSample.a;
	}

	static const float RootSlopeBias = 0.25;

	float GetRootCover(float4 rootPosition)
	{
#	if defined(LIGHTING_ORG)
		return 0.0;  // the depth is the world's
#	else
		const float2 uv = rootPosition.xy / rootPosition.w * float2(0.5, -0.5) + 0.5;
		const float2 texel = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(uv) * SharedData::BufferDim.xy;
		const float2 texelDx = ddx(texel);
		const float2 texelDy = ddy(texel);
		const float2 depthSlope = float2(ddx(rootPosition.w), ddy(rootPosition.w));
		const float determinant = texelDx.x * texelDy.y - texelDx.y * texelDy.x;

		float2 gradient = 0.0;
		float slope = abs(depthSlope.x) + abs(depthSlope.y);
		[flatten] if (determinant > 0.25 && determinant < 4.0)
		{
			gradient = float2(depthSlope.x * texelDy.y - depthSlope.y * texelDx.y, depthSlope.y * texelDx.x - depthSlope.x * texelDy.x) / determinant;
			slope = RootSlopeBias * (abs(gradient.x) + abs(gradient.y));
		}

		// Bilinear blend of four depth comparisons, so TAA jitter moves a smooth fade instead of flipping strands at cover edges.
		const float bias = 0.03 + slope + 2e-8 * rootPosition.w * rootPosition.w;
		const float2 corner = texel - 0.5;
		const int2 base = int2(floor(corner));
		const float2 weight = corner - float2(base);
		const int2 last = int2(SharedData::BufferDim.xy) - 1;
		float4 covered;
		[unroll] for (uint i = 0; i < 4; ++i)
		{
			const int2 coord = clamp(base + int2(i & 1, i >> 1), 0, last);
			const float rootDepth = rootPosition.w + dot(gradient, float2(coord) + 0.5 - texel);
			covered[i] = SharedData::GetScreenDepth(SharedData::DepthTexture.Load(int3(coord, 0)).x) < rootDepth - bias ? 1.0 : 0.0;
		}
		const float cover = lerp(lerp(covered.x, covered.y, weight.x), lerp(covered.z, covered.w, weight.x), weight.y);
		const bool tested = (Fur.Flags & RootTest) != 0 && FrameBuffer::FrameParams.y != 0.0;  // not in first person
		return tested && rootPosition.w > 0.0 && all(uv == saturate(uv)) ? cover : 0.0;
#	endif
	}

	static const float CoverageSpread = 0.75;
	static const float CoverageLod = 3.0;
	static const float StrandRadius = 0.75;    // Strand radius at the root, in texels: neighbours overlap, so roots close up
	static const float StrandJitter = 0.2;     // How far a strand may sit from its texel's centre, in texels
	static const float StrandRoundness = 0.6;  // How far a magnified strand's normal follows its rounded surface

	/**
	 * Shell alpha a texel needs to reach this shell. The lowest shell takes RootThreshold, so wherever fur grows it
	 * hides the base surface like an undercoat instead of leaving bright gaps at the roots; the outermost shell takes
	 * TipThreshold.
	 */
	float GetThreshold(float shell)
	{
		const float height = ShellCount > 1.0 ? saturate((shell * ShellCount - 1.0) / (ShellCount - 1.0)) : 1.0;
		return lerp(Fur.RootThreshold, Fur.TipThreshold, height);
	}

	struct Coverage
	{
		float Value;          // 0 to 1, tested against per-pixel noise
		float2 StrandOffset;  // Pixel's offset from its magnified strand's axis over the strand's radius; 0 when minified
	};

	/**
	 * Minified, a texel's alpha is a strand height and coverage widens with the footprint, so fur thins smoothly with
	 * distance. Magnified, each texel holds one round strand that tapers to a point at its height, so fur seen up close
	 * shows strands instead of filtered squares. Call in uniform control flow.
	 */
	Coverage GetCoverage(float alpha, float threshold, float2 uv)
	{
		const Texture2D<float4> shellTexture = GetTexture();
		uint width, height, levels;
		shellTexture.GetDimensions(0, width, height, levels);
		const float2 texel = uv * float2(width, height);
		const float2 dx = ddx(texel);
		const float2 dy = ddy(texel);
		const float footprint = max(max(dot(dx, dx), dot(dy, dy)), 1e-8);
		const float pixelLod = 0.5 * log2(footprint);
		const float lod = pixelLod + SharedData::MipBias;

		Coverage coverage;
		const float spread = CoverageSpread * saturate(lod / CoverageLod) * alpha;
		coverage.Value = saturate((alpha + spread - threshold) / max(2.0 * spread, 1e-4));
		coverage.StrandOffset = 0.0;

		// Strands only once a texel truly spans a pixel: an upscaler's negative mip bias would make them sub-pixel and shimmer.
		const float magnified = saturate(-pixelLod);
		[branch] if (magnified > 0.0)
		{
			const float pixel = max(sqrt(footprint), 1e-3);                  // Pixel footprint in texels, for antialiased strand edges
			const float2 position = frac(uv) * float2(width, height) - 0.5;  // Texel centres at integer coordinates
			const int2 size = int2(width, height);
			const int2 base = int2(floor(position));  // -1 to size - 1
			float strand = 0.0;
			// Strands reach past their own texel, so the four nearest are tested.
			[unroll] for (uint i = 0; i < 4; ++i)
			{
				const int2 cell = base + int2(i & 1, i >> 1);
				const uint2 wrapped = uint2(cell + size) % uint2(size);
				const float strandAlpha = GetStrandAlpha(shellTexture.Load(int3(wrapped, 0)));
				const float2 jitter = (float2(Random::pcg2d(wrapped) & 0xFFFF) / 65535.0 - 0.5) * (2.0 * StrandJitter);
				const float radius = strandAlpha > threshold ? StrandRadius * saturate((strandAlpha - threshold) / max(strandAlpha - Fur.RootThreshold, 1e-3)) : 0.0;
				const float2 offset = position - (float2(cell) + jitter);
				const float covered = radius > 0.0 ? saturate((radius - length(offset)) / pixel + 0.5) : 0.0;
				if (covered > strand) {
					strand = covered;
					coverage.StrandOffset = offset / radius;
				}
			}
			coverage.Value = lerp(coverage.Value, strand, magnified);
			coverage.StrandOffset *= magnified;
		}
		return coverage;
	}

	/**
	 * Tilts a shell's normal toward the pixel's side of its magnified strand, so close strands shade as rounded.
	 * Call where the shell is drawn (quad-uniform): it takes screen derivatives.
	 */
	float3 GetStrandNormal(float3 worldNormal, float3 worldPosition, float2 uv, float2 strandOffset)
	{
		// Cotangent frame: dP/du and dP/dv from screen derivatives, independent of the mesh's tangent convention.
		const float3 dp1 = ddx(worldPosition);
		const float3 dp2 = ddy(worldPosition);
		const float2 duv1 = ddx(uv);
		const float2 duv2 = ddy(uv);
		const float3 dp2perp = cross(dp2, worldNormal);
		const float3 dp1perp = cross(worldNormal, dp1);
		const float3 tangent = dp2perp * duv1.x + dp1perp * duv2.x;
		const float3 bitangent = dp2perp * duv1.y + dp1perp * duv2.y;

		float3 result = worldNormal;
		[branch] if (any(strandOffset != 0.0))
		{
			const float2 offset = strandOffset * rsqrt(max(dot(strandOffset, strandOffset), 1.0));
			const float3 rounded = tangent * (offset.x * rsqrt(max(dot(tangent, tangent), 1e-20))) +
			                       bitangent * (offset.y * rsqrt(max(dot(bitangent, bitangent), 1e-20))) +
			                       worldNormal * sqrt(saturate(1.0 - dot(offset, offset)));
			result = normalize(lerp(worldNormal, normalize(rounded), StrandRoundness));
		}
		return result;
	}
#endif

#if defined(VSHADER) && defined(MODELSPACENORMALS)
	float3 GetModelNormal(float2 uv)
	{
		const Texture2D<float4> modelNormal = ResourceDescriptorHeap[NonUniformResourceIndex(Fur.NormalTexture)];
		uint width, height, levels;
		modelNormal.GetDimensions(0, width, height, levels);
		uint mip = min(uint(max(int(firstbithigh(max(width, height))), 9) - 9), max(levels, 1u) - 1u);
		uint2 size = max(uint2(width, height) >> mip, 1u);
		uint2 texel = min(uint2(frac(uv) * float2(size)), size - 1u);
		float3 normal = modelNormal.Load(int3(texel, mip)).xzy * 2.0 - 1.0;
		return normal * rsqrt(max(dot(normal, normal), 1e-6));
	}
#endif

#if defined(VSHADER)
	// The shells worth drawing at a distance from the bound. Never more than the cull drew (ShellCull::Shells), whose fields are rounded up.
	float GetShellCount(float distance, float pixelScale)
	{
		const float fade = saturate((Fur.FadeEnd - distance) / max(Fur.FadeEnd - Fur.FadeStart, 1.0));
		return min(round(float(Fur.ShellCount) * fade), max(ceil(Fur.Length * pixelScale / max(distance, 1.0)), 1.0));
	}

	// The shell's height, 1 for the outermost. 0 or less for a shell that is not drawn.
	float GetShell(uint index)
	{
		return (ShellCount - float(index)) / max(ShellCount, 1.0);
	}
#endif

	float GetDroop(float shell)
	{
		return min(Fur.Droop, 0.5 * Fur.Length) * shell * shell;
	}

	float GetDarkening(float shell, float facing)
	{
		return lerp(1.0, lerp(Fur.RootDarkening, 1.0, shell), smoothstep(0.0, 0.5, facing));
	}
}

#endif  // __FUR_SHELLS_HLSLI__
