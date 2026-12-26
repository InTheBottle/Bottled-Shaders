#ifndef __PARTICLE_SIM_COMMON_HLSLI__
#define __PARTICLE_SIM_COMMON_HLSLI__

#include "Common/OrgResources.hlsli"

namespace ParticleSim
{
	static const uint SlotsPerEvent = 64;

	static const uint TypeDust = 0;
	static const uint TypeSnow = 1;
	static const uint TypeClod = 2;
	static const uint TypeDroplet = 3;
	static const uint TypeMist = 4;
	static const uint TypeBreath = 5;
	static const uint TypeCount = 6;
	static const uint TypeLeaf = 7;

	static const uint FlagSnowy = 0x100u;
	static const uint FlagDrift = 0x200u;
	static const uint FlagNeedle = 0x100u;
	static const uint FlagResting = 0x200u;
	static const uint FlagFloating = 0x400u;
	static const uint FlagChaff = 0x800u;
	static const uint FlagFluff = 0x1000u;
	static const uint FlagFirefly = 0x2000u;
	static const uint FlagPollen = 0x4000u;
	static const uint FlagGnat = 0x8000u;
	static const uint FlagPerched = 0x10000u;
	static const uint FlagWinged = 0x20000u;
	static const uint FlagMoth = 0x40000u;
	static const uint FlagDragonfly = 0x80000u;
	static const uint FlagBird = 0x100000u;
	static const uint FlagMote = 0x200000u;
	static const uint FlagBat = 0x400000u;
	static const uint FlagEmber = 0x1000000u;

	static const uint LeafKindNone = 0;
	static const uint LeafKindAutumn = 1;
	static const uint LeafKindGreen = 2;
	static const uint LeafKindGrass = 3;
	static const uint LeafKindFirefly = 4;
	static const uint LeafKindPollen = 5;
	static const uint LeafKindGnat = 6;
	static const uint LeafKindButterfly = 7;
	static const uint LeafKindMoth = 8;
	static const uint LeafKindDragonfly = 9;
	static const uint LeafKindBird = 10;
	static const uint LeafKindMote = 11;
	static const uint LeafKindBat = 12;
	static const uint LeafKindEmber = 13;

	static const uint LeafFlagReact = 1u << 0;
	static const uint LeafFlagHighlight = 1u << 1;
	static const uint LeafEventLandSlope = 1u << 0;
	static const uint LeafEventAmbient = 1u << 1;

	static const float LeafFlightTime = 6.0;
	static const float LeafLift = 0.5;

	static const uint SurfaceHard = 0;
	static const uint SurfaceDirt = 1;
	static const uint SurfaceGravel = 2;
	static const uint SurfaceSand = 3;
	static const uint SurfaceGrass = 4;
	static const uint SurfaceMud = 5;
	static const uint SurfaceSnow = 6;
	static const uint SurfaceIce = 7;
	static const uint SurfaceAsh = 8;
	static const uint SurfaceWater = 9;

	static const uint FrameFlagWetness = 1u << 0;
	static const uint FrameFlagSnowCover = 1u << 1;
	static const uint FrameFlagFog = 1u << 2;
	static const uint FrameFlagInterior = 1u << 3;
	static const uint FrameFlagBlanket = 1u << 4;
	static const uint FrameFlagField = 1u << 5;
	static const uint FrameFlagWBOIT = 1u << 6;
	static const uint FrameFlagSolidPass = 1u << 7;
	static const uint FrameFlagFrontPass = 1u << 8;

	static const uint EventFlagLanding = 1u << 0;
	static const uint EventFlagWade = 1u << 1;
	static const uint EventFlagBreath = 1u << 2;
	static const uint EventFlagDrift = 1u << 4;

	struct Particle
	{
		float3 Position;
		float Age;
		float3 Velocity;
		float Lifetime;
		float3 Color;
		float Size;
		uint Type;
		float GroundZ;
		float Growth;
		float Opacity;
		float4 Extra;
	};

	struct SpawnEvent
	{
		float3 Position;
		uint FirstSlot;
		float3 Velocity;
		uint Surface;
		float2 Forward;
		float Strength;
		float Scale;
		uint Seed;
		uint Flags;
		uint SlotCount;
		float Clearance;
		uint LeafSlot;
		uint LeafCount;
		uint LeafKind;
		float WaterZ;
		float2 LandSlope;
		uint LeafEventFlags;
		float LeafPad;
	};

	static const uint TypeCloud = 8;
	static const uint TypeRiverMist = 9;
	static const uint TypeFireSmoke = 10;
	static const uint CloudKindMist = 1;
	static const uint CloudKindBillboard = 2;
	static const float CloudDrift = 0.004;

	struct CloudSprite
	{
		float3 Position;
		float HalfWidth;
		float HalfHeight;
		float BandTop;
		float BandHeight;
		float UStart;
		float UWidth;
		float Opacity;
		float Seed;
		float Softness;
		float2 Along;
		float HalfDepth;
		float Shade;
		uint Kind;
		float3 Pad;
	};

	static const uint MaxSmokeOccluders = 480;
	static const float SmokeSheetAlpha = 0.6;

	struct SmokeOccluder
	{
		float3 Position;
		float Radius;
		float Opacity;
		float3 Pad;
	};

	static const uint MaxMovers = 16;
	static const uint MaxForces = 8;

	struct FrameValues
	{
		float4 FogNearColor;
		float4 FogFarColor;
		float4 FogParams;
		float DeltaTime;
		float Gravity;
		uint EventCount;
		uint MaxParticles;
		float DustIntensity;
		float SnowIntensity;
		float SplashIntensity;
		float SizeScale;
		float LifetimeScale;
		float Opacity;
		float SoftDistance;
		uint FrameFlags;
		float2 Wind;
		float Time;
		float WadeIntensity;
		int2 BlanketCell;
		int2 FieldTile;
		float4 SurfaceParams;
		uint2 SurfaceMasks;
		float2 WadeCounts;
		uint MoverCount;
		uint LeafBase;
		uint LeafMax;
		float LeafGroundTime;
		float LeafSizeScale;
		float LeafWind;
		float RenderHeight;
		uint LeafFlags;
		float4 Movers[MaxMovers * 2];
		float4 FireflyParams;
		float4 Forces[MaxForces * 2];
		float4 ForceParams;
	};

	ORG_RESOURCE(CBUFFER, FrameValues, ParticleFrame, 0)

	static float4 FogNearColor = ORG_CB(ParticleFrame).FogNearColor;
	static float4 FogFarColor = ORG_CB(ParticleFrame).FogFarColor;
	static float4 FogParams = ORG_CB(ParticleFrame).FogParams;
	static float DeltaTime = ORG_CB(ParticleFrame).DeltaTime;
	static float Gravity = ORG_CB(ParticleFrame).Gravity;
	static uint EventCount = ORG_CB(ParticleFrame).EventCount;
	static uint MaxParticles = ORG_CB(ParticleFrame).MaxParticles;
	static float DustIntensity = ORG_CB(ParticleFrame).DustIntensity;
	static float SnowIntensity = ORG_CB(ParticleFrame).SnowIntensity;
	static float SplashIntensity = ORG_CB(ParticleFrame).SplashIntensity;
	static float SizeScale = ORG_CB(ParticleFrame).SizeScale;
	static float LifetimeScale = ORG_CB(ParticleFrame).LifetimeScale;
	static float Opacity = ORG_CB(ParticleFrame).Opacity;
	static float SoftDistance = ORG_CB(ParticleFrame).SoftDistance;
	static uint FrameFlags = ORG_CB(ParticleFrame).FrameFlags;
	static float2 Wind = ORG_CB(ParticleFrame).Wind;
	static float Time = ORG_CB(ParticleFrame).Time;
	static float WadeIntensity = ORG_CB(ParticleFrame).WadeIntensity;
	static int2 BlanketCell = ORG_CB(ParticleFrame).BlanketCell;
	static int2 FieldTile = ORG_CB(ParticleFrame).FieldTile;
	static float4 SurfaceParams = ORG_CB(ParticleFrame).SurfaceParams;
	static uint2 SurfaceMasks = ORG_CB(ParticleFrame).SurfaceMasks;
	static float2 WadeCounts = ORG_CB(ParticleFrame).WadeCounts;
	static uint MoverCount = ORG_CB(ParticleFrame).MoverCount;
	static uint LeafBase = ORG_CB(ParticleFrame).LeafBase;
	static uint LeafMax = ORG_CB(ParticleFrame).LeafMax;
	static float LeafGroundTime = ORG_CB(ParticleFrame).LeafGroundTime;
	static float LeafSizeScale = ORG_CB(ParticleFrame).LeafSizeScale;
	static float LeafWind = ORG_CB(ParticleFrame).LeafWind;
	static float RenderHeight = ORG_CB(ParticleFrame).RenderHeight;
	static uint LeafFlags = ORG_CB(ParticleFrame).LeafFlags;
	static float4 FireflyParams = ORG_CB(ParticleFrame).FireflyParams;
	static float4 ForceParams = ORG_CB(ParticleFrame).ForceParams;

	float4 MoverRow(uint row)
	{
		return ORG_CB(ParticleFrame).Movers[row];
	}

	/** A quad's corner from a six-vertex triangle list. */
	float2 QuadCorner(uint vertexID)
	{
		uint index = vertexID < 3u ? vertexID : 6u - vertexID;
		return float2(index & 1u, index >> 1u) * 2.0 - 1.0;
	}

	float Hash(uint seed)
	{
		seed ^= seed >> 16;
		seed *= 0x7feb352du;
		seed ^= seed >> 15;
		seed *= 0x846ca68bu;
		seed ^= seed >> 16;
		return float(seed) * (1.0 / 4294967296.0);
	}

	float Hash(uint seed, uint salt)
	{
		return Hash(seed * 0x9E3779B9u + salt * 0x85EBCA6Bu + 0x68E31DA4u);
	}

	float3 ForceAcceleration(float3 position)
	{
		float3 acceleration = 0.0;
		uint count = min((uint)(ForceParams.x + 0.5), MaxForces);
		[loop] for (uint i = 0; i < count; i++)
		{
			float4 source = ORG_CB(ParticleFrame).Forces[i * 2];
			float4 push = ORG_CB(ParticleFrame).Forces[i * 2 + 1];
			float3 offset = position - source.xyz;
			float distance = length(offset);
			if (distance >= source.w)
				continue;
			bool directional = dot(push.xyz, push.xyz) > 1e-4;
			if (directional && dot(offset, push.xyz) < -source.w * 0.3)
				continue;
			float falloff = 1.0 - distance / source.w;
			float3 direction = directional ? push.xyz : (distance > 1e-3 ? offset / distance : float3(0.0, 0.0, 1.0));
			acceleration += (direction + float3(0.0, 0.0, 0.35)) * push.w * falloff * falloff;
		}
		return acceleration;
	}

	bool IsHoverer(uint type)
	{
		return (type & (FlagFirefly | FlagPollen | FlagGnat | FlagWinged | FlagDragonfly | FlagBird)) != 0;
	}

	static const float ButterflyWingBeat = 22.0;
	static const float MothWingBeat = 34.0;

	float WingOpen(Particle particle, float seed)
	{
		float beat = (particle.Type & FlagMoth) ? MothWingBeat : ButterflyWingBeat;
		return abs(cos(particle.Age * beat * 0.5 + seed * 57.0));
	}

	static const uint WingMonarch = 0;
	static const uint WingMorpho = 1;
	static const uint WingLuna = 2;
	static const uint WingBrownMoth = 3;

	uint WingSpecies(uint type, float seed)
	{
		float pick = frac(seed * 13.7);
		if (type & FlagMoth)
			return pick < 0.3 ? WingLuna : WingBrownMoth;
		return pick < 0.55 ? WingMonarch : WingMorpho;
	}

	float2 WingBodyAxis(uint species)
	{
		static const float2 axes[4] = { float2(0.734, 0.109), float2(0.709, 0.115), float2(1.045, -0.195), float2(0.813, 0.18) };
		return axes[species];
	}

	float LeafMaxAge()
	{
		return (LeafFlightTime + LeafGroundTime) * 2.5;
	}

	float LeafOrientationAge(Particle particle)
	{
		bool resting = (particle.Type & FlagResting) != 0;
		return (resting ? particle.Velocity.z : particle.Age) - particle.Extra.w;
	}

	float LeafYaw(Particle particle, float seed)
	{
		return seed * 6.28318530718 + LeafOrientationAge(particle) * particle.Growth * 0.15;
	}

	float FireflyFlash(float seed, float clusterSeed, float time, out uint kind)
	{
		bool synced = frac(clusterSeed * 7.77) < 0.4;
		float pick = frac((synced ? clusterSeed : seed) * 13.37);
		kind = pick < 0.5 ? 0u : (pick < 0.8 ? 1u : 2u);
		if (synced && kind == 2u)
			kind = 0u;
		float own = frac(seed * 5.3);
		float period = kind == 2u ? lerp(4.0, 7.0, own) : lerp(3.0, 6.0, synced ? frac(clusterSeed * 3.1) : own);
		float offset = synced ? frac(clusterSeed * 9.7) + (frac(seed * 29.1) - 0.5) * 0.1 : frac(seed * 29.1);
		float t = frac(time / period + offset) * period;
		float single = smoothstep(0.0, 0.06, t) * (1.0 - smoothstep(0.3, 0.75, t));
		float blink = max(smoothstep(0.0, 0.04, t) * (1.0 - smoothstep(0.08, 0.2, t)), smoothstep(0.32, 0.36, t) * (1.0 - smoothstep(0.4, 0.55, t)));
		float swell = sin(saturate(t / 1.8) * 3.14159265);
		float glow = 0.55 * swell * sqrt(swell);
		return kind == 0u ? single : (kind == 1u ? blink : glow);
	}

	float LeafSurfaceZ(Particle particle, out bool water)
	{
		if (particle.Type & FlagPerched) {
			water = false;
			return particle.Extra.z + LeafLift;
		}
		float ground = particle.GroundZ + dot(particle.Extra.xy, particle.Position.xy);
		water = particle.Extra.z > ground;
		return max(ground, particle.Extra.z) + LeafLift;
	}
}

#endif
