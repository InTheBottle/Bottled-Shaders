#include "Features/SnowDeformation/LandMesh.h"

#include "Globals.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

#include <DirectXPackedVector.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <span>
#include <unordered_set>

namespace SnowDeformationLand
{
	namespace
	{
		// TESObjectLAND::CreateQuadGeometry's vertex: a position, the tangent's x, a half UV, and bytes up to the end.
		constexpr std::size_t kStride = 0x28;
		constexpr std::size_t kUv = 0x10;
		constexpr std::size_t kBytes = 0x14;
		constexpr std::uint32_t kMaxVertices = std::numeric_limits<std::uint16_t>::max();
		constexpr float kDecalSpacing = 8.0f;
		constexpr std::uint32_t kMaxDecalSplit = 16;
		constexpr std::uint32_t kMaxDecalVertices = 8192;

		struct Vertex
		{
			std::array<float, 4> position{};
			std::array<float, 2> uv{};
			std::array<float, kStride - kBytes> bytes{};
		};

		Vertex Decode(const std::byte* a_vertex, std::size_t a_stride = kStride)
		{
			Vertex vertex;
			std::memcpy(vertex.position.data(), a_vertex, sizeof(vertex.position));
			std::array<DirectX::PackedVector::HALF, 2> uv{};
			std::memcpy(uv.data(), a_vertex + kUv, sizeof(uv));
			for (std::size_t i = 0; i < uv.size(); ++i)
				vertex.uv[i] = DirectX::PackedVector::XMConvertHalfToFloat(uv[i]);
			for (std::size_t i = 0; i < a_stride - kBytes; ++i)
				vertex.bytes[i] = static_cast<float>(std::to_integer<std::uint8_t>(a_vertex[kBytes + i]));
			return vertex;
		}

		void Encode(const Vertex& a_vertex, std::byte* a_out, std::size_t a_stride = kStride)
		{
			std::memcpy(a_out, a_vertex.position.data(), sizeof(a_vertex.position));
			const std::array uv{ DirectX::PackedVector::XMConvertFloatToHalf(a_vertex.uv[0]), DirectX::PackedVector::XMConvertFloatToHalf(a_vertex.uv[1]) };
			std::memcpy(a_out + kUv, uv.data(), sizeof(uv));
			for (std::size_t i = 0; i < a_stride - kBytes; ++i)
				a_out[kBytes + i] = static_cast<std::byte>(std::clamp(std::lround(a_vertex.bytes[i]), 0l, 255l));
		}

		Vertex Along(const Vertex& a_from, const Vertex& a_to, float a_t)
		{
			Vertex vertex;
			const auto blend = [a_t]<std::size_t N>(const std::array<float, N>& a_a, const std::array<float, N>& a_b, std::array<float, N>& a_out) {
				for (std::size_t i = 0; i < N; ++i)
					a_out[i] = a_a[i] + (a_b[i] - a_a[i]) * a_t;
			};
			blend(a_from.position, a_to.position, vertex.position);
			blend(a_from.uv, a_to.uv, vertex.uv);
			blend(a_from.bytes, a_to.bytes, vertex.bytes);
			return vertex;
		}

		/** @brief a_base moved by a_s along the edge a_s0 to a_s1 and by a_t along a_t0 to a_t1. */
		Vertex Moved(const Vertex& a_base, const Vertex& a_s0, const Vertex& a_s1, float a_s, const Vertex& a_t0, const Vertex& a_t1, float a_t)
		{
			Vertex vertex;
			const auto move = [&]<std::size_t N>(std::array<float, N> Vertex::* a_field) {
				for (std::size_t i = 0; i < N; ++i)
					(vertex.*a_field)[i] = (a_base.*a_field)[i] + ((a_s1.*a_field)[i] - (a_s0.*a_field)[i]) * a_s + ((a_t1.*a_field)[i] - (a_t0.*a_field)[i]) * a_t;
			};
			move(&Vertex::position);
			move(&Vertex::uv);
			move(&Vertex::bytes);
			return vertex;
		}

		constexpr std::uint32_t Side(std::uint8_t a_level) { return 1u << a_level; }

		constexpr std::uint32_t VerticesOf(std::uint8_t a_level) { return (Side(a_level) + 1) * (Side(a_level) + 1); }

		std::uint64_t KeyOf(std::int32_t a_x, std::int32_t a_y) { return static_cast<std::uint64_t>(static_cast<std::uint32_t>(a_y)) << 32 | static_cast<std::uint32_t>(a_x); }

		winrt::com_ptr<ID3D11Buffer> MakeBuffer(std::span<const std::byte> a_contents, UINT a_bind, const char* a_name)
		{
			const D3D11_BUFFER_DESC desc{ static_cast<UINT>(a_contents.size()), D3D11_USAGE_IMMUTABLE, a_bind, 0, 0, 0 };
			const D3D11_SUBRESOURCE_DATA data{ a_contents.data(), 0, 0 };
			winrt::com_ptr<ID3D11Buffer> buffer;
			if (FAILED(globals::d3d::device->CreateBuffer(&desc, &data, buffer.put())))
				return nullptr;
			Util::SetResourceName(buffer.get(), a_name);
			return buffer;
		}
	}

	std::optional<DrawcallLimitFix::GeometryMesh> RefineDecal(const RE::BSTriShape& a_decal)
	{
		using Attribute = RE::BSGraphics::Vertex::Attribute;
		const auto* mesh = a_decal.GetGeometryRuntimeData().rendererData;
		const auto& counts = a_decal.GetTrishapeRuntimeData();
		if (!mesh || !mesh->rawVertexData || !mesh->rawIndexData || !counts.vertexCount || !counts.triangleCount)
			return std::nullopt;
		auto desc = mesh->vertexDesc;
		const std::size_t stride = desc.GetSize();
		if (stride <= kBytes || stride > kStride || desc.GetAttributeOffset(Attribute::VA_TEXCOORD0) != kUv || desc.GetAttributeOffset(Attribute::VA_NORMAL) != kBytes ||
			desc.HasFlag(RE::BSGraphics::Vertex::VF_UV_2) || desc.HasFlag(RE::BSGraphics::Vertex::VF_SKINNED))
			return std::nullopt;
		const auto* raw = reinterpret_cast<const std::byte*>(mesh->rawVertexData);
		const std::span<const std::uint16_t> from(reinterpret_cast<const std::uint16_t*>(mesh->rawIndexData), counts.triangleCount * 3u);

		std::vector<Vertex> corners(counts.vertexCount);
		for (std::size_t i = 0; i < corners.size(); ++i)
			corners[i] = Decode(raw + i * stride, stride);
		float longest = 0.0f;
		for (std::size_t t = 0; t < from.size(); t += 3) {
			for (std::size_t i = 0; i < 3; ++i) {
				if (from[t + i] >= corners.size())
					return std::nullopt;
				const auto& a = corners[from[t + i]].position;
				const auto& b = corners[from[t + (i + 1) % 3] < corners.size() ? from[t + (i + 1) % 3] : 0].position;
				longest = (std::max)(longest, std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]));
			}
		}
		// One split for the whole decal, so its triangles share the points of the edges between them.
		auto split = static_cast<std::uint32_t>(std::clamp(std::ceil(longest * a_decal.world.scale / kDecalSpacing), 1.0f, static_cast<float>(kMaxDecalSplit)));
		const auto verticesOf = [&](std::uint32_t a_split) { return counts.triangleCount * (a_split + 1) * (a_split + 2) / 2; };
		while (split > 1 && verticesOf(split) > kMaxDecalVertices)
			--split;
		if (split == 1)
			return std::nullopt;

		const std::uint32_t vertexCount = verticesOf(split);
		std::vector<std::byte> vertices(static_cast<std::size_t>(vertexCount) * stride);
		std::vector<std::uint16_t> indices;
		indices.reserve(static_cast<std::size_t>(from.size()) * split * split);
		std::uint32_t next = 0;
		for (std::size_t t = 0; t < from.size(); t += 3) {
			const Vertex &a = corners[from[t]], &b = corners[from[t + 1]], &c = corners[from[t + 2]];
			const std::uint32_t first = next;
			for (std::uint32_t row = 0; row <= split; ++row) {
				const float down = static_cast<float>(row) / static_cast<float>(split);
				const Vertex left = Along(a, b, down), right = Along(a, c, down);
				for (std::uint32_t i = 0; i <= row; ++i, ++next)
					Encode(row ? Along(left, right, static_cast<float>(i) / static_cast<float>(row)) : a, vertices.data() + next * stride, stride);
			}
			const auto point = [&](std::uint32_t a_row, std::uint32_t a_i) { return static_cast<std::uint16_t>(first + a_row * (a_row + 1) / 2 + a_i); };
			for (std::uint32_t row = 0; row < split; ++row) {
				for (std::uint32_t i = 0; i <= row; ++i) {
					indices.insert(indices.end(), { point(row, i), point(row + 1, i), point(row + 1, i + 1) });
					if (i < row)
						indices.insert(indices.end(), { point(row, i), point(row + 1, i + 1), point(row, i + 1) });
				}
			}
		}

		DrawcallLimitFix::GeometryMesh made{
			.vertices = MakeBuffer(vertices, D3D11_BIND_VERTEX_BUFFER, "SnowDeformation::DecalVertices"),
			.indices = MakeBuffer(std::as_bytes(std::span(indices)), D3D11_BIND_INDEX_BUFFER, "SnowDeformation::DecalIndices"),
			.vertexDesc = std::bit_cast<std::uint64_t>(mesh->vertexDesc),
			.vertexCount = vertexCount,
			.triangleCount = static_cast<std::uint32_t>(indices.size() / 3)
		};
		if (!made.vertices || !made.indices)
			return std::nullopt;
		return made;
	}

	LandMesh::~LandMesh()
	{
		if (worker.joinable())
			worker.join();
	}

	std::optional<LandMesh::Source> LandMesh::Read(RE::BSTriShape* a_shape, std::int32_t a_x, std::int32_t a_y)
	{
		constexpr std::uint32_t vertexCount = kQuadVertices * kQuadVertices;
		constexpr std::uint32_t triangleCount = kQuadCells * kQuadCells * 2;
		const auto* mesh = a_shape->GetGeometryRuntimeData().rendererData;
		const auto& counts = a_shape->GetTrishapeRuntimeData();
		if (!mesh || !mesh->rawVertexData || !mesh->rawIndexData || counts.vertexCount != vertexCount || counts.triangleCount != triangleCount)
			return std::nullopt;
		auto desc = mesh->vertexDesc;
		using Attribute = RE::BSGraphics::Vertex::Attribute;
		if (desc.GetSize() != kStride || desc.GetAttributeOffset(Attribute::VA_TEXCOORD0) != kUv || desc.GetAttributeOffset(Attribute::VA_NORMAL) != kBytes)
			return std::nullopt;
		Source source;
		source.shape.reset(a_shape);
		source.x = a_x;
		source.y = a_y;
		source.vertexDesc = std::bit_cast<std::uint64_t>(mesh->vertexDesc);
		const auto* vertices = reinterpret_cast<const std::byte*>(mesh->rawVertexData);
		source.vertices.assign(vertices, vertices + vertexCount * kStride);
		const auto* indices = reinterpret_cast<const std::uint16_t*>(mesh->rawIndexData);
		source.indices.assign(indices, indices + triangleCount * 3);
		return source;
	}

	void LandMesh::Build(Source& a_source)
	{
		const auto level = [&](std::int32_t a_x, std::int32_t a_y) { return a_source.levels[static_cast<std::size_t>(a_y + 1) * kRing + static_cast<std::size_t>(a_x + 1)]; };

		// Which diagonal each cell's two triangles share, and the winding, as the engine's index list has them.
		std::array<bool, kQuadCells * kQuadCells> rising{};
		float winding = 0.0f;
		for (std::size_t t = 0; t + 2 < a_source.indices.size(); t += 3) {
			std::array<std::uint32_t, 3> x{}, y{};
			for (std::size_t i = 0; i < 3; ++i) {
				if (a_source.indices[t + i] >= kQuadVertices * kQuadVertices)
					return;
				x[i] = a_source.indices[t + i] % kQuadVertices;
				y[i] = a_source.indices[t + i] / kQuadVertices;
			}
			const std::uint32_t cellX = std::ranges::min(x), cellY = std::ranges::min(y);
			if (std::ranges::max(x) != cellX + 1 || std::ranges::max(y) != cellY + 1)
				return;
			bool low = false, high = false;
			for (std::size_t i = 0; i < 3; ++i) {
				low |= x[i] == cellX && y[i] == cellY;
				high |= x[i] == cellX + 1 && y[i] == cellY + 1;
			}
			rising[cellY * kQuadCells + cellX] = low && high;
			if (winding == 0.0f)
				winding = (static_cast<float>(x[1]) - static_cast<float>(x[0])) * (static_cast<float>(y[2]) - static_cast<float>(y[0])) -
				          (static_cast<float>(x[2]) - static_cast<float>(x[0])) * (static_cast<float>(y[1]) - static_cast<float>(y[0]));
		}

		std::array<Vertex, kQuadVertices * kQuadVertices> land;
		for (std::size_t i = 0; i < land.size(); ++i)
			land[i] = Decode(a_source.vertices.data() + i * kStride);

		std::uint32_t vertexCount = 0;
		for (std::uint32_t y = 0; y < kQuadCells; ++y)
			for (std::uint32_t x = 0; x < kQuadCells; ++x)
				vertexCount += VerticesOf(level(x, y));
		if (vertexCount > kMaxVertices)
			return;
		std::vector<std::byte> vertices(static_cast<std::size_t>(vertexCount) * kStride);
		std::vector<std::uint16_t> indices;

		std::uint32_t first = 0;
		for (std::uint32_t y = 0; y < kQuadCells; ++y) {
			for (std::uint32_t x = 0; x < kQuadCells; ++x) {
				const std::uint8_t own = level(x, y);
				const std::uint32_t side = Side(own);
				const Vertex& v00 = land[y * kQuadVertices + x];
				const Vertex& v10 = land[y * kQuadVertices + x + 1];
				const Vertex& v01 = land[(y + 1) * kQuadVertices + x];
				const Vertex& v11 = land[(y + 1) * kQuadVertices + x + 1];
				const bool rises = rising[y * kQuadCells + x];
				for (std::uint32_t j = 0; j <= side; ++j) {
					for (std::uint32_t i = 0; i <= side; ++i) {
						const float s = static_cast<float>(i) / static_cast<float>(side);
						const float t = static_cast<float>(j) / static_cast<float>(side);
						// The border goes along the land's own edges, so the cell on the other side has the same points.
						Vertex vertex;
						if (j == 0)
							vertex = i == side ? v10 : Along(v00, v10, s);
						else if (j == side)
							vertex = i == side ? v11 : Along(v01, v11, s);
						else if (i == 0)
							vertex = Along(v00, v01, t);
						else if (i == side)
							vertex = Along(v10, v11, t);
						else if (rises)
							vertex = s >= t ? Moved(v00, v00, v10, s, v10, v11, t) : Moved(v00, v01, v11, s, v00, v01, t);
						else
							vertex = s + t <= 1.0f ? Moved(v00, v00, v10, s, v00, v01, t) : Moved(v11, v11, v01, 1.0f - s, v11, v10, 1.0f - t);
						Encode(vertex, vertices.data() + static_cast<std::size_t>(first + j * (side + 1) + i) * kStride);
					}
				}

				// A coarser neighbour has fewer points on the shared edge, so this side leaves out the ones between them.
				const auto step = [&](std::int32_t a_x, std::int32_t a_y) {
					const std::uint8_t other = level(a_x, a_y);
					return other < own ? Side(static_cast<std::uint8_t>(own - other)) : 1u;
				};
				const auto cellX = static_cast<std::int32_t>(x), cellY = static_cast<std::int32_t>(y);
				const std::uint32_t west = step(cellX - 1, cellY), east = step(cellX + 1, cellY), south = step(cellX, cellY - 1), north = step(cellX, cellY + 1);
				const auto point = [&](std::uint32_t a_i, std::uint32_t a_j) {
					if (a_i == 0)
						a_j -= a_j % west;
					else if (a_i == side)
						a_j -= a_j % east;
					if (a_j == 0)
						a_i -= a_i % south;
					else if (a_j == side)
						a_i -= a_i % north;
					return static_cast<std::uint16_t>(first + a_j * (side + 1) + a_i);
				};
				const auto triangle = [&](std::uint16_t a_a, std::uint16_t a_b, std::uint16_t a_c) {
					if (a_a == a_b || a_b == a_c || a_a == a_c)
						return;
					indices.insert(indices.end(), { a_a, winding > 0.0f ? a_b : a_c, winding > 0.0f ? a_c : a_b });
				};
				for (std::uint32_t j = 0; j < side; ++j) {
					for (std::uint32_t i = 0; i < side; ++i) {
						const auto p00 = point(i, j), p10 = point(i + 1, j), p01 = point(i, j + 1), p11 = point(i + 1, j + 1);
						if (rises) {
							triangle(p00, p10, p11);
							triangle(p00, p11, p01);
						} else {
							triangle(p00, p10, p01);
							triangle(p10, p11, p01);
						}
					}
				}
				first += (side + 1) * (side + 1);
			}
		}

		DrawcallLimitFix::GeometryMesh mesh{
			.vertices = MakeBuffer(vertices, D3D11_BIND_VERTEX_BUFFER, "SnowDeformation::LandVertices"),
			.indices = MakeBuffer(std::as_bytes(std::span(indices)), D3D11_BIND_INDEX_BUFFER, "SnowDeformation::LandIndices"),
			.vertexDesc = a_source.vertexDesc,
			.vertexCount = vertexCount,
			.triangleCount = static_cast<std::uint32_t>(indices.size() / 3)
		};
		if (mesh.vertices && mesh.indices)
			a_source.mesh = std::move(mesh);
	}

	void LandMesh::Poll()
	{
		if (!Idle())
			return;
		if (worker.joinable())
			worker.join();
		std::vector<Source> made;
		{
			const std::scoped_lock guard(lock);
			made.swap(finished);
		}
		for (auto& source : made) {
			const auto key = KeyOf(source.x, source.y);
			const auto found = quads.find(key);
			if (found != quads.end() && found->second.shape != source.shape)
				Release(key);
			// The land may have unloaded during the build. Without a mesh, the build failed and is not tried again for these levels.
			if (!source.shape->parent)  // lifetime-ok: compared, not followed
				continue;
			auto& quad = quads[key];
			triangles -= quad.triangleCount;
			quad.triangleCount = source.mesh ? source.mesh->triangleCount : 0;
			triangles += quad.triangleCount;
			quad.shape = source.shape;
			quad.levels = source.levels;
			DrawcallLimitFix::SetGeometryMesh(*source.shape, source.mesh ? &*source.mesh : nullptr);
		}
	}

	void LandMesh::Release(std::uint64_t a_key)
	{
		const auto found = quads.find(a_key);
		if (found == quads.end())
			return;
		auto& quad = found->second;
		DrawcallLimitFix::SetGeometryMesh(*quad.shape, nullptr);
		triangles -= quad.triangleCount;
		quads.erase(found);
	}

	void LandMesh::Clear()
	{
		if (worker.joinable())
			worker.join();
		{
			const std::scoped_lock guard(lock);
			finished.clear();
		}
		while (!quads.empty())
			Release(quads.begin()->first);
	}

	void LandMesh::Update(LandLevels& a_wanted, float a_x, float a_y)
	{
		Poll();
		if (!Idle())
			return;

		const auto grid = Util::GetExteriorGrid();
		if (!grid) {
			Clear();
			return;
		}

		struct Loaded
		{
			RE::BSTriShape* shape;
			std::int32_t x, y;
		};
		std::vector<Loaded> loaded;
		constexpr auto cells = static_cast<std::int32_t>(kQuadCells);
		const auto centreX = static_cast<std::int32_t>(std::floor(a_x / LandLevels::kCell)), centreY = static_cast<std::int32_t>(std::floor(a_y / LandLevels::kCell));
		constexpr std::int32_t reach = LandLevels::kSize / 2 - cells;
		for (std::uint32_t y = 0; y < grid->width; ++y) {
			for (std::uint32_t x = 0; x < grid->width; ++x) {
				const std::int32_t landX = (grid->originX + static_cast<std::int32_t>(x)) * 2 * cells, landY = (grid->originY + static_cast<std::int32_t>(y)) * 2 * cells;
				if (std::abs(landX + cells - centreX) > reach + cells || std::abs(landY + cells - centreY) > reach + cells)
					continue;
				const auto* land = Util::GetLoadedLand(*grid, x, y);
				for (std::uint32_t q = 0; land && q < 4; ++q) {
					const std::int32_t quadX = landX + static_cast<std::int32_t>(q & 1) * cells, quadY = landY + static_cast<std::int32_t>(q >> 1) * cells;
					auto* shape = land->loadedData->geom[q].get();
					if (shape && shape->parent && std::abs(quadX + cells / 2 - centreX) < reach && std::abs(quadY + cells / 2 - centreY) < reach)  // lifetime-ok: compared, not followed
						loaded.push_back({ shape, quadX, quadY });
				}
			}
		}

		// Cells no piece of land covers draw no finer edge, so their neighbours keep the land's own spacing against them.
		std::array<bool, LandLevels::kSize * LandLevels::kSize> covered{};
		for (const auto& piece : loaded)
			for (std::int32_t y = 0; y < cells; ++y)
				for (std::int32_t x = 0; x < cells; ++x)
					covered[LandLevels::IndexOf(piece.x + x, piece.y + y)] = true;
		for (std::size_t i = 0; i < covered.size(); ++i)
			if (!covered[i])
				a_wanted.levels[i] = 0;

		for (const auto& piece : loaded) {
			std::uint32_t vertices = 0;
			for (std::int32_t y = 0; y < cells; ++y)
				for (std::int32_t x = 0; x < cells; ++x)
					vertices += VerticesOf(a_wanted.At(piece.x + x, piece.y + y));
			while (vertices > kMaxVertices) {
				std::uint8_t* farthest = nullptr;
				float distance = -1.0f;
				std::uint8_t most = 0;
				for (std::int32_t y = 0; y < cells; ++y) {
					for (std::int32_t x = 0; x < cells; ++x) {
						auto& level = a_wanted.At(piece.x + x, piece.y + y);
						const float at = std::hypot((static_cast<float>(piece.x + x) + 0.5f) * LandLevels::kCell - a_x, (static_cast<float>(piece.y + y) + 0.5f) * LandLevels::kCell - a_y);
						if (level > most || (level == most && at > distance)) {
							most = level;
							distance = at;
							farthest = &level;
						}
					}
				}
				vertices -= VerticesOf(*farthest) - VerticesOf(static_cast<std::uint8_t>(*farthest - 1));
				--*farthest;
			}
		}

		std::unordered_set<std::uint64_t> kept;
		for (const auto& piece : loaded) {
			QuadLevels levels{};
			bool finer = false;
			for (std::int32_t y = -1; y <= cells; ++y) {
				for (std::int32_t x = -1; x <= cells; ++x) {
					const auto level = a_wanted.At(piece.x + x, piece.y + y);
					levels[static_cast<std::size_t>(y + 1) * kRing + static_cast<std::size_t>(x + 1)] = level;
					finer |= level > 0 && x >= 0 && y >= 0 && x < cells && y < cells;
				}
			}
			if (!finer)
				continue;
			const auto key = KeyOf(piece.x, piece.y);
			kept.insert(key);
			const auto found = quads.find(key);
			if (found != quads.end() && found->second.shape.get() == piece.shape && found->second.levels == levels)
				continue;
			if (auto source = Read(piece.shape, piece.x, piece.y)) {
				source->levels = levels;
				job.push_back(std::move(*source));
			}
		}
		for (auto it = quads.begin(); it != quads.end();) {
			const auto key = it->first;
			++it;
			if (!kept.contains(key))
				Release(key);
		}
		if (job.empty())
			return;
		building.store(true, std::memory_order_release);
		worker = std::jthread([this] {
			for (auto& source : job)
				Build(source);
			{
				const std::scoped_lock guard(lock);
				finished = std::move(job);
				job.clear();
			}
			building.store(false, std::memory_order_release);
		});
	}
}
