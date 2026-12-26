#include "SceneRenderer/Extensions/ShellLayers.h"

#include <algorithm>
#include <atomic>
#include <cmath>

namespace SceneRenderer::Extensions
{
	namespace
	{
		std::atomic<ShellLayerSource> source{ nullptr };
		std::atomic<ShellMaterialSource> materials{ nullptr };
	}

	std::uint32_t CulledShells(std::uint32_t a_cull, float a_distance, float a_pixelScale)
	{
		const float shells = static_cast<float>(ShellsOf(a_cull));
		const float fadeStart = static_cast<float>((a_cull >> 6) & 511u) * 16.0f;
		const float fadeEnd = static_cast<float>((a_cull >> 15) & 511u) * 16.0f;
		const float length = static_cast<float>(a_cull >> 24) / 8.0f;
		const float fade = std::clamp((fadeEnd - a_distance) / (std::max)(fadeEnd - fadeStart, 1.0f), 0.0f, 1.0f);
		if (fade <= 0.0f)
			return 0;
		const float faded = std::ceil(shells * fade);
		const float pixels = a_pixelScale > 0.0f ? std::ceil(length * a_pixelScale / (std::max)(a_distance, 1.0f)) + 1.0f : shells;
		return static_cast<std::uint32_t>(std::clamp((std::min)(faded, pixels), 1.0f, shells));
	}

	void SetShellLayerSource(ShellLayerSource a_source, ShellMaterialSource a_materials)
	{
		materials.store(a_materials, std::memory_order_release);
		source.store(a_source, std::memory_order_release);
	}

	ShellLayer ShellLayerOf(const RE::BSGeometry& a_geometry)
	{
		const auto ask = source.load(std::memory_order_acquire);
		return ask ? ask(a_geometry) : ShellLayer{};
	}

	Api::FurMaterial ShellMaterialOf(std::uint32_t a_row)
	{
		const auto ask = materials.load(std::memory_order_acquire);
		return ask ? ask(a_row) : Api::FurMaterial{};
	}
}
