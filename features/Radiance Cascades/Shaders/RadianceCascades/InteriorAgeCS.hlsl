// Interior layer, step 1: fold last frame's accumulated pixels into each cache bin, age the bins
// nobody saw (faster when the camera now sees through their cell, slower while it is off screen or hidden), and drop bins unseen for
// kCacheEvictAge so the tables keep room for new ones.
// On InteriorReset it empties the cache and the probes instead (a new cell may reuse coordinates).

#include "Common/FrameBuffer.hlsli"
#include "RadianceCascades/Common.hlsli"
#include "RadianceCascades/Interior.hlsli"

Texture2D<float4> DepthNormal : register(t0);

RWStructuredBuffer<uint> CacheKeys : register(u0);
RWStructuredBuffer<CacheAccum> CacheAccums : register(u1);
RWStructuredBuffer<CacheBin> CacheBins : register(u2);
RWStructuredBuffer<ProbeRecord> Probes : register(u3);

// Share of a bin's stored radiance replaced by each frame that sees it.
static const float kCacheBlend = 0.25;
static const uint kSlabGeneration = 32;  // frames between slab mask turnovers
static const uint kHiddenAgePeriod = 4;  // frames per age step of a bin in range whose cell is off screen or behind other surfaces

// Frames a bin no pixel reached this frame ages by: only a cell the camera should see counts against it.
uint AgeStep(uint key, uint level)
{
	const float size = kCacheCellSize[level];
	const int3 cell = CacheCell(key, (int3)floor(FrameBuffer::CameraPosAdjust.xyz / size));
	const float3 offset = (cell + 0.5) * size - FrameBuffer::CameraPosAdjust.xyz;
	if (dot(offset, offset) > kCacheRange[level] * kCacheRange[level])
		return 2u;
	const float3 centre = FrameBuffer::WorldToView(offset);
	const float radius = 0.87 * size;
	if (centre.z > radius) {
		const float2 pixel = (centre.xy / centre.z - NDCToViewAdd) / NDCToViewMul * WorkSize;
		if (all(pixel >= 0) && all(pixel < (float2)WorkSize)) {
			const float depth = DepthNormal[(uint2)pixel].x;
			if (depth > centre.z + radius)
				return kCacheSeeThroughAge;
			if (depth > centre.z - radius)
				return 1u;
		}
	}
	return (FrameIndex % kHiddenAgePeriod) == 0 ? 1u : 0u;
}

[numthreads(64, 1, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint index = dtid.x;
	if (index >= kCacheLevels * kCacheSlots)
		return;

	if (InteriorReset) {
		CacheKeys[index] = 0u;
		CacheBin empty;
		empty.radiance = 0u;
		empty.state = kCacheEvictAge;
		[unroll] for (uint f = 0; f < kCacheFaces; ++f)
		{
			CacheAccums[index * kCacheFaces + f] = (CacheAccum)0;
			CacheBins[index * kCacheFaces + f] = empty;
		}
		if (index < kProbeDim * kProbeDim * kProbeDim)
			Probes[index] = (ProbeRecord)0;
		return;
	}

	const uint key = CacheKeys[index];
	if (key == 0u)
		return;
	const uint level = index / kCacheSlots;
	if (key == kCacheTombstone) {
		if (CacheKeys[level * kCacheSlots + ((index + 1) & (kCacheSlots - 1))] == 0u)
			CacheKeys[index] = 0u;
		return;
	}

	const uint ageStep = AgeStep(key, level);
	const bool turnover = (FrameIndex % kSlabGeneration) == 0;
	bool alive = false;
	[unroll] for (uint f = 0; f < kCacheFaces; ++f)
	{
		const uint binIndex = index * kCacheFaces + f;
		const CacheAccum acc = CacheAccums[binIndex];
		CacheBin bin = CacheBins[binIndex];
		uint age = bin.state & 0xFFFFu;
		uint slabs = bin.state >> 16;
		if (turnover && (slabs & 0xFFu) != 0u)
			slabs = (slabs & 0xFFu) << 8;

		if (acc.count > 0) {
			const float3 seen = float3(acc.r, acc.g, acc.b) / (acc.count * kCacheFixedScale);
			bin.radiance = PackRadiance(age >= kCacheEvictAge ? seen : lerp(UnpackRadiance(bin.radiance), seen, kCacheBlend));
			bin.state = slabs << 16;
			CacheAccums[binIndex] = (CacheAccum)0;
			CacheBins[binIndex] = bin;
			alive = true;
		} else if (age < kCacheEvictAge) {
			age = min(age + ageStep, kCacheEvictAge);
			bin.state = age < kCacheEvictAge ? ((slabs << 16) | age) : kCacheEvictAge;
			CacheBins[binIndex] = bin;
			alive = alive || age < kCacheEvictAge;
		}
	}
	if (!alive)
		CacheKeys[index] = kCacheTombstone;
}
