#pragma once

#include <cstdint>

/**
 * @brief Per-vertex offsets an integration adds to skinned objects, for passes that deform vertices outside the vertex stages.
 *
 * The rows are a frame row set laid out as SoftBody.hlsli's Row, and an object's shading row names its shape's. The draws read the same rows.
 */
namespace SceneRenderer::Extensions
{
	struct VertexOffsets
	{
		std::uint32_t rows = 0;   // the row set's descriptor this frame, 0 for an object without offsets
		std::uint64_t shape = 0;  // changes with the offsets
	};

	/** @brief Render thread, after the frame's shading fields were captured. */
	using VertexOffsetSource = VertexOffsets (*)(std::uint32_t a_slot);
	/** @brief Once, at install. */
	void SetVertexOffsetSource(VertexOffsetSource a_source);
	/** @brief Render thread. */
	VertexOffsets VertexOffsetsOf(std::uint32_t a_slot);
}
