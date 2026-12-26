#ifndef PARTICLE_SIM_PIXEL_RESOURCES_HLSLI
#define PARTICLE_SIM_PIXEL_RESOURCES_HLSLI

// What the pixel stage's headers read. They are too many for the push block, so a handle table holds them
// (src/Features/ParticleSim/ParticleGraph.cpp). Include before every other header.

#define ORG_SHARED_CONSTANTS
#if defined(CS_ORG_BINDLESS)
#	define ORG_HEADER_RESOURCES
#	define VIEW_ATMOSPHERE_ORG_HANDLES
#	define SKYLIGHTING_PROBE_REGISTER t50
#endif
#include "Common/OrgResources.hlsli"

#if defined(CS_ORG_BINDLESS)
#	include "ParticleSim/PixelTableList.hlsli"

#	define PARTICLE_PIXEL_FIELD(N) uint OrgHandle_##N;
struct ParticlePixelTable
{
	PARTICLE_PIXEL_TABLE(PARTICLE_PIXEL_FIELD)
};
#	undef PARTICLE_PIXEL_FIELD

#	define PARTICLE_PIXEL_STATIC(N) static uint OrgHandle_##N = PixelTable.OrgHandle_##N;
#	define PARTICLE_PIXEL_RESOURCES                                              \
		ORG_RESOURCE(LATCH, ParticlePixelTable, PixelTable, 0)                    \
		PARTICLE_PIXEL_TABLE(PARTICLE_PIXEL_STATIC)                               \
		ORG_RESOURCE(UNREAD, Texture2D<float4>, DepthTexture, 17)                 \
		ORG_RESOURCE(UNREAD, TextureCube<float>, CloudSelfShadowTexture, 26)      \
		ORG_RESOURCE(UNREAD, Texture3D<float4>, TexApLut, 63)                     \
		ORG_RESOURCE(UNREAD, Texture2D<unorm float>, TexApShadow, 64)             \
		ORG_RESOURCE(UNREAD, Texture2D<float4>, TexDiskPhaseLut, 106)             \
		ORG_RESOURCE(UNREAD, TextureCube<float4>, TexLightningReflection, 109)    \
		ORG_RESOURCE(UNREAD, Texture2D<float4>, TexLightningChannels, 113)
#else
struct ParticlePixelTable
{
	uint Unused;
};
#	define PARTICLE_PIXEL_RESOURCES
#endif

#endif
