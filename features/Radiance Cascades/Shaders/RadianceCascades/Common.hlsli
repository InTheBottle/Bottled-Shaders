// Constants and helpers of the radiance cascades near layer, which works on a half-resolution grid ("work pixels").

#ifndef RC_COMMON_HLSLI
#define RC_COMMON_HLSLI

#include "Common/Math.hlsli"
#include "Common/OrgResources.hlsli"
#include "Common/SharedData.hlsli"

struct RCConstants
{
	float2 NDCToViewMul;
	float2 NDCToViewAdd;

	uint2 WorkSize;  // work pixels in use this frame (dynamic resolution applied)
	float2 RcpWorkSize;

	float2 FullUVScale;     // work uv -> uv in the full-resolution engine targets
	float2 RcpTextureSize;  // 1 / allocated size of the work-grid textures; WorkSize may cover only part of them

	uint2 FullSize;      // full-resolution pixels in use this frame
	uint2 ParentProbes;  // probe grid of cascade CascadeIndex + 1

	uint2 TileBits;  // log2 of the directions along x and y in a probe's tile
	uint2 ParentTileBits;

	uint2 SiblingBits;  // log2 of the texels along x and y the reader below averages in one fetch
	uint CascadeIndex;
	float InteriorFade;  // per game unit from the camera, see InteriorCover

	uint StepCount;       // samples per ray interval
	float IntervalStart;  // work pixels from the probe
	float StepGrowth;     // a step that starts at t ends at t * StepGrowth + StepLength
	float StepLength;

	float Thickness;  // assumed depth of surfaces, game units
	float Strength;
	float AOPower;
	float AORadius;  // distance past which a surface no longer darkens the AO, game units

	float2 ProbeJitter;   // this frame's offset of the cascade-0 probe grid, in work pixels
	float HistoryWeight;  // share of last frame kept in the resolve, 0 = none
	uint FrameIndex;

	uint3 FarDims;        // far layer cells per axis; the texture stacks six faces along z
	uint FarEnabled;      // 1 when the far layer was built this frame (exteriors with Skylighting)
	float FarBounce;      // albedo of the surfaces the far layer assumes around each cell
	float FarSky;         // weight of sky light in the far layer; 0 while the game's ambient is kept whole
	float AmbientAmount;  // share of the ambient's occlusion taken from the traced environment
	float AmbientBounce;  // share of the game's ambient term kept in the radiance; 1 leaves the lit scene as it is

	float InteriorCover;     // the interior layer carries saturate(InteriorCover - distance * InteriorFade) of a pixel's light; 0 without its grid
	float InteriorStrength;  // multiplier on interior-layer light
	float InteriorReach;     // indoors, distance past which the screen trace leaves light to the interior layer; 0 = no limit
	float MultiBounce;       // share of last frame's indirect light that bounces again; 0 without history

	uint EnvFlags;          // kEnvSkylighting, kEnvIBL: which environment inputs are bound
	uint DetailAO;          // 1 when the full-resolution traced AO (CORTAO) is bound for the upsample
	float DetailAOHistory;  // share of last frame's traced AO kept; 0 without usable history
	uint MeasureAlbedo;     // 1 when off-screen bounce takes the albedo measured on screen, 0 for FarBounce

	float2 TerrainHeightRange;  // world z of heightmap values 0 and 1
	uint TerrainBound;          // 1 when Terrain Shadows' heightmap is bound, so the far layer can skip cells under the ground
	uint AlbedoReset;           // 1 starts the measured albedo over
};

struct RCConstantBuffer
{
	RCConstants frame;
};

ORG_RESOURCE(CBUFFER, RCConstantBuffer, RCPerPass, 1)
// Copied from a member: DXC leaves fields undefined in a static copied from the buffer itself.
static const RCConstants RCFrame = ORG_CB(RCPerPass).frame;
static const float2 NDCToViewMul = RCFrame.NDCToViewMul;
static const float2 NDCToViewAdd = RCFrame.NDCToViewAdd;
static const uint2 WorkSize = RCFrame.WorkSize;
static const float2 RcpWorkSize = RCFrame.RcpWorkSize;
static const float2 FullUVScale = RCFrame.FullUVScale;
static const float2 RcpTextureSize = RCFrame.RcpTextureSize;
static const uint2 FullSize = RCFrame.FullSize;
static const uint2 ParentProbes = RCFrame.ParentProbes;
static const uint2 TileBits = RCFrame.TileBits;
static const uint2 ParentTileBits = RCFrame.ParentTileBits;
static const uint2 SiblingBits = RCFrame.SiblingBits;
static const uint CascadeIndex = RCFrame.CascadeIndex;
static const float InteriorFade = RCFrame.InteriorFade;
static const uint StepCount = RCFrame.StepCount;
static const float IntervalStart = RCFrame.IntervalStart;
static const float StepGrowth = RCFrame.StepGrowth;
static const float StepLength = RCFrame.StepLength;
static const float Thickness = RCFrame.Thickness;
static const float Strength = RCFrame.Strength;
static const float AOPower = RCFrame.AOPower;
static const float AORadius = RCFrame.AORadius;
static const float2 ProbeJitter = RCFrame.ProbeJitter;
static const float HistoryWeight = RCFrame.HistoryWeight;
static const uint FrameIndex = RCFrame.FrameIndex;
static const uint3 FarDims = RCFrame.FarDims;
static const uint FarEnabled = RCFrame.FarEnabled;
static const float FarBounce = RCFrame.FarBounce;
static const float FarSky = RCFrame.FarSky;
static const float AmbientAmount = RCFrame.AmbientAmount;
static const float AmbientBounce = RCFrame.AmbientBounce;
static const float InteriorCover = RCFrame.InteriorCover;
static const float InteriorStrength = RCFrame.InteriorStrength;
static const float InteriorReach = RCFrame.InteriorReach;
static const float MultiBounce = RCFrame.MultiBounce;
static const uint EnvFlags = RCFrame.EnvFlags;
static const uint DetailAO = RCFrame.DetailAO;
static const float DetailAOHistory = RCFrame.DetailAOHistory;
static const uint MeasureAlbedo = RCFrame.MeasureAlbedo;
static const float2 TerrainHeightRange = RCFrame.TerrainHeightRange;
static const uint TerrainBound = RCFrame.TerrainBound;
static const uint AlbedoReset = RCFrame.AlbedoReset;

static const float kSkyViewZ = 1e7;
#define kFirstPersonDepth (SharedData::CameraData.y * 1.1)  // view depth below which a pixel is the first-person body or weapon; mirrors LightLimitFix::GetFirstPersonMaxDepth
static const uint kEnvSkylighting = 1;
static const uint kEnvIBL = 2;
static const uint3 kSkyDims = uint3(256, 256, 128);                // Mirrors Skylighting::ARRAY_DIM.
static const float3 kSkyVolumeSize = 10000.0 * float3(1, 1, 0.5);  // Mirrors Skylighting::ARRAY_SIZE.
static const uint kProbeSpacing0 = 2;                              // Mirrors RadianceCascades::kProbeSpacing0.
static const float3 kLuminance = float3(0.2126, 0.7152, 0.0722);

ORG_RESOURCE(SAMPLER, SamplerState, samplerPointClamp, 0)
ORG_RESOURCE(SAMPLER, SamplerState, samplerLinearClamp, 1)

// Skylighting cells the far grid starts before the volume's edge, so far cells stay on world-aligned boundaries as the volume scrolls.
uint3 FarPhase() { return SharedData::skylightingSettings.ArrayOrigin.xyz & (kSkyDims / FarDims - 1); }

uint ProbeSpacing(uint cascade) { return kProbeSpacing0 << cascade; }

// Centre of probe p in work pixels; only cascade 0 jitters, a shift of the sparser grids reads as flicker.
float2 ProbeCentre(uint2 p, uint cascade)
{
	return (p + 0.5) * ProbeSpacing(cascade) + (cascade == 0 ? ProbeJitter : 0.0);
}

float3 WorkToViewPosition(float2 workPos, float viewZ)
{
	return float3((NDCToViewMul * (workPos * RcpWorkSize) + NDCToViewAdd) * viewZ, viewZ);
}

// Full-resolution pixel under the centre of work pixel p; integer maths, as the centre sits on a texel corner.
uint2 WorkToFullPixel(uint2 p)
{
	return min(((p * 2 + 1) * FullSize) / (WorkSize * 2), FullSize - 1);
}

// Relative change of 1 / view z per work pixel, which is linear across a plane on screen.
uint PackSlope(float2 slope) { return f32tof16(slope.x) | (f32tof16(slope.y) << 16); }
float2 UnpackSlope(uint packed) { return float2(f16tof32(packed), f16tof32(packed >> 16)); }

// Share of the light at view position P the interior layer carries, for the rest the game's ambient stays.
float InteriorShare(float3 P) { return saturate(InteriorCover - length(P) * InteriorFade); }

// How close Q lies to the plane through P, 1 on it; tolerance is a share of the view depth.
float PlaneWeight(float3 Q, float3 P, float3 N, float tolerance)
{
	return exp(-abs(dot(Q - P, N)) / max(P.z * tolerance, 1.0));
}

uint SpreadBits(uint v)
{
	v = (v | (v << 8)) & 0x00FF00FFu;
	v = (v | (v << 4)) & 0x0F0F0F0Fu;
	v = (v | (v << 2)) & 0x33333333u;
	return (v | (v << 1)) & 0x55555555u;
}

// Morton order: the directions of the cascade above that subdivide this one are neighbours in its tile.
uint DirectionIndex(uint2 local)
{
	return SpreadBits(local.x) | (SpreadBits(local.y) << 1);
}

float2 DirectionFromIndex(uint j, uint directionCount)
{
	float2 dir;
	sincos((j + 0.5) / directionCount * Math::TAU, dir.y, dir.x);
	return dir;
}

#endif
