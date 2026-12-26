#pragma once

#include "Features/RadianceCascades/BrickWindow.h"

#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <vector>

/// An interior's static triangles as sparse bricks of voxels. Pure cpu work on its own copies, so any thread may run it.
namespace InteriorVoxel
{
	inline constexpr float kVoxelSize = 16.0f;
	inline constexpr float kBrickSize = kVoxelSize * 8;
	inline constexpr float kBlockSize = kBrickSize * BrickWindow::kBlockBricks;
	inline constexpr std::uint32_t kBrickCells = 64;
	inline constexpr std::uint32_t kBlockBricks = BrickWindow::kBlockBricks * BrickWindow::kBlockBricks * BrickWindow::kBlockBricks;

	using Vector = std::array<float, 3>;

	/// A mesh's vertices and triangles; normals and colours are bytes, empty where it has none.
	struct Mesh
	{
		std::vector<Vector> positions;
		std::vector<std::uint32_t> normals;
		std::vector<std::uint32_t> colors;
		std::vector<std::uint16_t> indices;
	};

	/// A placed mesh.
	struct Instance
	{
		std::array<std::array<float, 4>, 3> rows{};  // world = rows * (local, 1)
		std::shared_ptr<const Mesh> mesh;
		Vector lo{};  // its bound's box
		Vector hi{};
		bool twoSided = false;
		bool tinted = false;        // by its vertex colours
		std::uint32_t surface = 0;  // row in the tables the cells name it by
	};

	/// Which space vertex colours are lit in.
	enum class Working : std::uint8_t
	{
		kGamma,
		kLinear,
		kLinearACEScg
	};

	/// Per cell: Voxels.hlsli's CellInfo, instance + 1, and the mean vertex colour as RGB9E5.
	struct Brick
	{
		std::array<std::uint32_t, kBrickCells> info{};
		std::array<std::uint32_t, kBrickCells> instance{};
		std::array<std::uint32_t, kBrickCells> tint{};
		std::uint32_t sides = 0;  // surface sides in it
		bool operator==(const Brick&) const = default;
	};

	/// 4^3 bricks, those with a surface in the order of the mask's bits.
	struct Block
	{
		std::uint64_t mask = 0;
		std::vector<Brick> bricks;

		const Brick* Find(std::uint32_t a_bit) const
		{
			const std::uint64_t bit = 1ull << a_bit;
			return (mask & bit) != 0 ? &bricks[static_cast<std::size_t>(std::popcount(mask & (bit - 1)))] : nullptr;
		}
	};

	/// The voxels of a cell, or in one too long for that of the part round a point.
	struct Cell
	{
		std::uint64_t serial = 0;  // of the scene it is made from
		Vector corner{};
		BrickWindow::Blocks blocks{};
		std::vector<std::shared_ptr<const Block>> grid;  // null for a block without a surface
		std::vector<std::uint32_t> bits;                 // the blocks' masks, two words each
		bool whole = true;
		Vector around{};
		std::uint32_t rows = 0;  // the surface rows its cells name
		std::uint32_t meshes = 0;
		std::uint32_t triangles = 0;

		std::size_t At(int a_x, int a_y, int a_z) const { return static_cast<std::size_t>(a_x) + static_cast<std::size_t>(blocks[0]) * (static_cast<std::size_t>(a_y) + static_cast<std::size_t>(blocks[1]) * static_cast<std::size_t>(a_z)); }
	};

	/** @brief Voxelises the instances, on a few threads of its own. Null when they leave no surface. */
	std::shared_ptr<const Cell> Build(const std::vector<Instance>& a_instances, const Vector& a_around, Working a_working, std::uint64_t a_serial);

	/** @brief a_cell with the blocks a box touches made again from the instances. */
	std::shared_ptr<const Cell> Rebuild(const Cell& a_cell, const std::vector<Instance>& a_instances, const Vector& a_lo, const Vector& a_hi, Working a_working);
}
