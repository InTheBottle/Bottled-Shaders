#pragma once

#include "SceneRenderer/Api/FurMaterial.h"

#include <cstdint>

/**
 * @brief Geometries drawn once more as a stack of shells, such as fur.
 *
 * A shelled geometry gets a pass layer of its own property and mesh, drawn once per shell after the opaque pass. Each draw's sequence
 * names its row and shell (package/Shaders/SceneRenderer/ShellCull.hlsli). SceneCapture asks at every capture of a geometry, so a change needs a
 * new capture of it (Scene::PushGeometryUpdate, kLayer).
 */
namespace SceneRenderer::Extensions
{
	inline constexpr std::uint32_t kMaxShells = 32;

	struct ShellLayer
	{
		std::uint32_t row = 0;   // the source's own row for the shaders, 16 bits
		std::uint32_t cull = 0;  // PackShellCull, 0 for no shells
		explicit operator bool() const { return cull != 0; }
		bool operator==(const ShellLayer&) const = default;
	};

	/** @brief The distances and the length are in world units. */
	inline constexpr std::uint32_t PackShellCull(std::uint32_t a_shells, float a_fadeStart, float a_fadeEnd, float a_length)
	{
		const auto field = [](float a_value, std::uint32_t a_max) { return a_value <= 0.0f ? 0u : a_value >= static_cast<float>(a_max) ? a_max : static_cast<std::uint32_t>(a_value); };
		return (a_shells < kMaxShells ? a_shells : kMaxShells) | (field(a_fadeStart / 16.0f, 511) << 6) | (field(a_fadeEnd / 16.0f + 1.0f, 511) << 15) |
		       (field(a_length * 8.0f + 1.0f, 255) << 24);
	}
	inline constexpr std::uint32_t ShellsOf(std::uint32_t a_cull) { return a_cull & 63u; }
	/** @brief The shells worth drawing at a_distance from the bound. Mirrors ShellCull.hlsli's CulledShells. */
	std::uint32_t CulledShells(std::uint32_t a_cull, float a_distance, float a_pixelScale);
	/** @brief A shell's word in its sequence's pad. Shell 0 is the outermost. */
	inline constexpr std::uint32_t PackShell(std::uint32_t a_row, std::uint32_t a_shell) { return (a_row << 16) | (1u << 15) | a_shell; }

	/** @brief Any thread, during a capture of a_geometry, whose property and skin hold still for the call. */
	using ShellLayerSource = ShellLayer (*)(const RE::BSGeometry& a_geometry);
	/** @brief Any thread. What a_row's shells are drawn with, without textures for a row no geometry wears. */
	using ShellMaterialSource = Api::FurMaterial (*)(std::uint32_t a_row);
	/** @brief Once, at install. */
	void SetShellLayerSource(ShellLayerSource a_source, ShellMaterialSource a_materials);
	/** @brief Any thread. */
	ShellLayer ShellLayerOf(const RE::BSGeometry& a_geometry);
	/** @brief Any thread. */
	Api::FurMaterial ShellMaterialOf(std::uint32_t a_row);
}
