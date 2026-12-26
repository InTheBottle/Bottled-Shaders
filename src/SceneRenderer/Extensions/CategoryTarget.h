#pragma once

#include <cstdint>

/**
 * @brief Whether the last main attachment also carries each pixel's object category, for a reader late in the frame.
 *
 * While it does, forward objects and the first-person view write it too, and decals leave it alone, so it names the object on screen.
 * Set once, before the features install.
 */
namespace SceneRenderer::Extensions
{
	inline constexpr std::uint32_t kCategoryAttachment = 7;
	// The first-person view's pixel builds put the category at attachment 2 under this define.
	inline constexpr const char* kFirstPersonCategoryDefine = "FIRST_PERSON_CATEGORIES";

	void SetCategoryTarget(bool a_on);
	bool CategoryTarget();
}
