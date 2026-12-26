#include "Voxelizer.h"

#include "Features/LinearLighting.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <thread>

namespace InteriorVoxel
{
	namespace
	{
		using Voxel = std::array<int, 3>;

		constexpr int kBrickVoxels = 8;
		constexpr int kBlockVoxels = kBrickVoxels * BrickWindow::kBlockBricks;
		constexpr float kFrontSlope = 0.3f;  // normal share along an axis before that face counts
		constexpr float kBoxHalf = 0.5f + 1e-4f;

		Vector operator+(const Vector& a_a, const Vector& a_b) { return { a_a[0] + a_b[0], a_a[1] + a_b[1], a_a[2] + a_b[2] }; }
		Vector operator-(const Vector& a_a, const Vector& a_b) { return { a_a[0] - a_b[0], a_a[1] - a_b[1], a_a[2] - a_b[2] }; }
		Vector operator*(const Vector& a_a, float a_b) { return { a_a[0] * a_b, a_a[1] * a_b, a_a[2] * a_b }; }
		float Dot(const Vector& a_a, const Vector& a_b) { return a_a[0] * a_b[0] + a_a[1] * a_b[1] + a_a[2] * a_b[2]; }
		Vector Cross(const Vector& a_a, const Vector& a_b) { return { a_a[1] * a_b[2] - a_a[2] * a_b[1], a_a[2] * a_b[0] - a_a[0] * a_b[2], a_a[0] * a_b[1] - a_a[1] * a_b[0] }; }

		Vector Bytes(std::uint32_t a_word) { return { static_cast<float>(a_word & 255u), static_cast<float>((a_word >> 8) & 255u), static_cast<float>((a_word >> 16) & 255u) }; }

		/// A brick while triangles are drawn into it.
		struct Draft
		{
			std::array<std::uint32_t, kBrickCells> info{};
			std::array<std::uint32_t, kBrickCells> instance{};
			std::array<Vector, kBrickCells> tint{};
			std::array<std::uint32_t, kBrickCells> count{};
		};

		using Drafts = std::array<std::unique_ptr<Draft>, kBlockBricks>;

		/// Mirrors PackRadiance in Interior.hlsli.
		std::uint32_t Pack(const Vector& a_color)
		{
			Vector color;
			for (int a = 0; a < 3; ++a)
				color[a] = std::clamp(a_color[a], 0.0f, 65408.0f);
			const float peak = std::max({ color[0], color[1], color[2] });
			float exponent = std::max(-16.0f, std::floor(std::log2(std::max(peak, 1e-20f)))) + 1.0f;
			float scale = std::exp2(9.0f - exponent);
			if (std::nearbyint(peak * scale) >= 512.0f) {
				exponent += 1.0f;
				scale *= 0.5f;
			}
			const auto mantissa = [&](int a_axis) { return static_cast<std::uint32_t>(std::nearbyint(color[a_axis] * scale)); };
			return mantissa(0) | (mantissa(1) << 9) | (mantissa(2) << 18) | (static_cast<std::uint32_t>(exponent + 15.0f) << 27);
		}

		/// Mirrors TwoSided in Voxels.hlsli.
		std::uint32_t SidesOf(std::uint32_t a_info)
		{
			const std::uint32_t front = (a_info >> 8) & 63u;
			const bool two = (front & (front >> 1) & 0x15u) != 0 || std::popcount(front) == 2;
			return front == 0 ? 0u : (two ? 2u : 1u);
		}

		/// Triangle against a box of half size kBoxHalf at the origin, separating axis test (Akenine-Moller).
		bool Overlaps(const std::array<Vector, 3>& a_corners, const std::array<Vector, 3>& a_edges, const Vector& a_normal)
		{
			const auto separates = [&](const Vector& a_axis) {
				const float p0 = Dot(a_axis, a_corners[0]);
				const float p1 = Dot(a_axis, a_corners[1]);
				const float p2 = Dot(a_axis, a_corners[2]);
				const float r = kBoxHalf * (std::abs(a_axis[0]) + std::abs(a_axis[1]) + std::abs(a_axis[2]));
				return std::min({ p0, p1, p2 }) > r || std::max({ p0, p1, p2 }) < -r;
			};
			for (int a = 0; a < 3; ++a) {
				if (std::min({ a_corners[0][a], a_corners[1][a], a_corners[2][a] }) > kBoxHalf || std::max({ a_corners[0][a], a_corners[1][a], a_corners[2][a] }) < -kBoxHalf)
					return false;
			}
			if (separates(a_normal))
				return false;
			for (const auto& e : a_edges) {
				if (separates({ 0.0f, -e[2], e[1] }) || separates({ e[2], 0.0f, -e[0] }) || separates({ -e[1], e[0], 0.0f }))
					return false;
			}
			return true;
		}

		/// Draws triangles into the blocks of a box of voxels.
		class Drawer
		{
		public:
			Drawer(const Cell& a_cell, const Voxel& a_lo, const Voxel& a_hi, Working a_working) :
				cell(a_cell), lo(a_lo), hi(a_hi), working(a_working) {}

			void Draw(const Instance& a_instance, std::size_t a_first, std::size_t a_last)
			{
				const auto& mesh = *a_instance.mesh;
				for (std::size_t t = a_first; t < a_last; ++t) {
					const std::array<std::uint32_t, 3> index{ mesh.indices[t * 3], mesh.indices[t * 3 + 1], mesh.indices[t * 3 + 2] };
					if (std::ranges::max(index) < mesh.positions.size())
						Triangle(a_instance, mesh, index);
				}
			}

			ankerl::unordered_dense::map<std::size_t, Drafts> blocks;

		private:
			static Vector Rotate(const Instance& a_instance, const Vector& a_vector)
			{
				Vector out;
				for (int r = 0; r < 3; ++r)
					out[r] = a_instance.rows[r][0] * a_vector[0] + a_instance.rows[r][1] * a_vector[1] + a_instance.rows[r][2] * a_vector[2];
				return out;
			}

			void Triangle(const Instance& a_instance, const Mesh& a_mesh, const std::array<std::uint32_t, 3>& a_index)
			{
				// in voxels of the cell
				std::array<Vector, 3> q;
				for (int i = 0; i < 3; ++i) {
					const auto rotated = Rotate(a_instance, a_mesh.positions[a_index[i]]);
					for (int a = 0; a < 3; ++a)
						q[i][a] = (rotated[a] + a_instance.rows[a][3] - cell.corner[a]) / kVoxelSize;
				}
				const std::array<Vector, 3> edges{ q[1] - q[0], q[2] - q[1], q[0] - q[2] };
				Vector n = Cross(edges[0], q[2] - q[0]);
				const float area = std::sqrt(Dot(n, n));
				if (!(area > 1e-6f / (kVoxelSize * kVoxelSize)))
					return;
				n = n * (1.0f / area);
				Voxel first, last;
				for (int a = 0; a < 3; ++a) {
					const float lowest = std::min({ q[0][a], q[1][a], q[2][a] });
					const float highest = std::max({ q[0][a], q[1][a], q[2][a] });
					if (!(lowest < static_cast<float>(hi[a])) || !(highest >= static_cast<float>(lo[a])))
						return;
					first[a] = static_cast<int>(std::floor(std::max(lowest, static_cast<float>(lo[a]))));
					last[a] = std::min(static_cast<int>(std::floor(std::min(highest, static_cast<float>(hi[a])))), hi[a] - 1);
				}

				// faces the surface looks out of; the vertex normals settle the winding, two-sided or unknown counts both ways
				const bool bothSides = a_instance.twoSided || a_mesh.normals.empty();
				if (!bothSides) {
					Vector sum{};
					for (const auto i : a_index)
						sum = sum + Bytes(a_mesh.normals[i]) * (1.0f / 127.5f) - Vector{ 1.0f, 1.0f, 1.0f };
					if (Dot(n, Rotate(a_instance, sum)) < 0.0f)
						n = n * -1.0f;
				}
				std::uint32_t front = 0;
				for (int a = 0; a < 3; ++a) {
					front |= n[a] > kFrontSlope || (bothSides && n[a] < -kFrontSlope) ? 1u << (a * 2) : 0u;
					front |= n[a] < -kFrontSlope || (bothSides && n[a] > kFrontSlope) ? 1u << (a * 2 + 1) : 0u;
				}
				front <<= 8;

				// the lighting shader tints the diffuse by the vertex colour (Lighting.hlsl, vertexColor)
				Vector tint{ 1.0f, 1.0f, 1.0f };
				if (a_instance.tinted && !a_mesh.colors.empty()) {
					tint = (Bytes(a_mesh.colors[a_index[0]]) + Bytes(a_mesh.colors[a_index[1]]) + Bytes(a_mesh.colors[a_index[2]])) * (1.0f / (3.0f * 255.0f));
					if (working != Working::kGamma)
						LinearLighting::SRGBToWorking(tint.data(), working == Working::kLinearACEScg);
					for (float& channel : tint)
						channel = std::clamp(channel, 0.0f, 4.0f);
				}

				// the voxels it overlaps, in columns along the axis its normal runs closest to
				const Vector an{ std::abs(n[0]), std::abs(n[1]), std::abs(n[2]) };
				const int axis = an[0] >= an[1] && an[0] >= an[2] ? 0 : (an[1] >= an[2] ? 1 : 2);
				const int u = (axis + 1) % 3;
				const int w = (axis + 2) % 3;
				const float plane = Dot(n, q[0]);
				for (int iw = first[w]; iw <= last[w]; ++iw) {
					for (int iu = first[u]; iu <= last[u]; ++iu) {
						std::array<float, 4> corners;
						for (int c = 0; c < 4; ++c)
							corners[c] = (plane - n[u] * static_cast<float>(iu + (c & 1)) - n[w] * static_cast<float>(iw + (c >> 1))) / n[axis];
						const int from = static_cast<int>(std::max(std::floor(std::ranges::min(corners)), static_cast<float>(first[axis])));
						const int to = static_cast<int>(std::min(std::floor(std::ranges::max(corners)), static_cast<float>(last[axis])));
						Voxel voxel;
						voxel[u] = iu;
						voxel[w] = iw;
						for (int ia = from; ia <= to; ++ia) {
							voxel[axis] = ia;
							const Vector centre{ static_cast<float>(voxel[0]) + 0.5f, static_cast<float>(voxel[1]) + 0.5f, static_cast<float>(voxel[2]) + 0.5f };
							if (Overlaps({ q[0] - centre, q[1] - centre, q[2] - centre }, edges, n))
								Touch(voxel, front, tint, a_instance.surface + 1);
						}
					}
				}
			}

			void Touch(const Voxel& a_voxel, std::uint32_t a_front, const Vector& a_tint, std::uint32_t a_instance)
			{
				const auto block = cell.At(a_voxel[0] / kBlockVoxels, a_voxel[1] / kBlockVoxels, a_voxel[2] / kBlockVoxels);
				if (!drafts || block != current) {
					drafts = &blocks[block];
					current = block;
				}
				const auto at = [&](int a_shift) {
					return static_cast<std::uint32_t>(((a_voxel[0] >> a_shift) & 3) + 4 * (((a_voxel[1] >> a_shift) & 3) + 4 * ((a_voxel[2] >> a_shift) & 3)));
				};
				auto& brick = (*drafts)[at(3)];
				if (!brick)
					brick = std::make_unique<Draft>();
				const std::uint32_t index = at(1);
				brick->info[index] |= a_front | (1u << ((a_voxel[0] & 1) + 2 * ((a_voxel[1] & 1) + 2 * (a_voxel[2] & 1))));
				brick->instance[index] = std::max(brick->instance[index], a_instance);
				brick->tint[index] = brick->tint[index] + a_tint;
				++brick->count[index];
			}

			const Cell& cell;
			Voxel lo, hi;
			Working working;
			Drafts* drafts = nullptr;  // the block drawn into last
			std::size_t current = 0;
		};

		void Merge(Draft& a_into, const Draft& a_from)
		{
			for (std::uint32_t i = 0; i < kBrickCells; ++i) {
				a_into.info[i] |= a_from.info[i];
				a_into.instance[i] = std::max(a_into.instance[i], a_from.instance[i]);
				a_into.tint[i] = a_into.tint[i] + a_from.tint[i];
				a_into.count[i] += a_from.count[i];
			}
		}

		std::shared_ptr<const Block> Finish(const Drafts& a_drafts)
		{
			auto block = std::make_shared<Block>();
			for (std::uint32_t b = 0; b < kBlockBricks; ++b) {
				if (!a_drafts[b])
					continue;
				block->mask |= 1ull << b;
				const auto& draft = *a_drafts[b];
				auto& brick = block->bricks.emplace_back();
				brick.info = draft.info;
				brick.instance = draft.instance;
				for (std::uint32_t i = 0; i < kBrickCells; ++i) {
					brick.tint[i] = Pack(draft.count[i] ? draft.tint[i] * (1.0f / static_cast<float>(draft.count[i])) : Vector{ 1.0f, 1.0f, 1.0f });
					brick.sides += SidesOf(draft.info[i]);
				}
			}
			return block;
		}

		/// Makes the cell's blocks from a_lo up to a_hi.
		void Fill(Cell& a_cell, const std::vector<Instance>& a_instances, const BrickWindow::Blocks& a_lo, const BrickWindow::Blocks& a_hi, Working a_working)
		{
			constexpr std::size_t kPiece = 4096;  // triangles a thread takes at a time
			struct Piece
			{
				const Instance* instance;
				std::size_t first, last;
			};
			Voxel lo, hi;
			Vector worldLo, worldHi;
			for (int a = 0; a < 3; ++a) {
				lo[a] = a_lo[a] * kBlockVoxels;
				hi[a] = a_hi[a] * kBlockVoxels;
				worldLo[a] = a_cell.corner[a] + static_cast<float>(a_lo[a]) * kBlockSize;
				worldHi[a] = a_cell.corner[a] + static_cast<float>(a_hi[a]) * kBlockSize;
			}
			std::vector<Piece> pieces;
			for (const auto& instance : a_instances) {
				bool inside = true;
				for (int a = 0; a < 3; ++a)
					inside &= instance.lo[a] <= worldHi[a] && instance.hi[a] >= worldLo[a];
				const std::size_t triangles = inside ? instance.mesh->indices.size() / 3 : 0;
				for (std::size_t first = 0; first < triangles; first += kPiece)
					pieces.push_back({ &instance, first, std::min(first + kPiece, triangles) });
			}
			const auto threads = std::min<std::size_t>(std::clamp(std::thread::hardware_concurrency() / 4, 1u, 4u), std::max<std::size_t>(pieces.size() / 8, 1));
			std::vector<Drawer> drawers;
			drawers.reserve(threads);
			for (std::size_t i = 0; i < threads; ++i)
				drawers.emplace_back(a_cell, lo, hi, a_working);
			std::atomic<std::size_t> next = 0;
			const auto work = [&](Drawer& a_drawer) {
				for (std::size_t i = next++; i < pieces.size(); i = next++)
					a_drawer.Draw(*pieces[i].instance, pieces[i].first, pieces[i].last);
			};
			{
				std::vector<std::jthread> helpers;
				for (std::size_t i = 1; i < threads; ++i)
					helpers.emplace_back([&work, &drawer = drawers[i]] {
						SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
						work(drawer);
					});
				work(drawers[0]);
			}
			auto& blocks = drawers[0].blocks;
			for (std::size_t i = 1; i < threads; ++i) {
				for (auto& [at, from] : drawers[i].blocks) {
					auto& into = blocks[at];
					for (std::uint32_t b = 0; b < kBlockBricks; ++b) {
						if (into[b] && from[b])
							Merge(*into[b], *from[b]);
						else if (from[b])
							into[b] = std::move(from[b]);
					}
				}
			}
			for (int z = a_lo[2]; z < a_hi[2]; ++z) {
				for (int y = a_lo[1]; y < a_hi[1]; ++y) {
					for (int x = a_lo[0]; x < a_hi[0]; ++x) {
						const auto at = a_cell.At(x, y, z);
						const auto found = blocks.find(at);
						a_cell.grid[at] = found == blocks.end() ? nullptr : Finish(found->second);
						const std::uint64_t mask = a_cell.grid[at] ? a_cell.grid[at]->mask : 0;
						a_cell.bits[at * 2] = static_cast<std::uint32_t>(mask);
						a_cell.bits[at * 2 + 1] = static_cast<std::uint32_t>(mask >> 32);
					}
				}
			}
		}
	}

	std::shared_ptr<const Cell> Build(const std::vector<Instance>& a_instances, const Vector& a_around, Working a_working, std::uint64_t a_serial)
	{
		if (a_instances.empty())
			return nullptr;
		constexpr int kLongest = BrickWindow::kMaxCellBlocks * BrickWindow::kBlockBricks;
		auto cell = std::make_shared<Cell>();
		Vector lo = a_instances.front().lo;
		Vector hi = a_instances.front().hi;
		for (const auto& instance : a_instances) {
			for (int a = 0; a < 3; ++a) {
				lo[a] = std::min(lo[a], instance.lo[a]);
				hi[a] = std::max(hi[a], instance.hi[a]);
			}
			cell->rows = std::max(cell->rows, instance.surface + 1);
			cell->triangles += static_cast<std::uint32_t>(instance.mesh->indices.size() / 3);
		}
		cell->meshes = static_cast<std::uint32_t>(a_instances.size());
		cell->around = a_around;
		cell->serial = a_serial;
		for (int a = 0; a < 3; ++a) {
			const int first = static_cast<int>(std::floor(lo[a] / kBrickSize));
			const int count = std::max(static_cast<int>(std::floor(hi[a] / kBrickSize)) - first + 1, 1);
			const int span = std::min(count, kLongest);
			const int around = static_cast<int>(std::floor(a_around[a] / kBrickSize)) - span / 2;
			cell->whole &= span == count;
			cell->corner[a] = static_cast<float>(std::clamp(around, first, first + count - span)) * kBrickSize;
			cell->blocks[a] = (span + BrickWindow::kBlockBricks - 1) / BrickWindow::kBlockBricks;
		}
		const auto blocks = static_cast<std::size_t>(cell->blocks[0]) * cell->blocks[1] * cell->blocks[2];
		cell->grid.resize(blocks);
		cell->bits.resize(blocks * 2);
		Fill(*cell, a_instances, { 0, 0, 0 }, cell->blocks, a_working);
		return std::ranges::any_of(cell->bits, [](std::uint32_t a_word) { return a_word != 0; }) ? cell : nullptr;
	}

	std::shared_ptr<const Cell> Rebuild(const Cell& a_cell, const std::vector<Instance>& a_instances, const Vector& a_lo, const Vector& a_hi, Working a_working)
	{
		auto cell = std::make_shared<Cell>(a_cell);
		for (const auto& instance : a_instances)
			cell->rows = std::max(cell->rows, instance.surface + 1);
		BrickWindow::Blocks lo, hi;
		for (int a = 0; a < 3; ++a) {
			lo[a] = std::clamp(static_cast<int>(std::floor((a_lo[a] - cell->corner[a]) / kBlockSize)), 0, cell->blocks[a]);
			hi[a] = std::clamp(static_cast<int>(std::floor((a_hi[a] - cell->corner[a]) / kBlockSize)) + 1, lo[a], cell->blocks[a]);
		}
		if (lo[0] < hi[0] && lo[1] < hi[1] && lo[2] < hi[2])
			Fill(*cell, a_instances, lo, hi, a_working);
		return cell;
	}
}
