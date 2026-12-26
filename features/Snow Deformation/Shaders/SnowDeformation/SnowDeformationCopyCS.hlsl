#include "Common/OrgResources.hlsli"

#define TILE_TEXELS 64
#define FIELD_TEXELS 2048
#define MAX_TILES 1024
#define COPY_BLOCKS ((TILE_TEXELS + 2 + 7) / 8)

struct SnowTiles
{
	int4 Entries[MAX_TILES];
};

#define SNOW_COPY_RESOURCES(X)            \
	X(SRV, Texture2D<float>, Source, 0)   \
	X(UAV, RWTexture2D<float>, Before, 0) \
	X(CBUFFER, SnowTiles, Tiles, 0)
ORG_PUSH_BLOCK(SNOW_COPY_RESOURCES(ORG_HANDLE))
SNOW_COPY_RESOURCES(ORG_RESOURCE)

[numthreads(8, 8, 1)] void main(uint3 groupThreadID : SV_GroupThreadID, uint3 groupID : SV_GroupID) {
	const int4 entry = ORG_CB(Tiles).Entries[groupID.y];
	const int2 slot = int2(entry.x & 0xFF, (entry.x >> 8) & 0xFF);
	const int2 local = int2(groupID.x % COPY_BLOCKS, groupID.x / COPY_BLOCKS) * 8 + int2(groupThreadID.xy) - 1;
	[branch] if (all(local <= TILE_TEXELS))
	{
		const int2 texel = (slot * TILE_TEXELS + local) & (FIELD_TEXELS - 1);
		Before[texel] = Source.Load(int3(texel, 0));
	}
}
