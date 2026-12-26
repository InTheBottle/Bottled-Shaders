#pragma once

#include <cstdint>
#include <memory>
#include <vector>

namespace RE
{
	class BSGeometry;
	class NiSkinPartition;
}

namespace SceneRenderer
{
	class SkinMesh;
}

/**
 * @brief Skins drawn with smaller triangles than their own (SkinFiner), which only the renderer sees.
 *
 * A skin's shape on screen says how small they are, so one is split anew as the camera nears it. The meshes are made on a worker, and
 * every geometry on the partition set takes the same one.
 */
namespace SceneRenderer::FinerSkins
{
	/** @brief One skin that wants smaller triangles. */
	struct Wanted
	{
		std::vector<RE::NiPointer<RE::BSGeometry>> geometries;     // holder: DCLF.FinerSkins.Wanted
		std::shared_ptr<const std::vector<std::uint8_t>> weights;  // per vertex: an edge with none at both ends stays whole
		float pieces = 0.0f;                                       // for an edge one unit long. 0: the skin's own mesh
	};

	/** @brief Render thread, once a frame while there is any. The first geometry is the skin's, the rest are drawn over it. */
	void Want(std::vector<Wanted>&& a_wanted);
	/** @brief Main thread, at the frame values' input point. Asks for the meshes and captures the skins that got one again. */
	void Check();

	/** @brief The longest edge a geometry should have in the world, 0 for one that keeps its mesh. Called in a capture of it. */
	using SpacingRule = float (*)(const RE::BSGeometry& a_geometry);
	/** @brief Once, at install. */
	void SetSpacingRule(SpacingRule a_rule);
	/** @brief In a capture of a_geometry: the mesh it draws in place of a_mesh, made here when the spacing rule asks for one. */
	std::shared_ptr<const SkinMesh> AtCapture(const RE::BSGeometry& a_geometry, const RE::NiSkinPartition& a_partition, std::shared_ptr<const SkinMesh> a_mesh);
}
