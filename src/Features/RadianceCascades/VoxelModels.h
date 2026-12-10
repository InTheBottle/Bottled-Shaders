#pragma once

#include "Buffer.h"
#include "Features/RadianceCascades/TriShapeRef.h"

#include <map>
#include <memory>
#include <unordered_map>
#include <unordered_set>

/// Per-model surface cells for each clipmap level, built once per unique mesh on a worker thread from the engine's CPU copy of the mesh data and kept in one GPU pool.
class VoxelModels
{
public:
	static constexpr uint kLevels = 6;  ///< Mirrors VoxelScene::kLevels.

	/// Mirrors the entry encoding read by VoxelStampCS.hlsl.
	struct Entry
	{
		uint cell;     ///< x | y << 10 | z << 20
		uint payload;  ///< object-space face bits | opacity step << 6 | rgb vertex colour << 8, or u << 8 | v << 20 (12 bits each) for UV models
	};

	struct Range
	{
		uint offset = 0;
		uint count = 0;
	};

	struct Model
	{
		float3 origin{ 0.0f, 0.0f, 0.0f };  ///< Object-space corner of every level's cell grid.
		std::array<Range, kLevels> ranges{};
		bool ready = false;
		bool failed = false;  ///< Too large for the cell encoding or the pool: instances fall back to triangles.
	};

	/** @brief Creates the GPU pool. */
	void SetupResources();
	/** @brief Drops every model and frees the pool; builds still running are discarded when they finish. */
	void Reset();
	/** @brief Returns the cached model of this shape's mesh, queuing a build of levels from a_firstLevel up the first time it is seen; a_uv stores each cell's UV in place of its vertex colour. */
	const Model* Request(RE::BSTriShape& a_shape, uint a_firstLevel, bool a_uv);
	/** @brief Returns the cached model for this key, or null when it was never requested or has been pruned. */
	const Model* Find(const void* a_key) const
	{
		const auto it = models.find(a_key);
		return it != models.end() ? &it->second.model : nullptr;
	}
	/** @brief Stores cells built by the caller under a_key at once, replacing any it held; Prune leaves them until Remove. */
	const Model* Submit(const void* a_key, const std::array<std::vector<Entry>, kLevels>& a_entries);
	/** @brief Frees a model stored with Submit. */
	void Remove(const void* a_key);
	/** @brief Two-bit opacity step for a cell whose surfaces cover a_share of its face, placed above the payload's face bits. */
	static uint OpacityStep(float a_share);
	/** @brief Uploads finished builds into the pool, at most a budget per call; returns the meshes that became usable. */
	void Integrate(std::unordered_set<const void*>& o_changed);
	/** @brief Frees every model not requested since the previous call. */
	void Prune();

	ID3D11ShaderResourceView* GetSRV() const { return pool ? pool->srv.get() : nullptr; }
	size_t GetModelCount() const { return models.size(); }
	size_t GetPendingCount() const { return pending; }
	size_t GetUsedEntries() const { return used; }

private:
	struct Built
	{
		uint64_t serial = 0;
		float3 origin{ 0.0f, 0.0f, 0.0f };
		std::array<std::vector<Entry>, kLevels> entries;
		bool ok = false;
	};

	struct Record
	{
		uint64_t serial = 0;
		RE::NiPointer<RE::BSTriShape> owner;
		TriShapeRef data;  ///< Keeps the key's TriShape alive, so the address is not reused while the record exists.
		Model model;
		bool used = true;
		bool pinned = false;  ///< Stored with Submit: kept until Remove.
	};

	struct Shared;

	bool Allocate(uint a_count, uint& o_offset);
	void Free(const Range& a_range);
	void Release(Record& a_record);
	void EnsureWorker();

	eastl::unique_ptr<Buffer> pool;
	std::unordered_map<const void*, Record> models;
	std::unordered_map<uint64_t, const void*> bySerial;
	std::map<uint, uint> freeRanges;
	std::shared_ptr<Shared> shared;
	uint64_t nextSerial = 1;
	size_t pending = 0;
	size_t used = 0;
};
