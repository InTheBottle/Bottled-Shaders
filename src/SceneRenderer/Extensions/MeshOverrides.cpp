#include "SceneRenderer/Extensions/MeshOverrides.h"

#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

namespace SceneRenderer::Extensions
{
	namespace
	{
		std::shared_mutex lock;
		std::unordered_map<const RE::BSGeometry*, std::shared_ptr<const MeshOverride>> meshes;
		std::atomic<std::size_t> count{ 0 };
	}

	void SetMeshOverride(const RE::BSGeometry& a_geometry, std::shared_ptr<const MeshOverride> a_mesh)
	{
		const std::unique_lock guard(lock);
		if (a_mesh)
			meshes.insert_or_assign(&a_geometry, std::move(a_mesh));
		else
			meshes.erase(&a_geometry);
		count.store(meshes.size(), std::memory_order_release);
	}

	std::shared_ptr<const MeshOverride> MeshOverrideOf(const RE::BSGeometry& a_geometry)
	{
		if (count.load(std::memory_order_acquire) == 0)
			return nullptr;
		const std::shared_lock guard(lock);
		const auto found = meshes.find(&a_geometry);
		return found == meshes.end() ? nullptr : found->second;
	}
}
