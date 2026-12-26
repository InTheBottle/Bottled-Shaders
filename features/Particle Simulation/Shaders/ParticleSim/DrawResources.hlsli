#ifndef PARTICLE_SIM_DRAW_RESOURCES_HLSLI
#define PARTICLE_SIM_DRAW_RESOURCES_HLSLI

// The particle draws' push block. Both stages see the same block, so it holds both stages' lists.
// Mirrors DrawBlock and CloudBlock in src/Features/ParticleSim/ParticleGraph.cpp.

#define PARTICLE_COMMON_RESOURCES(X)     \
	X(SHARED, ConstantBuffer, Shared, 0) \
	X(EXTERN, ParticleSim::FrameValues, ParticleFrame, 0)

#if defined(MOUNTAIN_CLOUD)
#	define PARTICLE_VERTEX_RESOURCES(X) \
		X(SRV, StructuredBuffer<ParticleSim::CloudSprite>, Clouds, 0)
#	define PARTICLE_CLOUD_RESOURCES(X)            \
		X(SRV, Texture2D<float4>, CloudSheet, 2)   \
		X(SRV, Texture2D<float4>, MistTile, 3)     \
		X(SAMPLER, SamplerState, CloudSampler, 1)  \
		X(SAMPLER, SamplerState, MistSampler, 2)
#else
#	define PARTICLE_VERTEX_RESOURCES(X)                               \
		X(SRV, StructuredBuffer<ParticleSim::Particle>, Particles, 0) \
		X(SRV, StructuredBuffer<ParticleSim::SmokeOccluder>, SmokeOccluders, 1)
#	define PARTICLE_CLOUD_RESOURCES(X)
#endif

#define PARTICLE_PIXEL_OWN_RESOURCES(X)                                     \
	X(EXTERN_LATCH, ParticlePixelTable, PixelTable, 0)                      \
	X(EXTERN_LATCH, StrictLightDataValues, StrictLightData, 3)              \
	X(EXTERN_LATCH, DirectionalShadowLightData, DirectionalShadowLight, 98) \
	X(SAMPLER, SamplerState, LinearSampler, 0)                              \
	X(SRV, Texture2D<float>, SceneDepth, 0)                                 \
	X(SRV, Texture2D<float4>, ShadowMaskTexture, 1)                         \
	X(SRV, Texture2D<float>, FrontDepth, 4)

ORG_PUSH_BLOCK(PARTICLE_COMMON_RESOURCES(ORG_HANDLE) PARTICLE_VERTEX_RESOURCES(ORG_HANDLE) PARTICLE_PIXEL_OWN_RESOURCES(ORG_HANDLE) PARTICLE_CLOUD_RESOURCES(ORG_HANDLE))

#endif
