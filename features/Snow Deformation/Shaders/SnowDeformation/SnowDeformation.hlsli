#ifndef __SNOW_DEFORMATION_HLSLI__
#define __SNOW_DEFORMATION_HLSLI__

#include "Common/BottledRegisters.hlsli"
#include "Common/SharedData.hlsli"
#include "SnowDeformation/Surface.hlsli"

// Shadow views map no frame textures, so they read the maps by their heap indices.
#if defined(SNOW_DEFORMATION_INDEXED)
Texture2D<float> SnowDeformationMap(uint index)
{
	return ResourceDescriptorHeap[index];
}
#	define SNOW_FIELD SnowDeformationMap(SharedData::snowBlanketSettings.Maps.x)
#	define SNOW_FIELD_COARSE SnowDeformationMap(SharedData::snowBlanketSettings.Maps.y)
#	define SNOW_BLANKET SnowDeformationMap(SharedData::snowBlanketSettings.Maps.z)
#else
Texture2D<float> SNOW_FIELD : register(SNOW_FIELD_REGISTER);
Texture2D<float> SNOW_FIELD_COARSE : register(SNOW_FIELD_COARSE_REGISTER);
Texture2D<float> SNOW_BLANKET : register(SNOW_BLANKET_REGISTER);
Texture2D<float4> SNOW_BLANKET_LAND : register(SNOW_BLANKET_LAND_REGISTER);
#endif

// Mirrors SnowDeformation.h's levels: cells of 0.75 and 3 units, 64 cells a tile, a fade from 11.5 to 14.8 tiles.
namespace SnowDeformation
{
	static const uint ActiveFlag = 1;
	static const uint ShadowFlag = 2;
	static const float2 CellSize = float2(0.75, 3.0);
	static const float2 TileSize = CellSize * 64.0;
	static const float FadeStart = 11.5;
	static const float FadeEnd = 14.8;
	static const float CameraClearance = 20.0;
	static const float CameraDuckInner = 32.0;
	static const float CameraDuckOuter = 64.0;
	static const float PackedSnowDepth = 4.0;
	// snow depth that hides the land texture under it, about 3 cm (Lighting.hlsl)
	static const float SnowBuryDepth = 2.0;
	static const float SurfaceWetness[4] = { 0.0, 1.0, 0.45, 0.2 };
	// distance from the blanket centre where burial starts handing the land's detail back, so no line follows the player
	static const float BurialFadeStart = 1024.0;
	static const float MinNormalZ = 0.8;
	static const float LandTolerance = 24.0;

	bool IsActive()
	{
		return (SharedData::snowBlanketSettings.Maps.w & ActiveFlag) != 0;
	}

	bool DisplacesShadows()
	{
		return (SharedData::snowBlanketSettings.Maps.w & (ActiveFlag | ShadowFlag)) == (ActiveFlag | ShadowFlag);
	}

	bool HasBlanket()
	{
		return SharedData::snowBlanketSettings.Eye.w > 0.0;
	}

	float SampleWrapped(Texture2D<float> map, float2 texel, int mask)
	{
		precise float2 low = floor(texel);
		precise float2 blend = texel - low;
		const int2 a = int2(low) & mask;
		const int2 b = (int2(low) + 1) & mask;
		precise float bottom = lerp(map.Load(int3(a, 0)), map.Load(int3(b.x, a.y, 0)), blend.x);
		precise float top = lerp(map.Load(int3(a.x, b.y, 0)), map.Load(int3(b, 0)), blend.x);
		precise float value = lerp(bottom, top, blend.y);
		return value;
	}

	float WindowFade(float2 window, float tileSize)
	{
		precise float2 fromCentre = abs(window - tileSize * 0.5);
		return 1.0 - saturate((max(fromCentre.x, fromCentre.y) / tileSize - FadeStart) / (FadeEnd - FadeStart));
	}

	float FineFade(float2 world)
	{
		const float4 fine = SharedData::snowBlanketSettings.Fine;
		return fine.w * WindowFade(world - fine.xy, TileSize.x);
	}

	float CoarseFade(float2 world)
	{
		const float4 coarse = SharedData::snowBlanketSettings.Coarse;
		return coarse.w * WindowFade(world - coarse.xy, TileSize.y);
	}

	float2 FineTexel(float2 world)
	{
		precise float2 texel = (world - SharedData::snowBlanketSettings.Fine.xy) / CellSize.x + float2(SharedData::snowBlanketSettings.Texels.xy);
		return texel;
	}

	float2 CoarseTexel(float2 world)
	{
		precise float2 texel = (world - SharedData::snowBlanketSettings.Coarse.xy) / CellSize.y + float2(SharedData::snowBlanketSettings.Texels.zw);
		return texel;
	}

	float SampleField(float2 world)
	{
		const float fineFade = FineFade(world);
		const float coarseFade = CoarseFade(world);
		float fine = 0.0;
		float coarse = 0.0;
		[branch] if (fineFade > 0.0)
			fine = SampleWrapped(SNOW_FIELD, FineTexel(world), SURFACE_FIELD_MASK);
		[branch] if (coarseFade > 0.0 && fineFade < 1.0)
			coarse = SampleWrapped(SNOW_FIELD_COARSE, CoarseTexel(world), SURFACE_FIELD_MASK) * coarseFade;
		precise float field = lerp(coarse, fine, fineFade);
		return field;
	}

	uint FieldKind(float2 world)
	{
		uint bits = 0;
		[branch] if (FineFade(world) > 0.5)
			bits = asuint(SNOW_FIELD.Load(int3(int2(floor(FineTexel(world) + 0.5)) & SURFACE_FIELD_MASK, 0)));
		else if (CoarseFade(world) > 0.0)
			bits = asuint(SNOW_FIELD_COARSE.Load(int3(int2(floor(CoarseTexel(world) + 0.5)) & SURFACE_FIELD_MASK, 0)));
		return bits & SURFACE_MASK;
	}

	float BlanketFade(float2 world)
	{
		const float4 fade = SharedData::snowBlanketSettings.Fade;
		precise float2 fromCentre = abs(world - fade.xy);
		return saturate(max(fromCentre.x, fromCentre.y) * fade.z + fade.w);
	}

	/** @brief The blanket's height before the fade around the player. */
	float BlanketRaw(float2 world)
	{
		return SampleWrapped(SNOW_BLANKET, world / 64.0, 127);
	}

	float Blanket(float2 world)
	{
		const float fade = BlanketFade(world);
		precise float raise = 0.0;
		[branch] if (fade > 0.0)
			raise = BlanketRaw(world) * fade;
		return raise;
	}

	float Combine(float raise, float field, uint kind)
	{
		precise float surface = raise + field;
		[flatten] if (HasBlanket() && kind == SURFACE_SNOW)
			surface = BlanketSurface(raise, field);
		return surface;
	}

	/** @brief How far the land's surface moves up at an absolute world position. The eye stays above it. */
	float GetDisplacement(float3 world)
	{
		precise float surface = Combine(Blanket(world.xy), SampleField(world.xy), FieldKind(world.xy));
		precise float3 fromEye = world - SharedData::snowBlanketSettings.Eye.xyz;
		precise float duck = 1.0 - smoothstep(CameraDuckInner, CameraDuckOuter, length(fromEye.xy));
		precise float ducked = min(surface, max(-CameraClearance - fromEye.z, 0.0));
		precise float displacement = lerp(surface, ducked, duck);
		return displacement;
	}

	/** @brief The object space offset that raises a vertex by the displacement. a_world is the object's absolute transform. */
	float3 GetObjectOffset(float3 position, float4 world0, float4 world1, float4 world2)
	{
		precise float3 world = float3(dot(world0.xyz, position) + world0.w, dot(world1.xyz, position) + world1.w, dot(world2.xyz, position) + world2.w);
		precise float3 offset = world2.xyz * (GetDisplacement(world) / dot(world2.xyz, world2.xyz));
		return offset;
	}

#if !defined(SNOW_DEFORMATION_INDEXED)
	/** @brief GetDisplacement for what may also lie on a mesh above the land: zero away from the land's height. */
	float GetDisplacementOnLand(float3 world)
	{
		float displacement = 0.0;
		[branch] if (HasBlanket())
		{
			const float4 land = SNOW_BLANKET_LAND.Load(int3(int2(floor(world.xy / 64.0 + 0.5)) & 127, 0));
			[branch] if (land.y >= 0.0 && abs(world.z - land.x) < LandTolerance)
				displacement = GetDisplacement(world);
		}
		return displacement;
	}
#endif

	struct Shading
	{
		float Pressed;  // packed snow above 0, wet pressed ground below
		float Buried;   // how much of the land's texture the snow hides
	};

	/** @brief The displaced land's shading at a pixel. Turns the tangent frame's rows to its slope. */
	Shading GetShading(float2 world, inout float3 tbn0, inout float3 tbn1, inout float3 tbn2)
	{
		Shading shading;
		const float4 fade = SharedData::snowBlanketSettings.Fade;
		const bool blanket = HasBlanket();
		const float raise = Blanket(world);
		const float field = SampleField(world);
		const uint kind = FieldKind(world);
		const float surface = Combine(raise, field, kind);

		const float pressed = saturate(-field / PackedSnowDepth);
		// snow left over the ground, gone once the blanket under a print has melted
		const float snowDepth = blanket && kind == SURFACE_SNOW ? surface : 0.0;
		// packed snow needs snow left under it
		const float packed = blanket ? saturate(snowDepth / PackedSnowDepth) : 1.0;
		shading.Pressed = kind == SURFACE_SNOW ? pressed * packed : -pressed * SurfaceWetness[kind];

		// thin blanket at its edges lets the land show through, before the player fade so it stays put
		shading.Buried = 0.0;
		[branch] if (snowDepth > 0.0 && BlanketFade(world) > 0.0)
		{
			const float2 fromCentre = abs(world - fade.xy);
			const float burialFade = 1.0 - smoothstep(BurialFadeStart, -fade.w / min(fade.z, -1e-6), max(fromCentre.x, fromCentre.y));
			shading.Buried = saturate(snowDepth / SnowBuryDepth) * saturate(BlanketRaw(world) * SharedData::snowBlanketSettings.Eye.w) * burialFade;
		}

		float2 gradient = 0.0;
		[branch] if (CoarseFade(world) > 0.0 || FineFade(world) > 0.0)
		{
			const float reach = 2.0 * lerp(CellSize.y, CellSize.x, FineFade(world));
			gradient = float2(
						   Combine(raise, SampleField(world + float2(reach, 0.0)), kind) - Combine(raise, SampleField(world - float2(reach, 0.0)), kind),
						   Combine(raise, SampleField(world + float2(0.0, reach)), kind) - Combine(raise, SampleField(world - float2(0.0, reach)), kind)) *
			           (0.5 / reach);
		}

		float3 normal = float3(tbn0.z, tbn1.z, tbn2.z);
		[branch] if (dot(gradient, gradient) > 1e-8 && normal.z > 0.05 * length(normal))
		{
			const float3 tangent = float3(tbn0.x, tbn1.x, tbn2.x);
			const float3 bitangent = float3(tbn0.y, tbn1.y, tbn2.y);
			normal = normalize(normal);

			float3 turned = normalize(float3(normal.xy / normal.z - gradient, 1.0));
			const float minZ = min(MinNormalZ, normal.z);
			[flatten] if (turned.z < minZ)
				turned = float3(turned.xy * (sqrt(1.0 - minZ * minZ) / max(length(turned.xy), 1e-6)), minZ);
			const float handedness = dot(cross(normal, tangent), bitangent) < 0.0 ? -1.0 : 1.0;
			float3 turnedTangent = tangent - turned * dot(turned, tangent);
			[flatten] if (dot(turnedTangent, turnedTangent) > 1e-8)
				turnedTangent = normalize(turnedTangent);
			else
				turnedTangent = normalize(cross(float3(0.0, 1.0, 0.0), turned));
			const float3 turnedBitangent = cross(turned, turnedTangent) * handedness;

			tbn0 = float3(turnedTangent.x, turnedBitangent.x, turned.x);
			tbn1 = float3(turnedTangent.y, turnedBitangent.y, turned.y);
			tbn2 = float3(turnedTangent.z, turnedBitangent.z, turned.z);
		}
		return shading;
	}
}

#endif
