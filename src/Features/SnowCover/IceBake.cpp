#include "Features/SnowCover/IceBake.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <execution>
#include <numeric>

namespace IceBake
{
	namespace
	{
		using namespace DirectX;
		using PackedVector::XMHALF4;

		constexpr int Size = static_cast<int>(SIZE);
		constexpr size_t Texels = static_cast<size_t>(SIZE) * SIZE;
		constexpr float TexelsPerUnit = 4.0f;
		constexpr int ShardCells = 24;
		constexpr float CrackLimit = 0.12f;
		constexpr uint32_t None = UINT32_MAX;
		constexpr int DriftCells = 32;
		constexpr float VanillaRoughness = 0.04f;
		constexpr uint32_t FillPasses = 8;
		constexpr float RandomScale = 1.0f / 4294967295.0f;
		constexpr std::array<std::array<int, 2>, 4> Sides{ { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } } };

		struct Float2
		{
			float x = 0.0f;
			float y = 0.0f;
		};

		// pcg2d and pcg3d of Random.hlsli
		std::array<uint32_t, 2> Pcg2d(uint32_t a_x, uint32_t a_y)
		{
			uint32_t x = a_x * 1664525u + 1013904223u;
			uint32_t y = a_y * 1664525u + 1013904223u;
			for (int round = 0; round < 2; ++round) {
				x += y * 1664525u;
				y += x * 1664525u;
				x ^= x >> 16;
				y ^= y >> 16;
			}
			return { x, y };
		}

		std::array<uint32_t, 3> Pcg3d(uint32_t a_x, uint32_t a_y, uint32_t a_z)
		{
			uint32_t x = a_x * 1664525u + 1013904223u;
			uint32_t y = a_y * 1664525u + 1013904223u;
			uint32_t z = a_z * 1664525u + 1013904223u;
			x += y * z;
			y += z * x;
			z += x * y;
			x ^= x >> 16;
			y ^= y >> 16;
			z ^= z >> 16;
			x += y * z;
			y += z * x;
			z += x * y;
			return { x, y, z };
		}

		constexpr int Wrap(int a_value) { return a_value & (Size - 1); }
		constexpr uint32_t Index(int a_x, int a_y) { return static_cast<uint32_t>(Wrap(a_y) * Size + Wrap(a_x)); }
		constexpr int TexelX(uint32_t a_index) { return static_cast<int>(a_index % SIZE); }
		constexpr int TexelY(uint32_t a_index) { return static_cast<int>(a_index / SIZE); }

		// shortest way round the tile
		int Offset(int a_delta)
		{
			return a_delta - Size * static_cast<int>(std::nearbyint(static_cast<float>(a_delta) / SIZE));
		}

		float Offset(float a_delta) { return a_delta - SIZE * std::nearbyint(a_delta / SIZE); }

		template <class F>
		void ForRows(F&& a_row)
		{
			std::vector<int> rows(SIZE);
			std::iota(rows.begin(), rows.end(), 0);
			std::for_each(std::execution::par, rows.begin(), rows.end(), a_row);
		}

		// the art can be any size, the tile takes its nearest texels
		bool Load(const std::vector<uint8_t>& a_file, std::vector<XMFLOAT4>& o_texels)
		{
			ScratchImage source;
			if (a_file.empty() || FAILED(LoadFromDDSMemory(a_file.data(), a_file.size(), DDS_FLAGS_NONE, nullptr, source))) {
				return false;
			}
			ScratchImage decoded;
			const auto* image = source.GetImage(0, 0, 0);
			if (IsCompressed(image->format)) {
				if (FAILED(Decompress(*image, DXGI_FORMAT_UNKNOWN, decoded))) {
					return false;
				}
				image = decoded.GetImage(0, 0, 0);
			}
			const bool srgb = IsSRGB(image->format);
			const size_t width = image->width;
			const size_t height = image->height;
			o_texels.resize(Texels);
			return SUCCEEDED(EvaluateImage(*image, [&](const XMVECTOR* a_pixels, size_t a_width, size_t a_y) {
				for (size_t y = (a_y * SIZE + height - 1) / height; y < SIZE && y * height / SIZE == a_y; ++y) {
					for (size_t x = 0; x < SIZE; ++x) {
						const auto pixel = a_pixels[std::min(x * width / SIZE, a_width - 1)];
						XMStoreFloat4(&o_texels[y * SIZE + x], srgb ? XMColorSRGBToRGB(pixel) : pixel);
					}
				}
			}));
		}

		// voronoi wraps with the tile so shards do not seam
		uint32_t ShardCell(int a_x, int a_y)
		{
			const float px = (static_cast<float>(a_x) + 0.5f) * (static_cast<float>(ShardCells) / SIZE);
			const float py = (static_cast<float>(a_y) + 0.5f) * (static_cast<float>(ShardCells) / SIZE);
			const int baseX = static_cast<int>(std::floor(px));
			const int baseY = static_cast<int>(std::floor(py));
			float nearest = 1e9f;
			uint32_t cell = 0;
			for (int y = baseY - 1; y <= baseY + 1; ++y) {
				for (int x = baseX - 1; x <= baseX + 1; ++x) {
					const int wrappedX = (x + ShardCells) % ShardCells;
					const int wrappedY = (y + ShardCells) % ShardCells;
					const auto seed = Pcg3d(static_cast<uint32_t>(wrappedX), static_cast<uint32_t>(wrappedY), 0x5A2D);
					const float dx = static_cast<float>(x) + static_cast<float>(seed[0]) * RandomScale - px;
					const float dy = static_cast<float>(y) + static_cast<float>(seed[1]) * RandomScale - py;
					const float distance = dx * dx + dy * dy;
					if (distance < nearest) {
						nearest = distance;
						cell = static_cast<uint32_t>(wrappedY * ShardCells + wrappedX);
					}
				}
			}
			return cell;
		}

		uint32_t Root(std::vector<uint32_t>& a_labels, uint32_t a_index)
		{
			while (a_labels[a_index] != a_index) {
				a_labels[a_index] = a_labels[a_labels[a_index]];
				a_index = a_labels[a_index];
			}
			return a_index;
		}

		// a shard is a connected plate between the cracks inside one voronoi cell, named by its lowest texel, the crack texels join the shard next to them
		std::vector<uint32_t> LabelShards(const std::vector<float>& a_crack)
		{
			std::vector<uint32_t> cells(Texels);
			ForRows([&](int y) {
				for (int x = 0; x < Size; ++x) {
					cells[Index(x, y)] = ShardCell(x, y);
				}
			});
			std::vector<uint32_t> labels(Texels);
			for (uint32_t i = 0; i < Texels; ++i) {
				labels[i] = a_crack[i] > CrackLimit ? None : i;
			}
			for (int y = 0; y < Size; ++y) {
				for (int x = 0; x < Size; ++x) {
					const uint32_t here = Index(x, y);
					if (labels[here] == None) {
						continue;
					}
					for (const uint32_t other : { Index(x + 1, y), Index(x, y + 1) }) {
						if (labels[other] == None || cells[other] != cells[here]) {
							continue;
						}
						const uint32_t a = Root(labels, here);
						const uint32_t b = Root(labels, other);
						labels[std::max(a, b)] = std::min(a, b);
					}
				}
			}
			for (uint32_t i = 0; i < Texels; ++i) {
				if (labels[i] != None) {
					labels[i] = Root(labels, i);
				}
			}
			std::vector<uint32_t> next;
			for (uint32_t pass = 0; pass < FillPasses; ++pass) {
				next = labels;
				ForRows([&](int y) {
					for (int x = 0; x < Size; ++x) {
						auto& label = next[Index(x, y)];
						if (label != None) {
							continue;
						}
						for (const auto& side : Sides) {
							label = std::min(label, labels[Index(x + side[0], y + side[1])]);
						}
					}
				});
				labels.swap(next);
			}
			return labels;
		}

		// jump flood, every texel ends with its nearest seed
		void Flood(std::vector<uint32_t>& a_nearest)
		{
			std::vector<uint32_t> next(Texels);
			for (int step = Size / 2; step > 0; step /= 2) {
				ForRows([&](int y) {
					for (int x = 0; x < Size; ++x) {
						uint32_t best = None;
						int bestDistance = INT32_MAX;
						for (int dy = -step; dy <= step; dy += step) {
							for (int dx = -step; dx <= step; dx += step) {
								const uint32_t candidate = a_nearest[Index(x + dx, y + dy)];
								if (candidate == None) {
									continue;
								}
								int ox = std::abs(TexelX(candidate) - x);
								int oy = std::abs(TexelY(candidate) - y);
								ox = std::min(ox, Size - ox);
								oy = std::min(oy, Size - oy);
								const int distance = ox * ox + oy * oy;
								if (distance < bestDistance) {
									bestDistance = distance;
									best = candidate;
								}
							}
						}
						next[Index(x, y)] = best;
					}
				});
				a_nearest.swap(next);
			}
		}

		// brightest across the stroke, the strict side keeps flat tops one texel wide
		bool IsCrackRidge(const std::vector<float>& a_crack, int a_x, int a_y)
		{
			const float crack = a_crack[Index(a_x, a_y)];
			if (crack <= CrackLimit) {
				return false;
			}
			const bool acrossX = crack >= a_crack[Index(a_x - 1, a_y)] && crack > a_crack[Index(a_x + 1, a_y)];
			const bool acrossY = crack >= a_crack[Index(a_x, a_y - 1)] && crack > a_crack[Index(a_x, a_y + 1)];
			return acrossX || acrossY;
		}

		float Hash(int a_x, int a_y, int a_period)
		{
			return static_cast<float>(Pcg2d(static_cast<uint32_t>(a_x % a_period), static_cast<uint32_t>(a_y % a_period))[0]) * RandomScale;
		}

		float TileNoise(float a_x, float a_y, int a_period)
		{
			const float cellX = std::floor(a_x);
			const float cellY = std::floor(a_y);
			const float fx = a_x - cellX;
			const float fy = a_y - cellY;
			const float ux = fx * fx * (3.0f - 2.0f * fx);
			const float uy = fy * fy * (3.0f - 2.0f * fy);
			const int x = static_cast<int>(cellX);
			const int y = static_cast<int>(cellY);
			const float top = std::lerp(Hash(x, y, a_period), Hash(x + 1, y, a_period), ux);
			const float bottom = std::lerp(Hash(x, y + 1, a_period), Hash(x + 1, y + 1, a_period), ux);
			return std::lerp(top, bottom, uy);
		}

		// offset to the shard's centre in units, distance to its edge in units, its random
		void WriteShards(const std::vector<uint32_t>& a_labels, XMHALF4* o_slice)
		{
			struct Sum
			{
				int64_t x = 0;
				int64_t y = 0;
				int64_t count = 0;
			};
			std::vector<Sum> sums(Texels);
			std::vector<uint32_t> nearest(Texels, None);
			for (int y = 0; y < Size; ++y) {
				for (int x = 0; x < Size; ++x) {
					const uint32_t label = a_labels[Index(x, y)];
					bool edge = label == None;
					for (const auto& side : Sides) {
						edge = edge || a_labels[Index(x + side[0], y + side[1])] != label;
					}
					if (edge) {
						nearest[Index(x, y)] = Index(x, y);
					}
					if (label != None) {
						auto& sum = sums[label];
						sum.x += Offset(x - TexelX(label));
						sum.y += Offset(y - TexelY(label));
						++sum.count;
					}
				}
			}
			Flood(nearest);
			ForRows([&](int y) {
				for (int x = 0; x < Size; ++x) {
					const uint32_t here = Index(x, y);
					const uint32_t label = a_labels[here];
					if (label == None || nearest[here] == None) {
						o_slice[here] = XMHALF4(0.0f, 0.0f, 0.0f, 0.0f);
						continue;
					}
					const auto& sum = sums[label];
					const Float2 middle{ static_cast<float>(TexelX(label)) + static_cast<float>(sum.x) / static_cast<float>(sum.count), static_cast<float>(TexelY(label)) + static_cast<float>(sum.y) / static_cast<float>(sum.count) };
					const float edge = std::hypot(static_cast<float>(Offset(TexelX(nearest[here]) - x)), static_cast<float>(Offset(TexelY(nearest[here]) - y))) / TexelsPerUnit;
					const float random = static_cast<float>(Pcg2d(label, 0x51A7)[0]) * RandomScale;
					o_slice[here] = XMHALF4(Offset(middle.x - static_cast<float>(x)) / TexelsPerUnit, Offset(middle.y - static_cast<float>(y)) / TexelsPerUnit, edge, random);
				}
			});
		}

		// distance in units to the nearest crack centre line, that crack's strength from the art and the way to it
		void WriteCracks(const std::vector<float>& a_crack, XMHALF4* o_slice)
		{
			std::vector<uint32_t> nearest(Texels, None);
			ForRows([&](int y) {
				for (int x = 0; x < Size; ++x) {
					if (IsCrackRidge(a_crack, x, y)) {
						nearest[Index(x, y)] = Index(x, y);
					}
				}
			});
			Flood(nearest);
			ForRows([&](int y) {
				for (int x = 0; x < Size; ++x) {
					const uint32_t here = Index(x, y);
					if (nearest[here] == None) {
						o_slice[here] = XMHALF4(1e4f, 0.0f, 0.0f, 0.0f);
						continue;
					}
					const Float2 way{ static_cast<float>(Offset(TexelX(nearest[here]) - x)) / TexelsPerUnit, static_cast<float>(Offset(TexelY(nearest[here]) - y)) / TexelsPerUnit };
					o_slice[here] = XMHALF4(std::hypot(way.x, way.y), a_crack[nearest[here]], way.x, way.y);
				}
			});
		}
	}

	std::shared_ptr<const Tile> Bake(const Source& a_source, ScratchImage& a_detail)
	{
		std::vector<float> crack(Texels);
		{
			std::vector<XMFLOAT4> art;
			if (!Load(a_source.files[0], art)) {
				return nullptr;
			}
			std::ranges::transform(art, crack.begin(), &XMFLOAT4::w);
		}
		std::vector<XMFLOAT4> albedo;
		std::vector<XMFLOAT4> normal;
		std::vector<XMFLOAT4> material;
		if (!Load(a_source.files[1], albedo) || !Load(a_source.files[2], normal) || (a_source.material != Material::Vanilla && !Load(a_source.files[3], material))) {
			return nullptr;
		}
		std::array<std::vector<XMHALF4>, SLICES> slices;
		for (auto& slice : slices) {
			slice.resize(Texels);
		}
		WriteShards(LabelShards(crack), slices[0].data());
		WriteCracks(crack, slices[3].data());
		ForRows([&](int y) {
			for (int x = 0; x < Size; ++x) {
				const uint32_t here = Index(x, y);
				const float px = (static_cast<float>(x) + 0.5f) * (static_cast<float>(DriftCells) / SIZE);
				const float py = (static_cast<float>(y) + 0.5f) * (static_cast<float>(DriftCells) / SIZE);
				float ao = 1.0f;
				float roughness = VanillaRoughness;
				if (a_source.material == Material::PBR) {
					ao = material[here].z;
					roughness = material[here].x;
				} else if (a_source.material == Material::Complex) {
					roughness = 1.0f - material[here].y;
				}
				slices[1][here] = XMHALF4(normal[here].x, TileNoise(px * 3.0f, py * 3.0f, DriftCells * 3), normal[here].y, ao);
				slices[2][here] = XMHALF4(albedo[here].x, albedo[here].y, albedo[here].z, roughness);
			}
		});

		ScratchImage top;
		if (FAILED(top.Initialize2D(FORMAT, SIZE, SIZE, SLICES, 1))) {
			return nullptr;
		}
		for (size_t slice = 0; slice < SLICES; ++slice) {
			const auto* image = top.GetImage(0, slice, 0);
			for (size_t y = 0; y < SIZE; ++y) {
				std::memcpy(image->pixels + y * image->rowPitch, slices[slice].data() + y * SIZE, SIZE * sizeof(XMHALF4));
			}
		}
		if (FAILED(GenerateMipMaps(top.GetImages(), top.GetImageCount(), top.GetMetadata(), TEX_FILTER_BOX | TEX_FILTER_FORCE_NON_WIC, 0, a_detail))) {
			return nullptr;
		}
		auto tile = std::make_shared<Tile>();
		tile->shards = std::move(slices[0]);
		tile->noise = std::move(slices[1]);
		return tile;
	}
}
