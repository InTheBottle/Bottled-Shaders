#ifndef OVERLAY_SKY_HLSLI
#define OVERLAY_SKY_HLSLI

// Physical Sky's, the fog's and the medium's resources for an overlay drawn after the water (src/Features/WorldOverlays.h).
// They are too many for the push block, so one handle table holds them. Include before every other header, list
// X(LATCH, OverlaySkyTable, OverlaySky, 0) in the shader's resources, declare the push block, then OVERLAY_SKY_RESOURCES.
// After the shared headers, expand the list with OVERLAY_OWN_RESOURCE.

#define ORG_SHARED_CONSTANTS
#if defined(CS_ORG_BINDLESS)
#	define ORG_HEADER_RESOURCES
#	define VIEW_ATMOSPHERE_ORG_HANDLES
#endif
#include "Common/OrgResources.hlsli"

#if defined(CS_ORG_BINDLESS)
// Mirrors WorldOverlays::SkyTable
#	define OVERLAY_SKY_TABLE(X)                         \
		X(TexTrLut)                                      \
		X(TexSvLut)                                      \
		X(TexSkyTail)                                    \
		X(TexVolTr)                                      \
		X(TexVolLum)                                     \
		X(TexMediumCloudDepth)                           \
		X(TexVolCubeTr)                                  \
		X(TexVolCubeLum)                                 \
		X(TexVolCubeDepth)                               \
		X(ViewAtmosphereLuminance)                       \
		X(ViewAtmosphereTransmittance)                   \
		X(ViewAtmosphereData)                            \
		X(ExponentialHeightFogIntegratedLightScattering) \
		X(ExponentialHeightFogIntegratedLightScatteringFar)

#	define OVERLAY_SKY_FIELD(N) uint OrgHandle_##N;
struct OverlaySkyTable
{
	OVERLAY_SKY_TABLE(OVERLAY_SKY_FIELD)
};
#	undef OVERLAY_SKY_FIELD

#	define OVERLAY_SKY_STATIC(N) static uint OrgHandle_##N = OverlaySky.OrgHandle_##N;
// The table, and the header resources no overlay reads
#	define OVERLAY_SKY_RESOURCES                                              \
		ORG_RESOURCE(LATCH, OverlaySkyTable, OverlaySky, 0)                    \
		OVERLAY_SKY_TABLE(OVERLAY_SKY_STATIC)                                  \
		ORG_RESOURCE(UNREAD, Texture2D<float4>, DepthTexture, 17)              \
		ORG_RESOURCE(UNREAD, Texture3D<float4>, TexApLut, 63)                  \
		ORG_RESOURCE(UNREAD, Texture2D<unorm float>, TexApShadow, 64)          \
		ORG_RESOURCE(UNREAD, Texture2D<float4>, MeanProfile, 69)               \
		ORG_RESOURCE(UNREAD, Texture2D<float4>, TexDiskPhaseLut, 106)          \
		ORG_RESOURCE(UNREAD, TextureCube<float4>, TexLightningReflection, 109) \
		ORG_RESOURCE(UNREAD, Texture3D<float>, TexShadowVolume, 112)           \
		ORG_RESOURCE(UNREAD, Texture2D<float4>, TexLightningChannels, 113)
#else
struct OverlaySkyTable
{
	uint Unused;
};
#	define OVERLAY_SKY_RESOURCES
#endif

// The shader's own views, samplers and buffers: the shared constants and the latches are declared apart
#define OVERLAY_OWN_SHARED(T, N, R)
#define OVERLAY_OWN_LATCH(T, N, R)
#define OVERLAY_OWN_SAMPLER(T, N, R) ORG_RESOURCE(SAMPLER, T, N, R)
#define OVERLAY_OWN_SRV(T, N, R) ORG_RESOURCE(SRV, T, N, R)
#define OVERLAY_OWN_CBUFFER(T, N, R) ORG_RESOURCE(CBUFFER, T, N, R)
#define OVERLAY_OWN_RESOURCE(K, T, N, R) OVERLAY_OWN_##K(T, N, R)

#endif
