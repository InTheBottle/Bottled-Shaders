#pragma once

#include "Menu/MenuShortcuts.h"

#include <vector>

/**
 * @brief The thin status bar at the bottom of the main menu window (Theme.ShowFooter).
 *
 * The left side shows what needs attention, each part only while it applies: feature issues, unsaved changes, shader
 * compile progress and failed shaders. The right side shows the GPU and the game runtime and version, ellipsized when
 * the left side needs the room, then the shortcut hints.
 */
namespace StatusBarRenderer
{
	/** @brief Height to reserve below the content for the bar. */
	float GetHeight();

	/**
	 * @brief Draws the bar at the cursor; call after the content, inside the main menu window, and only while
	 * Theme.ShowFooter is on.
	 * @param shortcuts The menu's shortcut table, for the Save hint.
	 */
	void Render(const std::vector<MenuShortcuts::Shortcut>& shortcuts);
}
