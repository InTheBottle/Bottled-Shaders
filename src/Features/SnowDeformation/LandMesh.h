#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <vector>

#include "Features/DrawcallLimitFix.h"

/**
 * @brief The loaded land drawn with finer meshes where snow is deformed.
 *
 * The land has a vertex every 128 units. A cell of that grid is split up to 32 times a side, on the planes of the engine's own triangles, so
 * the undisplaced surface stays the same. The meshes are built on a worker and stand in for the engine's in the renderer only.
 */
namespace SnowDeformationLand
{
	/** @brief How often each 128 unit land cell is halved, wrapped by cell. */
	struct LandLevels
	{
		static constexpr std::int32_t kSize = 128;
		static constexpr float kCell = 128.0f;
		static constexpr std::uint8_t kMaxLevel = 5;

		std::array<std::uint8_t, kSize * kSize> levels{};

		static std::size_t IndexOf(std::int32_t a_x, std::int32_t a_y) { return static_cast<std::size_t>(a_y & (kSize - 1)) * kSize + static_cast<std::size_t>(a_x & (kSize - 1)); }
		std::uint8_t& At(std::int32_t a_x, std::int32_t a_y) { return levels[IndexOf(a_x, a_y)]; }
		std::uint8_t At(std::int32_t a_x, std::int32_t a_y) const { return levels[IndexOf(a_x, a_y)]; }
	};

	/** @brief A decal's mesh with every triangle split evenly, so it bends with the land under it. Nothing for a mesh that is fine already or has another layout. */
	std::optional<DrawcallLimitFix::GeometryMesh> RefineDecal(const RE::BSTriShape& a_decal);

	/** @brief Main thread. */
	class LandMesh
	{
	public:
		LandMesh() = default;
		~LandMesh();

		/** @brief Whether the meshes asked for last are in use. */
		bool Idle() const { return !building.load(std::memory_order_acquire); }
		/** @brief Puts finished meshes into use. */
		void Poll();
		/** @brief While Idle: asks for the meshes a_wanted needs. Lowers its farthest cells where a piece of land would have too many vertices. */
		void Update(LandLevels& a_wanted, float a_x, float a_y);
		/** @brief Gives every piece of land its own mesh back. */
		void Clear();
		std::uint32_t Pieces() const { return static_cast<std::uint32_t>(quads.size()); }
		std::uint64_t Triangles() const { return triangles; }

	private:
		static constexpr std::uint32_t kQuadCells = 16;
		static constexpr std::uint32_t kQuadVertices = 17;
		static constexpr std::uint32_t kRing = kQuadCells + 2;

		/** @brief A piece of land's cell levels with the cells around it. */
		using QuadLevels = std::array<std::uint8_t, kRing * kRing>;

		struct Source
		{
			RE::NiPointer<RE::BSTriShape> shape;  // holder: SnowDeformation.Land
			std::int32_t x = 0, y = 0;            // its first cell
			QuadLevels levels{};
			std::uint64_t vertexDesc = 0;
			std::vector<std::byte> vertices;
			std::vector<std::uint16_t> indices;
			std::optional<DrawcallLimitFix::GeometryMesh> mesh;
		};

		struct Quad
		{
			RE::NiPointer<RE::BSTriShape> shape;  // holder: SnowDeformation.Land
			QuadLevels levels{};
			std::uint32_t triangleCount = 0;
		};

		static std::optional<Source> Read(RE::BSTriShape* a_shape, std::int32_t a_x, std::int32_t a_y);
		static void Build(Source& a_source);
		void Release(std::uint64_t a_key);

		std::unordered_map<std::uint64_t, Quad> quads;
		std::uint64_t triangles = 0;
		std::vector<Source> job;       // the worker's while building
		std::vector<Source> finished;  // under lock
		std::mutex lock;
		std::atomic<bool> building{ false };
		std::jthread worker;
	};
}
