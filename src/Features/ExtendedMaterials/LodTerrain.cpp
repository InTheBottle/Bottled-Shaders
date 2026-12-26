#include "LodTerrain.h"

#include <DirectXTex.h>
#include <bit>
#include <ranges>

#include "Features/ExtendedMaterials.h"
#include "Features/ExtendedMaterials/ORGTerrainVT.h"
#include "Features/TerrainHelper.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "TruePBR.h"
#include "Util.h"

namespace
{
	constexpr double kCellUnits = 4096.0;  // EM_LOD_TERRAIN_CELL_UNITS
	constexpr uint32_t kQuadGrid = LodTerrain::kQuadVertices * LodTerrain::kQuadVertices;
	/// Engine limit: the base texture and five additional layers per quad.
	constexpr uint32_t kAdditionalLayers = LandscapeSeamsFix::EngineLayers - 1;
	constexpr uint8_t kNoSlice = 0xFF;
	constexpr uint32_t kQuadPbr = 1;        // EM_LOD_TERRAIN_QUAD_PBR
	constexpr uint32_t kQuadDisplaced = 2;  // EM_LOD_TERRAIN_QUAD_DISPLACED

	/// Key of a data slot no cell uses: cell (-32768, -32768).
	constexpr uint32_t kNoCell = 0x80008000;
	/// Bytes of a layer's mips as RGBA8.
	constexpr size_t kLayerTexelBytes = static_cast<size_t>(LodTerrain::kPaletteResolution) * LodTerrain::kPaletteResolution * 4 * 4 / 3 + 64;
	/// Palette height of a layer without relief (EM_TERRAIN_NEUTRAL_HEIGHT).
	constexpr uint8_t kNeutralHeight = 128;
	/// Alpha of a diffuse that stores no height.
	constexpr uint8_t kOpaqueAlpha = 255;

	constexpr uint32_t Tag(const char (&s)[5])
	{
		return static_cast<uint32_t>(s[0]) | (static_cast<uint32_t>(s[1]) << 8) | (static_cast<uint32_t>(s[2]) << 16) | (static_cast<uint32_t>(s[3]) << 24);
	}

	template <class... Ts>
	struct Overloaded : Ts...
	{
		using Ts::operator()...;
	};

	/** @brief UV tiles of a land texture across a quad, as the engine's land mesh lays them. */
	float LandTilesPerQuad()
	{
		static const float tiles = [] {
			const auto* setting = RE::GetINISetting("fLandTextureTilingMult:Landscape");
			const float mult = setting ? setting->GetFloat() : 3.0f;
			return 4.0f * (mult != 0.0f ? mult : 16.0f);
		}();
		return tiles;
	}

	/** @brief Lowercase, backslashed path under Data, as BSResourceNiBinaryStream expects, for a texture set path. */
	std::string TexturePath(std::string_view path)
	{
		std::string result(path);
		std::ranges::transform(result, result.begin(), [](unsigned char c) { return c == '/' ? '\\' : static_cast<char>(std::tolower(c)); });
		if (result.starts_with("data\\"))
			result.erase(0, 5);
		if (!result.starts_with("textures\\"))
			result.insert(0, "textures\\");
		return result;
	}

	/**
	 * @brief Decodes a texture set texture to kPaletteResolution^2 RGBA8 with kPaletteMips mips, packed
	 * largest first. Texel values stay as stored (the shader decodes them like the layer itself).
	 * @return Empty on any failure.
	 */
	std::vector<uint8_t> DecodeTexture(const char* setPath)
	{
		const std::string path = TexturePath(setPath);
		auto fail = [&](const char* stage) {
			logger::warn("[Extended Materials] LOD terrain cannot {} {}; LOD land keeps its LOD diffuse there", stage, path);
			return std::vector<uint8_t>{};
		};
		RE::BSResourceNiBinaryStream stream(path);
		if (!stream.good())
			return fail("open");
		std::vector<uint8_t> bytes(stream.stream->totalSize);
		if (bytes.empty() || !stream.read(bytes.data(), static_cast<uint32_t>(bytes.size())))
			return fail("read");

		DirectX::ScratchImage source;
		if (FAILED(DirectX::LoadFromDDSMemory(bytes.data(), bytes.size(), DirectX::DDS_FLAGS_NONE, nullptr, source)))
			return fail("load");
		const auto& metadata = source.GetMetadata();
		size_t mip = 0;
		while (mip + 1 < metadata.mipLevels && std::max(metadata.width >> mip, metadata.height >> mip) > LodTerrain::kPaletteResolution)
			++mip;
		const auto& image = *source.GetImage(mip, 0, 0);
		const DXGI_FORMAT format = DirectX::IsSRGB(image.format) ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;

		// Never WIC: it needs COM, which the lane's threads do not initialise.
		constexpr auto kFilter = DirectX::TEX_FILTER_DEFAULT | DirectX::TEX_FILTER_FORCE_NON_WIC;
		DirectX::ScratchImage decoded;
		const DirectX::Image* top = &image;
		// Convert rejects a source already in the target format.
		if (image.format != format) {
			const HRESULT decodeResult = DirectX::IsCompressed(image.format) ? DirectX::Decompress(image, format, decoded) :
			                                                                   DirectX::Convert(image, format, kFilter, 0.5f, decoded);
			if (FAILED(decodeResult))
				return fail("decode");
			top = decoded.GetImage(0, 0, 0);
		}

		DirectX::ScratchImage resized;
		if (top->width != LodTerrain::kPaletteResolution || top->height != LodTerrain::kPaletteResolution) {
			if (FAILED(DirectX::Resize(*top, LodTerrain::kPaletteResolution, LodTerrain::kPaletteResolution, kFilter, resized)))
				return fail("resize");
			top = resized.GetImage(0, 0, 0);
		}
		DirectX::ScratchImage mips;
		if (FAILED(DirectX::GenerateMipMaps(*top, kFilter, LodTerrain::kPaletteMips, mips)))
			return fail("mip");

		std::vector<uint8_t> pixels;
		pixels.reserve(kLayerTexelBytes);
		for (size_t level = 0; level < LodTerrain::kPaletteMips; ++level) {
			const auto& m = *mips.GetImage(level, 0, 0);
			const size_t rowBytes = m.width * 4;
			for (size_t row = 0; row < m.height; ++row)
				pixels.insert(pixels.end(), m.pixels + row * m.rowPitch, m.pixels + row * m.rowPitch + rowBytes);
		}
		return pixels;
	}

	/** @brief a_pixels, a layer as DecodeTexture packs it, in kPaletteFormat, its mips' rows of blocks packed. Empty on failure. */
	std::vector<uint8_t> CompressLayer(const uint8_t* a_pixels, DirectX::TEX_COMPRESS_FLAGS a_flags)
	{
		std::vector<uint8_t> blocks;
		blocks.reserve(kLayerTexelBytes / 4 + 64);
		for (uint32_t mip = 0; mip < LodTerrain::kPaletteMips; ++mip) {
			const size_t side = LodTerrain::kPaletteResolution >> mip;
			const DirectX::Image image{ side, side, DXGI_FORMAT_R8G8B8A8_UNORM, side * 4, side * side * 4, const_cast<uint8_t*>(a_pixels) };
			DirectX::ScratchImage compressed;
			if (FAILED(DirectX::Compress(image, LodTerrain::kPaletteFormat, a_flags, DirectX::TEX_THRESHOLD_DEFAULT, compressed)))
				return {};
			const auto& out = *compressed.GetImage(0, 0, 0);
			blocks.insert(blocks.end(), out.pixels, out.pixels + out.slicePitch);
			a_pixels += side * side * 4;
		}
		return blocks;
	}

	/** @brief The specular exponent of `landTexture`, or of the land texture `textureSet` belongs to when a seasonal swap gave it. */
	uint8_t GetSpecularExponent(const RE::TESLandTexture* landTexture, const RE::BGSTextureSet* textureSet)
	{
		if (textureSet != landTexture->textureSet) {
			for (const auto* candidate : RE::TESDataHandler::GetSingleton()->GetFormArray<RE::TESLandTexture>()) {
				if (candidate && candidate->textureSet == textureSet)
					return static_cast<uint8_t>(candidate->specularExponent);
			}
		}
		return static_cast<uint8_t>(landTexture->specularExponent);
	}

	/**
	 * @brief Decodes a layer for the palette: its diffuse, then its normal map (gloss in alpha; flat with no
	 * gloss when the set has none), each as CompressLayer packs it.
	 * @param textureSet The land texture's set after any seasonal swap.
	 * @param specularExponent Receives the layer's specular power, as loaded terrain's IsSpecPower takes it.
	 * @param pbr Receives a TruePBR set's RMAOS as loaded TruePBR land scales it, (roughness scale, 1, 1, specular
	 * level) times its RMAOS map's smallest mip (white without one, as the landscape material defaults); 0 for a legacy set.
	 * @return Empty when the diffuse or the compression fails.
	 */
	std::vector<uint8_t> DecodeLayer(const RE::TESLandTexture* landTexture, RE::BGSTextureSet* textureSet, uint8_t& specularExponent, float4& pbr)
	{
		const char* diffusePath = textureSet ? textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse) : nullptr;
		if (!diffusePath || !*diffusePath) {
			logger::warn("[Extended Materials] LOD terrain has no diffuse for land texture {:08X} (texture set {})", landTexture->GetFormID(), textureSet != nullptr);
			return {};
		}
		auto pixels = DecodeTexture(diffusePath);
		if (pixels.empty())
			return {};
		// The diffuse alpha is the layer's height for the bake's height blend. A PBR set's height is its displacement
		// map (slot 3) scaled about 0.5 by displacementScale, and 0.5 (no relief) without one, as loaded terrain reads it;
		// a Terrain Helper displacement map replaces a legacy set's.
		// A legacy diffuse opaque down to its 1x1 mip holds no height either (TerrainColorHeight).
		pbr = float4{};
		if (const auto* pbrData = globals::features::truePBR.GetPBRTextureSetData(textureSet)) {
			const char* heightPath = textureSet->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(3));
			const auto height = heightPath && *heightPath ? DecodeTexture(heightPath) : std::vector<uint8_t>{};
			for (size_t i = 3; i < pixels.size(); i += 4)
				pixels[i] = height.size() == pixels.size() ? static_cast<uint8_t>(std::clamp(128.0f + (height[i - 3] - 128.0f) * pbrData->displacementScale, 0.0f, 255.0f)) : kNeutralHeight;

			const char* rmaosPath = textureSet->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(5));
			const auto rmaos = rmaosPath && *rmaosPath ? DecodeTexture(rmaosPath) : std::vector<uint8_t>{};
			// The last 4 bytes are the 1x1 mip: the map's box-filtered mean.
			const float4 mean = rmaos.size() >= 4 ? float4(rmaos[rmaos.size() - 4], rmaos[rmaos.size() - 3], rmaos[rmaos.size() - 2], rmaos[rmaos.size() - 1]) / 255.0f : float4(1.0f, 1.0f, 1.0f, 1.0f);
			pbr = mean * float4(pbrData->roughnessScale, 1.0f, 1.0f, pbrData->specularLevel);
		} else {
			auto* displacementSet = globals::features::terrainHelper.GetDisplacementSet(landTexture);
			const auto height = displacementSet ? DecodeTexture(displacementSet->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(3))) : std::vector<uint8_t>{};
			if (height.size() == pixels.size()) {
				for (size_t i = 3; i < pixels.size(); i += 4)
					pixels[i] = height[i - 3];
			} else if (pixels.back() == kOpaqueAlpha) {
				for (size_t i = 3; i < pixels.size(); i += 4)
					pixels[i] = kNeutralHeight;
			}
		}
		specularExponent = GetSpecularExponent(landTexture, textureSet);

		const char* normalPath = textureSet->GetTexturePath(RE::BSTextureSet::Texture::kNormal);
		auto normal = normalPath && *normalPath ? DecodeTexture(normalPath) : std::vector<uint8_t>{};
		if (normal.empty()) {
			normal.resize(pixels.size());
			for (size_t i = 0; i < normal.size(); i += 4) {
				normal[i] = 128;
				normal[i + 1] = 128;
				normal[i + 2] = 255;
				normal[i + 3] = 0;
			}
		}
		auto blocks = CompressLayer(pixels.data(), DirectX::TEX_COMPRESS_DEFAULT);
		// A normal's channels weigh the same, unlike a colour's.
		const auto normalBlocks = CompressLayer(normal.data(), DirectX::TEX_COMPRESS_UNIFORM);
		if (blocks.empty() || normalBlocks.empty()) {
			logger::warn("[Extended Materials] LOD terrain cannot compress {}; LOD land keeps its LOD diffuse there", diffusePath);
			return {};
		}
		blocks.insert(blocks.end(), normalBlocks.begin(), normalBlocks.end());
		return blocks;
	}

	/**
	 * @brief Reads the LAND form `file` is positioned on. `original` maps its form IDs.
	 * The seek leaves the form decompressed and its first subrecord current (as WaterCache reads it).
	 */
	void ReadLandForm(RE::TESFile* original, RE::TESFile* file, auto& out)
	{
		std::array<uint8_t, kQuadGrid>* current = nullptr;
		std::vector<uint8_t> buffer;
		for (auto& quad : out.quads) {
			quad.slots[0] = GetDefaultLandTexture();
			quad.grid = std::make_unique<LandscapeSeamsFix::WeightGrid>();
		}
		do {
			const uint32_t type = file->GetCurrentSubRecordType();
			const uint32_t size = file->GetCurrentSubRecordSize();
			if (type == Tag("VHGT")) {
				// offset f32, then 33 x 33 int8 deltas: down the first column, then along each row; units of 8
				struct
				{
					float offset;
					int8_t deltas[33 * 33];
				} vhgt{};
				if (size >= sizeof(vhgt) && file->ReadData(&vhgt, sizeof(vhgt))) {
					float rowStart = vhgt.offset;
					for (size_t y = 0; y < 33; ++y) {
						rowStart += vhgt.deltas[y * 33];
						float height = rowStart;
						for (size_t x = 0; x < 33; ++x) {
							if (x != 0)
								height += vhgt.deltas[y * 33 + x];
							out.heights[y * 33 + x] = height * 8.0f;
						}
					}
				}
			} else if (type == Tag("VCLR")) {
				if (size == out.colors.size())
					out.hasColors = file->ReadData(out.colors.data(), size);
			} else if (type == Tag("BTXT") || type == Tag("ATXT")) {
				struct
				{
					uint32_t texture;
					uint8_t quadrant;
					uint8_t unused;
					uint16_t layer;
				} header{};
				static_assert(sizeof(header) == 8);
				current = nullptr;
				if (size < sizeof(header) || !file->ReadData(&header, sizeof(header)) || header.quadrant > 3)
					continue;
				// Texture 0 is the engine's default land texture.
				auto* texture = header.texture ? RE::TESForm::LookupByID<RE::TESLandTexture>(original->GetRuntimeFormID(header.texture)) : GetDefaultLandTexture();
				auto& quad = out.quads[header.quadrant];
				if (type == Tag("BTXT")) {
					if (texture)
						quad.slots[0] = texture;
				} else if (header.layer < kAdditionalLayers) {
					quad.slots[header.layer + 1] = texture;
					current = &(*quad.grid)[header.layer + 1];
				}
			} else if (type == Tag("VTXT") && current) {
				buffer.resize(size);
				if (!file->ReadData(buffer.data(), size))
					continue;
				// position u16 (row * 17 + column, row 0 south), unused u16, opacity f32
				for (size_t entry = 0; entry + 8 <= buffer.size(); entry += 8) {
					uint16_t position;
					float opacity;
					std::memcpy(&position, buffer.data() + entry, sizeof(position));
					std::memcpy(&opacity, buffer.data() + entry + 4, sizeof(opacity));
					// As the engine loads it, truncated: loaded land must bring the same weights to a border.
					if (opacity > 1.0f)
						opacity *= 0.01f;
					if (position < kQuadGrid)
						(*current)[position] = static_cast<uint8_t>(std::clamp(opacity, 0.0f, 1.0f) * 255.0f);
				}
			}
		} while (file->SeekNextSubrecord());

		// TruePBR::IsPBRLand's rule: one TruePBR layer makes the whole cell TruePBR land.
		const bool pbr = std::ranges::any_of(out.quads, [](const auto& quad) {
			return std::ranges::any_of(quad.slots, [](const auto* texture) { return texture && globals::features::truePBR.IsPBRTextureSet(Util::ResolveSeasonalSwap(texture->textureSet)); });
		});
		for (auto& quad : out.quads) {
			quad.pbr = pbr;
			quad.FinishRead();
		}
	}
}

void LodTerrain::SetupGraph(ORGTerrainVT::Writes& a_writes, ORGTerrainVT::Writes& a_constants, std::function<void()> a_wake)
{
	writes = &a_writes;
	constantWrites = &a_constants;
	wake = std::move(a_wake);
	// The data's first contents are unloaded texels (ORGTerrainVT::Setup).
	StartLane();
}

void LodTerrain::StartLane()
{
	lane = std::make_unique<RenderGraph::Frame::JobLane<Request>>(RenderGraph::Frame::LaneDesc{ .name = "ExtendedMaterials.LodTerrain", .taskClass = RenderGraph::Frame::Executor::Streaming },
		[this](Request& a_request) { Run(a_request); });
}

LodTerrain::View LodTerrain::CurrentView(uint64_t a_world)
{
	const auto eye = Util::GetEyePosition();
	return { CurrentLandWorldSpace(), a_world, float3(eye.x, eye.y, eye.z) };
}

void LodTerrain::Post(Request request)
{
	lane->Post(std::move(request));
}

RE::TESWorldSpace* LodTerrain::CurrentLandWorldSpace()
{
	const auto* block = Snapshot::CurrentBlock<ExtendedMaterials::Block>();
	return block ? block->landWorldSpace : nullptr;
}

std::vector<uint32_t> LodTerrain::UnloadedTexels(size_t texels)
{
	std::vector<uint32_t> out(texels * 4, 0u);
	for (size_t i = 0; i < out.size(); i += 4) {
		out[i] = kNoCell;
		out[i + 2] = std::bit_cast<uint32_t>(-std::numeric_limits<float>::max());
	}
	return out;
}

void LodTerrain::WriteData(const D3D11_BOX* a_box, const void* a_bytes, uint32_t a_rowPitch)
{
	writes->WriteTexture(ORGTerrainVT::Target::LodData, 0, 0, a_box, a_bytes, a_rowPitch);
}

void LodTerrain::WriteConstants()
{
	constantWrites->WriteLodConstants(std::as_bytes(std::span(&cbData, 1)));
}

void LodTerrain::ClearData()
{
	// The quad texels alone: they hold the keys. The vertices are written with a cell's quads.
	constexpr uint32_t width = kCells * 4, height = kCells * 2, row = kCells * kSlotTexels;
	auto texels = UnloadedTexels(static_cast<size_t>(width) * height);
	const D3D11_BOX box{ 0, row, 0, width, row + height, 1 };
	WriteData(&box, texels.data(), width * 16);
}

void LodTerrain::ClearSlot(int32_t x, int32_t y)
{
	const uint32_t slot[2] = { static_cast<uint32_t>(x & (kCells - 1)), static_cast<uint32_t>(y & (kCells - 1)) };
	const auto texels = UnloadedTexels(4 * 2);
	const uint32_t quadRow = kCells * kSlotTexels + slot[1] * 2;
	const D3D11_BOX quadBox{ slot[0] * 4, quadRow, 0, slot[0] * 4 + 4, quadRow + 2, 1 };
	WriteData(&quadBox, texels.data(), 4 * 16);
}

void LodTerrain::Pump()
{
	results.Drain([this](Job&& a_job) {
		inFlight -= std::holds_alternative<CellJob>(a_job) ? 1 : 0;
		ready.push_back(std::move(a_job));
	});
	// Results nobody uploads yet hold the reads back too.
	while (inFlight < kLoadsInFlight && !waiting.empty() && ready.size() < 4 * kLoadsInFlight) {
		const LoadRequest request = waiting.front();
		waiting.pop_front();
		// Its window moved on.
		if (const auto found = cells.find(Key(request.x, request.y)); found == cells.end() || found->second.id != request.id)
			continue;
		++inFlight;
		Post(request);
	}
}

void LodTerrain::Update(const View& a_view)
{
	const bool reread = resetRequested.exchange(false, std::memory_order_relaxed);
	if (reread || a_view.world != world || a_view.worldSpace != worldSpace) {
		world = a_view.world;
		worldSpace = a_view.worldSpace;
		RE::TESWorldSpace* current = worldSpace;
		placed = false;
		cells.clear();
		waiting.clear();
		// Slots are keyed by cell coordinates only, so the previous world's cells would read as this world's
		// until replaced, and a cell with no LAND here never replaces its slot.
		ClearData();
		Post(ResetRequest{ current, reread });
	}

	if (worldSpace) {
		const auto& eye = a_view.eye;
		const int32_t eyeCell[2] = { static_cast<int32_t>(std::floor(eye.x / kCellUnits)), static_cast<int32_t>(std::floor(eye.y / kCellUnits)) };
		if (!placed || std::abs(eyeCell[0] - (corner[0] + kCells / 2)) > kRecentreCells || std::abs(eyeCell[1] - (corner[1] + kCells / 2)) > kRecentreCells) {
			corner[0] = eyeCell[0] - kCells / 2;
			corner[1] = eyeCell[1] - kCells / 2;
			placed = true;
			for (auto it = cells.begin(); it != cells.end();) {
				const int32_t x = static_cast<int16_t>(it->first & 0xFFFF);
				const int32_t y = static_cast<int16_t>(it->first >> 16);
				if (x >= corner[0] && x < corner[0] + kCells && y >= corner[1] && y < corner[1] + kCells) {
					++it;
					continue;
				}
				if (it->second.state == CellState::Loaded) {
					// Its key would stay readable after the worker reuses its palette slices for another cell.
					ClearSlot(x, y);
					Post(ReleaseRequest{ it->second.id });
				}
				it = cells.erase(it);
			}

			// Nearest cells first.
			static const auto order = [] {
				std::vector<std::pair<int32_t, int32_t>> offsets;
				for (int32_t y = 0; y < kCells; ++y)
					for (int32_t x = 0; x < kCells; ++x)
						offsets.emplace_back(x, y);
				std::ranges::sort(offsets, {}, [](const auto& o) {
					const int32_t dx = o.first - kCells / 2, dy = o.second - kCells / 2;
					return dx * dx + dy * dy;
				});
				return offsets;
			}();
			// The cells still waiting are asked for again, in the order of the new window.
			waiting.clear();
			for (const auto& [ox, oy] : order) {
				const int32_t x = corner[0] + ox, y = corner[1] + oy;
				const auto [cell, added] = cells.try_emplace(Key(x, y), CellEntry{ nextId, CellState::Waiting });
				if (added)
					++nextId;
				if (cell->second.state == CellState::Waiting)
					waiting.push_back({ cell->second.id, x, y });
			}
		}

		// Absolute: posAdjust here is not the camera the draws use, which the shader adds itself.
		cbData.Window = float4(static_cast<float>(corner[0] * kCellUnits), static_cast<float>(corner[1] * kCellUnits), 1.0f, LandTilesPerQuad());
		cbData.Cell[0] = corner[0];
		cbData.Cell[1] = corner[1];
	} else {
		cbData.Window.z = 0.0f;
	}
	TakeSeamChanges();
	Pump();

	// In order: a cell's palette slices come before the cell.
	uint32_t cellUploads = 0, paletteUploads = 0;
	while (!ready.empty() && cellUploads < kCellUploadsPerFrame) {
		if (auto* paletteJob = std::get_if<PaletteJob>(&ready.front())) {
			if (paletteUploads++ == kPaletteUploadsPerFrame)
				break;
			Upload(*paletteJob);
		} else {
			Upload(std::get<CellJob>(ready.front()));
			++cellUploads;
		}
		ready.pop_front();
	}
	Pump();
	// After the uploads, whose specular rows go up with them.
	WriteConstants();
}

void LodTerrain::TakeSeamChanges()
{
	const auto now = std::chrono::steady_clock::now();
	for (const auto& quad : LandscapeSeamsFix::GetInstance().TakeChangedQuads())
		seamChanges.emplace_back(now + kSeamBindTime, quad);
	while (!seamChanges.empty() && seamChanges.front().first <= now) {
		const auto& quad = seamChanges.front().second;
		if (worldSpace && quad.worldSpace == worldSpace->GetFormID())
			uploadedCells.emplace_back(quad.x >> 1, quad.y >> 1);
		seamChanges.pop_front();
	}
}

void LodTerrain::Upload(PaletteJob& job)
{
	size_t offset = 0;
	for (uint32_t layer = 0; layer < kPaletteLayers; ++layer) {
		for (uint32_t mip = 0; mip < kPaletteMips; ++mip) {
			const uint32_t blocks = std::max((kPaletteResolution >> mip) / 4, 1u);
			writes->WriteTexture(ORGTerrainVT::Target::LodPalette, mip, job.slice * kPaletteLayers + layer, nullptr, job.pixels.data() + offset, blocks * 16);
			offset += static_cast<size_t>(blocks) * blocks * 16;
		}
	}
	(&cbData.SpecPower[job.slice / 4].x)[job.slice % 4] = job.specularExponent;
	cbData.Pbr[job.slice] = job.pbr;
}

void LodTerrain::Upload(CellJob& job)
{
	const auto found = cells.find(Key(job.x, job.y));
	if (found == cells.end() || found->second.id != job.id || found->second.state == CellState::Loaded) {
		// The window left this cell, or it was requested again since.
		Post(ReleaseRequest{ job.id });
		return;
	}
	found->second.state = CellState::Loaded;
	if (!job.hasLand)
		return;

	const uint32_t slot[2] = { static_cast<uint32_t>(job.x & (kCells - 1)), static_cast<uint32_t>(job.y & (kCells - 1)) };
	// Vertices before the quads: the quad texels carry the key that makes the slot readable.
	const D3D11_BOX vertexBox{ slot[0] * kSlotTexels, slot[1] * kSlotTexels, 0, (slot[0] + 1) * kSlotTexels, (slot[1] + 1) * kSlotTexels, 1 };
	WriteData(&vertexBox, job.vertices.data(), kSlotTexels * 16);
	const uint32_t quadRow = kCells * kSlotTexels + slot[1] * 2;
	const D3D11_BOX quadBox{ slot[0] * 4, quadRow, 0, slot[0] * 4 + 4, quadRow + 2, 1 };
	WriteData(&quadBox, job.quads.data(), 4 * 16);
	uploadedCells.emplace_back(job.x, job.y);
}

std::vector<std::pair<int32_t, int32_t>> LodTerrain::TakeUploadedCells()
{
	return std::exchange(uploadedCells, {});
}

void LodTerrain::Finish(Job a_job)
{
	const bool cell = std::holds_alternative<CellJob>(a_job);
	results.Push(std::move(a_job));
	if (cell && wake)
		wake();
}

void LodTerrain::Run(Request& a_request)
{
	std::visit(Overloaded{
				   [this](const LoadRequest& load) {
					   CellJob job{ load.id, load.x, load.y };
					   try {
						   if (workerWorldSpace) {
							   RegisterQuads(load.x, load.y);
							   if (const auto land = TakeLand(load.x, load.y))
								   job = BuildCell(load, *land, cellRefs[load.id]);
						   }
					   } catch (const std::exception& e) {
						   Release(load.id);
						   job = CellJob{ load.id, load.x, load.y };
						   if (!std::exchange(failureLogged, true))
							   logger::error("[Extended Materials] LOD terrain request failed, its cell keeps the LOD diffuse: {}", e.what());
					   }
					   Finish(std::move(job));
				   },
				   [this](const ReleaseRequest& release) { Release(release.id); },
				   [this](const ResetRequest& reset) {
					   workerWorldSpace = reset.worldSpace;
					   if (reset.reread)
						   LandscapeSeamsFix::GetInstance().ForgetDistant();
					   lands.clear();
					   cellRefs.clear();
					   paletteRefs.fill(0);
				   } },
		a_request);
}

bool LodTerrain::ReadLand(RE::TESWorldSpace* space, int32_t x, int32_t y, LandRecord& out)
{
	auto* files = space->sourceFiles.array;
	if (!files)
		return false;
	// Any file that edits the worldspace may override the cell's LAND; the last one wins, as in game.
	for (auto* file : *files | std::views::reverse) {
		if (!file)
			continue;
		auto [entry, added] = duplicates.try_emplace(file, nullptr);
		if (added) {
			// Kept open for the session: a private handle, never the engine's own.
			auto* duplicate = file->Duplicate();
			if (duplicate && duplicate->OpenTES(RE::NiFile::OpenMode::kReadOnly, false))
				entry->second = duplicate;
			else
				logger::warn("[Extended Materials] LOD terrain cannot open {}; its landscape edits are skipped", file->fileName);
		}
		auto* duplicate = entry->second;
		if (!duplicate || !duplicate->SeekCell(space, x, y) || !duplicate->SeekLandscapeForCurrentCell())
			continue;
		out.heights.fill(kNoHeight);
		ReadLandForm(file, duplicate, out);
		return true;
	}
	return false;
}

const LodTerrain::LandRecord* LodTerrain::PeekLand(int32_t x, int32_t y)
{
	const auto [it, added] = lands.try_emplace(Key(x, y));
	if (added) {
		auto land = std::make_unique<LandRecord>();
		if (ReadLand(workerWorldSpace, x, y, *land))
			it->second = std::move(land);
	}
	return it->second.get();
}

std::unique_ptr<LodTerrain::LandRecord> LodTerrain::TakeLand(int32_t x, int32_t y)
{
	if (!PeekLand(x, y))
		return nullptr;
	return std::move(lands.extract(Key(x, y)).mapped());
}

void LodTerrain::RegisterQuads(int32_t x, int32_t y)
{
	auto& seams = LandscapeSeamsFix::GetInstance();
	if (!seams.IsInstalled())
		return;
	// Bounds the records of cells whose own request never comes: the window moved away, or they lie just outside it.
	if (lands.size() > 2 * kCells * kCells)
		lands.clear();
	const uint32_t space = workerWorldSpace->GetFormID();
	for (int32_t cellY = y - 1; cellY <= y + 1; ++cellY) {
		for (int32_t cellX = x - 1; cellX <= x + 1; ++cellX) {
			if (seams.HasCell(space, cellX, cellY))
				continue;
			if (const auto* land = PeekLand(cellX, cellY))
				seams.AddDistantCell(space, cellX, cellY, land->quads);
		}
	}
}

uint8_t LodTerrain::AcquireLayer(const RE::TESLandTexture* landTexture, std::vector<uint8_t>& acquired)
{
	if (!landTexture)
		return kNoSlice;
	auto* textureSet = Util::ResolveSeasonalSwap(landTexture->textureSet);
	const LayerKey key{ landTexture, textureSet };
	if (const auto found = paletteSlots.find(key); found != paletteSlots.end()) {
		++paletteRefs[found->second];
		acquired.push_back(found->second);
		return found->second;
	}
	if (failedTextures.contains(key))
		return kNoSlice;

	// A slice no loaded cell uses, an empty one first.
	uint32_t slice = kPaletteSize;
	for (uint32_t i = 0; i < kPaletteSize; ++i) {
		if (paletteRefs[i] == 0 && (slice == kPaletteSize || !paletteOwner[i].first))
			slice = i;
		if (slice != kPaletteSize && !paletteOwner[slice].first)
			break;
	}
	// shortcut: a full palette leaves the layer out of the blend; raise kPaletteSize if busy worldspaces show gaps.
	if (slice == kPaletteSize) {
		static bool warned = false;
		if (!std::exchange(warned, true))
			logger::warn("[Extended Materials] LOD terrain palette is full ({} layers); further layers keep the LOD diffuse", kPaletteSize);
		return kNoSlice;
	}

	uint8_t specularExponent = 0;
	float4 pbr;
	auto pixels = DecodeLayer(landTexture, textureSet, specularExponent, pbr);
	if (pixels.empty()) {
		failedTextures.insert(key);
		return kNoSlice;
	}
	if (paletteOwner[slice].first)
		paletteSlots.erase(paletteOwner[slice]);
	paletteOwner[slice] = key;
	paletteSlots[key] = static_cast<uint8_t>(slice);
	paletteRefs[slice] = 1;
	acquired.push_back(static_cast<uint8_t>(slice));
	Finish(PaletteJob{ slice, specularExponent, pbr, std::move(pixels) });
	return static_cast<uint8_t>(slice);
}

void LodTerrain::Release(uint64_t id)
{
	const auto found = cellRefs.find(id);
	if (found == cellRefs.end())
		return;
	for (const uint8_t slice : found->second) {
		if (paletteRefs[slice] > 0)
			--paletteRefs[slice];
	}
	cellRefs.erase(found);
}

LodTerrain::CellJob LodTerrain::BuildCell(const LoadRequest& request, const LandRecord& land, std::vector<uint8_t>& acquired)
{
	CellJob job{ request.id, request.x, request.y, true };
	job.vertices.assign(static_cast<size_t>(kSlotTexels) * kSlotTexels * 4, 0u);

	auto& seams = LandscapeSeamsFix::GetInstance();
	for (uint32_t q = 0; q < 4; ++q) {
		const uint32_t qx = q & 1, qy = q >> 1;
		const auto& quad = land.quads[q];
		const auto blend = seams.HealDistant({ workerWorldSpace->GetFormID(), request.x * 2 + static_cast<int32_t>(qx), request.y * 2 + static_cast<int32_t>(qy) }, quad);

		std::array<uint32_t, kLayers> slices;
		std::array<uint32_t, kLayers> ids;
		for (uint32_t layer = 0; layer < kLayers; ++layer) {
			const bool drawn = std::ranges::any_of(blend.weights[layer], [](uint8_t weight) { return weight != 0; });
			slices[layer] = drawn ? AcquireLayer(blend.layers[layer], acquired) : kNoSlice;
			// Without the seams fix loaded land has no ids either (LandscapeSeams.hlsli).
			ids[layer] = seams.IsInstalled() ? blend.layerIds[layer] : layer;
		}

		for (uint32_t row = 0; row < kQuadVertices; ++row) {
			for (uint32_t column = 0; column < kQuadVertices; ++column) {
				const uint32_t vertex = row * kQuadVertices + column;
				// 8 bits a channel: normalized by its largest one, a coarser near-black grey turns green.
				uint32_t rgb = 0xFFFFFF;
				if (land.hasColors) {
					const size_t colorIndex = ((qy * 16 + row) * 33 + qx * 16 + column) * 3;
					rgb = land.colors[colorIndex] | (land.colors[colorIndex + 1] << 8) | (land.colors[colorIndex + 2] << 16);
				}

				const size_t texel = ((qy * kQuadVertices + row) * kSlotTexels + qx * kQuadVertices + column) * 4;
				for (uint32_t layer = 0; layer < kLayers; ++layer)
					job.vertices[texel + layer / 4] |= static_cast<uint32_t>(blend.weights[layer][vertex]) << (layer % 4 * 8);
				job.vertices[texel + 2] = std::bit_cast<uint32_t>(land.heights[(qy * 16 + row) * 33 + qx * 16 + column]);
				job.vertices[texel + 3] = rgb;
			}
		}

		const size_t quadTexel = (qy * 4 + qx * 2) * 4;
		// Slices, then ids around the key: the layout ExtendedMaterialsLodTerrain.hlsli documents.
		for (uint32_t layer = 0; layer < kLayers; ++layer)
			job.quads[quadTexel + layer / 4] |= slices[layer] << (layer % 4 * 8);
		job.quads[quadTexel + 2] = ids[0] | (ids[1] << 16);
		job.quads[quadTexel + 3] = ids[2] | (ids[3] << 16);
		job.quads[quadTexel + 4] = Key(request.x, request.y);
		job.quads[quadTexel + 5] = ids[4] | (ids[5] << 16);
		job.quads[quadTexel + 6] = ids[6] | (ids[7] << 16);
		const bool displaced = !quad.pbr && std::ranges::any_of(quad.slots, [](const auto* texture) { return globals::features::terrainHelper.GetDisplacementSet(texture) != nullptr; });
		job.quads[quadTexel + 7] = (quad.pbr ? kQuadPbr : 0) | (displaced ? kQuadDisplaced : 0);
	}
	return job;
}
