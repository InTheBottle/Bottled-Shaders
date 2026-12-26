#pragma once

#include <memory>
#include <vector>

#include "CSVertexDeformationAPI.h"

namespace SoftBodyProviders
{
	using VertexRecords = std::vector<CSVertexDeformationVertex>;
	using ContactRecords = std::vector<CSVertexDeformationContact>;

	/** @brief A shape's surface records, the same object while its geometry generation lasts. */
	struct Surfaces
	{
		std::vector<CSVertexDeformationSurface> records;
		std::shared_ptr<const std::vector<uint8_t>> curves;  // the weights alone, null when all are zero
	};

	struct Shape
	{
		const void* geometry = nullptr;
		const void* vertexBuffer = nullptr;
		uint32_t generation = 0;
		uint32_t vertexCount = 0;
		bool rest = false;
		// Shapes of one publication given the same records, such as layers drawn over a body, share one copy.
		std::shared_ptr<const VertexRecords> vertices;
		std::shared_ptr<const ContactRecords> contacts;
		std::shared_ptr<const Surfaces> surfaces;
	};

	struct Publication
	{
		uint64_t provider = 0;
		uint64_t serial = 0;
		std::vector<Shape> shapes;
	};

	// These are called by the renderer in order on its render thread.
	void SetReady(bool a_ready);
	void RunCallbacks(uint64_t a_renderFrame);
	std::vector<std::shared_ptr<const Publication>> Snapshot();
}
