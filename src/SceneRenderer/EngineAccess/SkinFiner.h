#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

/**
 * @brief Splits a skinned mesh's triangles into smaller ones on the same planes.
 *
 * The mesh's own vertices stay first and in order. Every vertex, theirs too, gets kParentBytes at its end, which SoftBody.hlsli reads for the
 * new ones: the three vertices it lies between (16 bits each), then its parts of the first and the second and the split, 5 bits each.
 */
namespace SceneRenderer::SkinFiner
{
	inline constexpr std::uint32_t kParentBytes = 8;
	inline constexpr std::uint32_t kMaxSplit = 16;

	struct Mesh
	{
		std::uint64_t vertexDesc = 0;
		std::uint32_t vertexCount = 0;
		std::vector<std::uint8_t> vertices;
		std::vector<std::vector<std::uint16_t>> lists;  // a triangle list per skin partition
	};

	struct Edges
	{
		float mean = 0.0f;  // the root of the mean square, 0 when no triangle is split
		float longest = 0.0f;
	};

	/** @brief Whether Split knows a_vertexDesc: a skinned layout with the position in the vertex buffer and room for the parents. */
	bool Knows(std::uint64_t a_vertexDesc);
	/** @brief The lengths of the edges Split splits, in the mesh's own space. */
	Edges Measure(const Mesh& a_mesh, std::span<const std::uint8_t> a_weights);
	/**
	 * @brief The mesh with every edge that has a weight at an end cut into a_split pieces, fewer when it would pass a_maxVertices. No weights
	 * split every edge. Nothing when no edge is split or a list names a vertex the mesh does not have.
	 */
	std::optional<Mesh> Split(const Mesh& a_mesh, std::span<const std::uint8_t> a_weights, std::uint32_t a_split, std::uint32_t a_maxVertices = 0x10000u);
}
