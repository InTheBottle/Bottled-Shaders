#include "Common/OrgResources.hlsli"

#define NEURAL_RESOURCES(X)                       \
	X(UAV, RWStructuredBuffer<uint>, Presence, 0) \
	X(UAV, RWStructuredBuffer<uint>, DebugStats, 1)

ORG_PUSH_BLOCK(NEURAL_RESOURCES(ORG_HANDLE))
NEURAL_RESOURCES(ORG_RESOURCE)

[numthreads(1, 1, 1)] void main() {
	Presence[0] = 0;
	[unroll] for (uint i = 0; i < 4; ++i)
		DebugStats[i] = 0;
}
