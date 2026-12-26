#include "SceneRenderer/Extensions/CategoryTarget.h"

#include <atomic>

namespace SceneRenderer::Extensions
{
	namespace
	{
		std::atomic<bool> categories{ false };
	}

	void SetCategoryTarget(bool a_on)
	{
		categories.store(a_on, std::memory_order_release);
	}

	bool CategoryTarget()
	{
		return categories.load(std::memory_order_acquire);
	}
}
