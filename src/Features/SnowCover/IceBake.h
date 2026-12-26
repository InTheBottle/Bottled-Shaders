#pragma once

#include <DirectXPackedVector.h>
#include <DirectXTex.h>

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

/** @brief Ice Cover's detail tile, baked once from the game's lake ice art. */
namespace IceBake
{
	inline constexpr uint32_t SIZE = 1024;
	inline constexpr uint32_t SLICES = 4;
	inline constexpr DXGI_FORMAT FORMAT = DXGI_FORMAT_R16G16B16A16_FLOAT;

	enum class Material : uint32_t
	{
		PBR,
		Complex,
		Vanilla
	};

	/** @brief The art's DDS files: crack strokes, ice colour, ice normal and the material map. */
	struct Source
	{
		std::array<std::vector<uint8_t>, SLICES> files;
		Material material = Material::Vanilla;
	};

	/** @brief What the CPU keeps of the tile: slices 0 and 1 at full size. */
	struct Tile
	{
		// x and y to the shard's centre in units, z distance to its edge, w its random
		std::vector<DirectX::PackedVector::XMHALF4> shards;
		// y the shore noise
		std::vector<DirectX::PackedVector::XMHALF4> noise;
	};

	/**
	 * @brief Slice 0 shards cut along the crack art, slice 1 ice normal in xz, shore noise in y and ao in w, slice 2 ice albedo and
	 * roughness, slice 3 distance to the crack centre lines, their strength and the way to them. Any thread. Null when the art cannot be read.
	 */
	std::shared_ptr<const Tile> Bake(const Source& a_source, DirectX::ScratchImage& a_detail);
}
