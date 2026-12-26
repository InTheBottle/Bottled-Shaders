// The pixel stage's handle table: one uint per resource, in this order. HLSL (PixelResources.hlsli) and C++ (ParticleGraph.cpp)
// both include this file, so keep it to this macro.
#define PARTICLE_PIXEL_TABLE(X)                      \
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
	X(ExponentialHeightFogIntegratedLightScatteringFar) \
	X(TexShadowVolume)                               \
	X(MeanProfile)                                   \
	X(ShadowHeightTexture)                           \
	X(CloudShadowsTexture)                           \
	X(SharedShadowMap)                               \
	X(EnvIBLTexture)                                 \
	X(SkyIBLTexture)                                 \
	X(SkylightingProbeArray)                         \
	X(lights)                                        \
	X(lightList)                                     \
	X(lightGrid)                                     \
	X(LocalShadows)                                  \
	X(LocalShadowMaps)                               \
	X(Noise)
