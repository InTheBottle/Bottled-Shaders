#include "Common/OrgResources.hlsli"

#define COPY_RESOURCES(X)                          \
	X(SRV, Texture2D<float4>, Source, 0)           \
	X(UAV, RWTexture2D<float4>, Output, 0)         \
	X(SAMPLER, SamplerState, LinearSampler, 0)

ORG_PUSH_BLOCK(COPY_RESOURCES(ORG_HANDLE))
COPY_RESOURCES(ORG_RESOURCE)

[numthreads(8, 8, 1)] void main(uint3 id
								: SV_DispatchThreadID) {
	uint2 size;
	Output.GetDimensions(size.x, size.y);
	if (any(id.xy >= size))
		return;
	Output[id.xy] = Source.SampleLevel(LinearSampler, (id.xy + 0.5) / size, 0);
}
