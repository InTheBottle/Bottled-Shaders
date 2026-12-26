#include "SceneRenderer/Extensions/VertexOffsets.h"

#include <atomic>

namespace SceneRenderer::Extensions
{
	namespace
	{
		std::atomic<VertexOffsetSource> offsets{ nullptr };
	}

	void SetVertexOffsetSource(VertexOffsetSource a_source)
	{
		offsets.store(a_source, std::memory_order_release);
	}

	VertexOffsets VertexOffsetsOf(std::uint32_t a_slot)
	{
		const auto ask = offsets.load(std::memory_order_acquire);
		return ask ? ask(a_slot) : VertexOffsets{};
	}
}
