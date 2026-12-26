#pragma once

#include <cstdint>
#include <memory>

/**
 * @brief Meshes a feature draws a geometry with, in place of the geometry's own.
 *
 * Only the renderer reads them: the engine keeps its mesh for decals, collision and other plugins. SceneCapture asks here at every capture of
 * a geometry, so a change needs a new capture of it (Scene::PushGeometryUpdate, kRenderer).
 */
namespace SceneRenderer::Extensions
{
	/** @brief A triangle list with 16-bit indices, in the vertex layout of the geometry it stands in for. */
	struct MeshOverride
	{
		winrt::com_ptr<ID3D11Buffer> vertices;
		winrt::com_ptr<ID3D11Buffer> indices;
		std::uint64_t vertexDesc = 0;
		std::uint32_t vertexCount = 0;
		std::uint32_t triangleCount = 0;
	};

	/** @brief Any thread. Null takes the override away. The caller holds the geometry while it has one, so its address names no other. */
	void SetMeshOverride(const RE::BSGeometry& a_geometry, std::shared_ptr<const MeshOverride> a_mesh);
	/** @brief Any thread. Null for a geometry that draws its own mesh. */
	std::shared_ptr<const MeshOverride> MeshOverrideOf(const RE::BSGeometry& a_geometry);
}
