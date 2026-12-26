#include "SceneRenderer/EngineAccess/SkinFiner.h"

#include <DirectXPackedVector.h>
#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <utility>

namespace SceneRenderer::SkinFiner
{
	namespace
	{
		// BSGraphics::Vertex::Attribute
		constexpr std::uint32_t kPosition = 0, kNormal = 3, kBinormal = 4, kSkinning = 6, kEye = 8;
		constexpr std::uint32_t kAttributes = 9;
		constexpr std::size_t kInfluences = 4;

		std::size_t StrideOf(std::uint64_t a_desc) { return static_cast<std::size_t>(a_desc & 0xF) * 4; }
		bool Has(std::uint64_t a_desc, std::uint32_t a_attribute) { return (a_desc >> (44 + a_attribute)) & 1; }
		std::size_t OffsetOf(std::uint64_t a_desc, std::uint32_t a_attribute) { return a_attribute == kPosition ? 0 : static_cast<std::size_t>((a_desc >> (4 * a_attribute + 4)) & 0xF) * 4; }

		std::size_t BytesOf(std::uint32_t a_attribute)
		{
			constexpr std::array<std::size_t, kAttributes> bytes{ 16, 4, 4, 4, 4, 4, 12, 8, 4 };
			return bytes[a_attribute];
		}

		/** @brief Where a vertex lies: its parents and its parts of them, which add up to split. */
		struct Place
		{
			std::array<std::uint16_t, 3> parents{};
			std::array<std::uint32_t, 3> parts{};
			std::uint32_t split = 1;
		};

		class Blender
		{
		public:
			explicit Blender(const Mesh& a_mesh) :
				mesh(a_mesh), stride(StrideOf(a_mesh.vertexDesc)) {}

			void Write(const Place& a_place, std::uint8_t* a_out) const
			{
				for (std::size_t i = 0; i < 3; ++i) {
					from[i] = mesh.vertices.data() + a_place.parents[i] * stride;
					share[i] = static_cast<float>(a_place.parts[i]) / static_cast<float>(a_place.split);
				}
				for (std::uint32_t attribute = 0; attribute < kAttributes; ++attribute) {
					if (!Has(mesh.vertexDesc, attribute))
						continue;
					const std::size_t at = OffsetOf(mesh.vertexDesc, attribute);
					switch (attribute) {
					case kPosition:
						Floats(at, 4, a_out);
						break;
					case 1:
					case 2:
						Halves(at, 2, a_out);
						break;
					case kNormal:
					case kBinormal:
						Direction(at, a_out);
						break;
					case kSkinning:
						Bones(at, a_out);
						break;
					case kEye:
						Floats(at, 1, a_out);
						break;
					default:
						Bytes(at, BytesOf(attribute), a_out);
						break;
					}
				}
				WriteParents(a_place, a_out + stride);
			}

			static void WriteParents(const Place& a_place, std::uint8_t* a_out)
			{
				const std::array<std::uint32_t, 2> words{
					a_place.parents[0] | (static_cast<std::uint32_t>(a_place.parents[1]) << 16),
					a_place.parents[2] | (a_place.parts[0] << 16) | (a_place.parts[1] << 21) | (a_place.split << 26)
				};
				static_assert(sizeof(words) == kParentBytes);
				std::memcpy(a_out, words.data(), sizeof(words));
			}

		private:
			template <class T>
			T Read(std::size_t a_vertex, std::size_t a_at) const
			{
				T value;
				std::memcpy(&value, from[a_vertex] + a_at, sizeof(T));
				return value;
			}

			void Floats(std::size_t a_at, std::size_t a_count, std::uint8_t* a_out) const
			{
				for (std::size_t i = 0; i < a_count; ++i) {
					float sum = 0.0f;
					for (std::size_t v = 0; v < 3; ++v)
						sum += share[v] * Read<float>(v, a_at + i * sizeof(float));
					std::memcpy(a_out + a_at + i * sizeof(float), &sum, sizeof(sum));
				}
			}

			void Halves(std::size_t a_at, std::size_t a_count, std::uint8_t* a_out) const
			{
				using DirectX::PackedVector::HALF;
				for (std::size_t i = 0; i < a_count; ++i) {
					float sum = 0.0f;
					for (std::size_t v = 0; v < 3; ++v)
						sum += share[v] * DirectX::PackedVector::XMConvertHalfToFloat(Read<HALF>(v, a_at + i * sizeof(HALF)));
					const HALF half = DirectX::PackedVector::XMConvertFloatToHalf(sum);
					std::memcpy(a_out + a_at + i * sizeof(HALF), &half, sizeof(half));
				}
			}

			float Byte(std::size_t a_at) const
			{
				float sum = 0.0f;
				for (std::size_t v = 0; v < 3; ++v)
					sum += share[v] * static_cast<float>(from[v][a_at]);
				return sum;
			}

			static std::uint8_t ToByte(float a_value) { return static_cast<std::uint8_t>(std::clamp(std::lround(a_value), 0l, 255l)); }

			void Bytes(std::size_t a_at, std::size_t a_count, std::uint8_t* a_out) const
			{
				for (std::size_t i = 0; i < a_count; ++i)
					a_out[a_at + i] = ToByte(Byte(a_at + i));
			}

			void Direction(std::size_t a_at, std::uint8_t* a_out) const
			{
				std::array<float, 3> direction{};
				float lengthSq = 0.0f;
				for (std::size_t i = 0; i < 3; ++i) {
					direction[i] = Byte(a_at + i) / 127.5f - 1.0f;
					lengthSq += direction[i] * direction[i];
				}
				const float scale = lengthSq > 1.0e-6f ? 1.0f / std::sqrt(lengthSq) : 1.0f;
				for (std::size_t i = 0; i < 3; ++i)
					a_out[a_at + i] = ToByte((direction[i] * scale + 1.0f) * 127.5f);
				a_out[a_at + 3] = ToByte(Byte(a_at + 3));
			}

			/** @brief The strongest bones of the three vertices, scaled to the weight all of them had. */
			void Bones(std::size_t a_at, std::uint8_t* a_out) const
			{
				using DirectX::PackedVector::HALF;
				struct Influence
				{
					std::uint8_t bone = 0;
					float weight = 0.0f;
				};
				std::array<Influence, 3 * kInfluences> all{};
				std::size_t count = 0;
				float total = 0.0f;
				for (std::size_t v = 0; v < 3; ++v) {
					if (share[v] == 0.0f)
						continue;
					for (std::size_t i = 0; i < kInfluences; ++i) {
						const float weight = share[v] * DirectX::PackedVector::XMConvertHalfToFloat(Read<HALF>(v, a_at + i * sizeof(HALF)));
						if (weight <= 0.0f)
							continue;
						const auto bone = from[v][a_at + kInfluences * sizeof(HALF) + i];
						const auto end = all.begin() + static_cast<std::ptrdiff_t>(count);
						auto same = std::find_if(all.begin(), end, [&](const Influence& a_influence) { return a_influence.bone == bone; });
						if (same == end) {
							same->bone = bone;
							++count;
						}
						same->weight += weight;
						total += weight;
					}
				}
				std::sort(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(count), [](const Influence& a_left, const Influence& a_right) {
					return a_left.weight != a_right.weight ? a_left.weight > a_right.weight : a_left.bone < a_right.bone;
				});
				float kept = 0.0f;
				for (std::size_t i = 0; i < kInfluences; ++i)
					kept += all[i].weight;
				const float scale = kept > 0.0f ? total / kept : 0.0f;
				for (std::size_t i = 0; i < kInfluences; ++i) {
					const HALF half = DirectX::PackedVector::XMConvertFloatToHalf(all[i].weight * scale);
					std::memcpy(a_out + a_at + i * sizeof(HALF), &half, sizeof(half));
					a_out[a_at + kInfluences * sizeof(HALF) + i] = all[i].bone;
				}
			}

			const Mesh& mesh;
			std::size_t stride;
			mutable std::array<const std::uint8_t*, 3> from{};
			mutable std::array<float, 3> share{};
		};

		std::uint32_t EdgeKey(std::uint16_t a_from, std::uint16_t a_to) { return static_cast<std::uint32_t>(std::min(a_from, a_to)) << 16 | std::max(a_from, a_to); }

		/** @brief a_visit(first, second, third) of every triangle with a weight. False when a list names a vertex the mesh does not have. */
		template <class Visit>
		bool ForEachSplit(const Mesh& a_mesh, std::span<const std::uint8_t> a_weights, Visit&& a_visit)
		{
			if (!a_weights.empty() && a_weights.size() != a_mesh.vertexCount)
				return false;
			for (const auto& list : a_mesh.lists)
				for (std::size_t t = 0; t + 2 < list.size(); t += 3) {
					const auto a = list[t], b = list[t + 1], c = list[t + 2];
					if (std::max({ a, b, c }) >= a_mesh.vertexCount)
						return false;
					if (a != b && b != c && a != c && (a_weights.empty() || a_weights[a] || a_weights[b] || a_weights[c]))
						a_visit(a, b, c);
				}
			return true;
		}
	}

	bool Knows(std::uint64_t a_vertexDesc)
	{
		const std::size_t stride = StrideOf(a_vertexDesc);
		if (!Has(a_vertexDesc, kPosition) || !Has(a_vertexDesc, kSkinning) || stride + kParentBytes > 0xF * 4)
			return false;
		for (std::uint32_t attribute = 0; attribute < kAttributes; ++attribute)
			if (Has(a_vertexDesc, attribute) && OffsetOf(a_vertexDesc, attribute) + BytesOf(attribute) > stride)
				return false;
		return true;
	}

	Edges Measure(const Mesh& a_mesh, std::span<const std::uint8_t> a_weights)
	{
		const std::size_t stride = StrideOf(a_mesh.vertexDesc);
		double sum = 0.0, longest = 0.0;
		std::size_t count = 0;
		const auto add = [&](std::uint16_t a_from, std::uint16_t a_to) {
			if (!a_weights.empty() && !a_weights[a_from] && !a_weights[a_to])
				return;
			std::array<float, 3> from{}, to{};
			std::memcpy(from.data(), a_mesh.vertices.data() + a_from * stride, sizeof(from));
			std::memcpy(to.data(), a_mesh.vertices.data() + a_to * stride, sizeof(to));
			double lengthSq = 0.0;
			for (std::size_t i = 0; i < 3; ++i)
				lengthSq += static_cast<double>(to[i] - from[i]) * (to[i] - from[i]);
			sum += lengthSq;
			longest = std::max(longest, lengthSq);
			++count;
		};
		if (!ForEachSplit(a_mesh, a_weights, [&](std::uint16_t a_a, std::uint16_t a_b, std::uint16_t a_c) {
				add(a_a, a_b);
				add(a_b, a_c);
				add(a_c, a_a);
			}) ||
			!count || !std::isfinite(sum))
			return {};
		return { static_cast<float>(std::sqrt(sum / static_cast<double>(count))), static_cast<float>(std::sqrt(longest)) };
	}

	std::optional<Mesh> Split(const Mesh& a_mesh, std::span<const std::uint8_t> a_weights, std::uint32_t a_split, std::uint32_t a_maxVertices)
	{
		if (!Knows(a_mesh.vertexDesc))
			return std::nullopt;
		const auto cut = [&](std::uint16_t a_from, std::uint16_t a_to) { return a_weights.empty() || a_weights[a_from] || a_weights[a_to]; };

		// Each cut edge's number, whose vertices follow each other from its lower end.
		ankerl::unordered_dense::map<std::uint32_t, std::uint32_t> edges;
		std::uint32_t triangles = 0;
		if (!ForEachSplit(a_mesh, a_weights, [&](std::uint16_t a_a, std::uint16_t a_b, std::uint16_t a_c) {
				++triangles;
				for (const auto& [from, to] : { std::pair{ a_a, a_b }, std::pair{ a_b, a_c }, std::pair{ a_c, a_a } })
					if (cut(from, to))
						edges.try_emplace(EdgeKey(from, to), static_cast<std::uint32_t>(edges.size()));
			}) ||
			edges.empty())
			return std::nullopt;

		std::uint32_t split = std::min(a_split, kMaxSplit);
		const auto countOf = [&](std::uint64_t a_pieces) { return a_mesh.vertexCount + edges.size() * (a_pieces - 1) + triangles * ((a_pieces - 1) * (a_pieces - 2) / 2); };
		while (split > 1 && countOf(split) > std::min(a_maxVertices, 0x10000u))
			--split;
		if (split <= 1)
			return std::nullopt;

		const std::size_t from = StrideOf(a_mesh.vertexDesc), stride = from + kParentBytes;
		Mesh made;
		made.vertexDesc = a_mesh.vertexDesc + kParentBytes / 4;
		made.vertexCount = static_cast<std::uint32_t>(countOf(split));
		made.vertices.resize(made.vertexCount * stride);
		const auto at = [&](std::uint32_t a_vertex) { return made.vertices.data() + a_vertex * stride; };
		for (std::uint32_t i = 0; i < a_mesh.vertexCount; ++i) {
			std::memcpy(at(i), a_mesh.vertices.data() + i * from, from);
			const auto self = static_cast<std::uint16_t>(i);
			Blender::WriteParents({ { self, self, self }, { split, 0, 0 }, split }, at(i) + from);
		}
		const Blender blender(a_mesh);
		for (const auto& [key, number] : edges) {
			const auto low = static_cast<std::uint16_t>(key >> 16), high = static_cast<std::uint16_t>(key);
			for (std::uint32_t i = 1; i < split; ++i)
				blender.Write({ { low, high, low }, { split - i, i, 0 }, split }, at(a_mesh.vertexCount + number * (split - 1) + i - 1));
		}

		auto next = a_mesh.vertexCount + static_cast<std::uint32_t>(edges.size()) * (split - 1);
		const auto along = [&](std::uint16_t a_from, std::uint16_t a_to, std::uint32_t a_step) {
			if (a_step == 0 || a_step == split)
				return a_step ? a_to : a_from;
			// An edge that stays whole has only its ends, as in the triangle on its other side.
			if (!cut(a_from, a_to))
				return a_step * 2 < split ? a_from : a_to;
			const std::uint32_t step = a_from < a_to ? a_step : split - a_step;
			return static_cast<std::uint16_t>(a_mesh.vertexCount + edges.find(EdgeKey(a_from, a_to))->second * (split - 1) + step - 1);
		};
		std::vector<std::uint16_t> points;
		for (const auto& list : a_mesh.lists) {
			auto& out = made.lists.emplace_back();
			out.reserve(list.size());
			const auto add = [&](std::uint16_t a_a, std::uint16_t a_b, std::uint16_t a_c) {
				if (a_a != a_b && a_b != a_c && a_a != a_c)
					out.insert(out.end(), { a_a, a_b, a_c });
			};
			for (std::size_t t = 0; t + 2 < list.size(); t += 3) {
				const auto a = list[t], b = list[t + 1], c = list[t + 2];
				if (a == b || b == c || a == c || !(cut(a, b) || cut(b, c))) {
					out.insert(out.end(), { a, b, c });
					continue;
				}
				// Rows from a to the edge between b and c.
				points.clear();
				for (std::uint32_t row = 0; row <= split; ++row) {
					for (std::uint32_t i = 0; i <= row; ++i) {
						if (i == 0) {
							points.push_back(along(a, b, row));
						} else if (i == row) {
							points.push_back(along(a, c, row));
						} else if (row == split) {
							points.push_back(along(b, c, i));
						} else {
							blender.Write({ { a, b, c }, { split - row, row - i, i }, split }, at(next));
							points.push_back(static_cast<std::uint16_t>(next++));
						}
					}
				}
				const auto point = [&](std::uint32_t a_row, std::uint32_t a_i) { return points[a_row * (a_row + 1) / 2 + a_i]; };
				for (std::uint32_t row = 0; row < split; ++row) {
					for (std::uint32_t i = 0; i <= row; ++i) {
						add(point(row, i), point(row + 1, i), point(row + 1, i + 1));
						if (i < row)
							add(point(row, i), point(row + 1, i + 1), point(row, i + 1));
					}
				}
			}
		}
		return made;
	}
}
