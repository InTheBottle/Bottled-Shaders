#pragma once

#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include "EngineFixes/LandscapeSeamsFix.h"
#include "ORGTerrainVT.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/Async/Lanes.h"

/**
 * @brief LAND layers and heights of a toroidal window of cells around the camera, which the RVT bakes under LOD
 * land (TerrainVTLodBake.ps.hlsl) and objects blend into the ground by (ExtendedMaterialsLodTerrain.hlsli). A lane on the
 * blocking threads reads LAND, blends it across quad borders (LandscapeSeamsFix) and decodes layers to 512^2. Everything else
 * is the owner's, TerrainPages' lane.
 */
class LodTerrain
{
public:
	static constexpr int32_t kCells = 32;  // EM_LOD_TERRAIN_CELLS, a power of two
	static constexpr uint32_t kQuadVertices = 17;
	static constexpr uint32_t kSlotTexels = 2 * kQuadVertices;
	static constexpr uint32_t kLayers = LandscapeSeamsFix::MaxLayers;  // EM_TERRAIN_LAYERS
	static constexpr uint32_t kPaletteSize = 128;
	static constexpr uint32_t kPaletteResolution = 512;  // EM_LOD_TERRAIN_PALETTE_TEXELS
	static constexpr uint32_t kPaletteMips = 10;
	/// BC3: the diffuse alpha is a height and the normal's a gloss, which both need its alpha block.
	static constexpr DXGI_FORMAT kPaletteFormat = DXGI_FORMAT_BC3_UNORM;
	/// Array slices per palette slice: the layer's diffuse, then its normal map.
	static constexpr uint32_t kPaletteLayers = 2;
	/// Finished jobs uploaded an update: cells are 26 KB, palette slices 700 KB, and together they fit TerrainPages' kContentStagingBytes.
	static constexpr uint32_t kCellUploadsPerFrame = 8;
	static constexpr uint32_t kPaletteUploadsPerFrame = 1;
	/// Time a loaded quad's changed blend gets to reach its draws before the pages over it bake again: its textures bind first.
	static constexpr std::chrono::milliseconds kSeamBindTime{ 1000 };
	/// Cells the reading lane has at a time. The rest wait here, so other blocking work gets its turn and a window move drops them.
	static constexpr uint32_t kLoadsInFlight = 8;
	/// Camera distance in cells from the window centre that moves the window.
	static constexpr int32_t kRecentreCells = 4;  // With kCells, bounds EM_LOD_TERRAIN_SNAP_CELLS + EM_LOD_TERRAIN_SNAP_FADE_CELLS in ExtendedMaterialsLodTerrain.hlsli

	/**
	 * @brief Starts the reading lane. The data and the palette go to a_writes and the constants to a_constants. a_wake runs on that
	 * lane when a result is in.
	 */
	void SetupGraph(ORGTerrainVT::Writes& a_writes, ORGTerrainVT::Writes& a_constants, std::function<void()> a_wake);

	/** @brief What the window follows. */
	struct View
	{
		RE::TESWorldSpace* worldSpace = nullptr;  // CurrentLandWorldSpace()
		uint64_t world = 0;                       // moves with every change of worldSpace, also when it comes back
		float3 eye{};
	};

	/** @brief The render thread's view now. a_world is the caller's count of worldspace changes. */
	static View CurrentView(uint64_t a_world);

	/** @brief Moves the window with the camera, queues the cells it gains, uploads finished work. The owner, once a frame. */
	void Update(const View& a_view);

	/** @brief Any thread. Makes the next Update reread every cell, as when the worldspace changes. */
	void RequestReset() { resetRequested.store(true, std::memory_order_relaxed); }

	/** @brief Hands the reading lane its next cells and collects its results, without uploading them. The owner. */
	void Pump();

	/**
	 * @brief The worldspace whose LAND the player's exterior cell uses (parents that share land data), or null indoors,
	 * as Extended Materials' snapshot block captured it.
	 */
	static RE::TESWorldSpace* CurrentLandWorldSpace();

	/** @brief The absolute cells whose LAND data finished uploading, or whose loaded land blends anew, since the last call. */
	std::vector<std::pair<int32_t, int32_t>> TakeUploadedCells();

	/// The constants: LodTerrain in ExtendedMaterialsLodTerrain.hlsli, and the bindless builds' rows of LodTerrainConstants.
	struct alignas(16) WindowCB
	{
		float4 Window;  // xy: window corner (absolute world units), z: 1 when the window holds data, w: layer UV tiles across a quad
		int32_t Cell[4];
		float4 VTBakeRect;                   // terrain virtual texture bake: xy world minimum of the tile (border included), zw its size
		float4 VTBakeEyeRect;                // VTBakeRect with xy minus the camera
		float4 CameraPosAdjust;              // the draws' camera offset, for LOD land's vertex shader; w: 1 to snap LOD land
		float4 SpecPower[kPaletteSize / 4];  // specular power of palette slice s in [s / 4][s % 4]
		float4 Pbr[kPaletteSize];            // TruePBR palette slice s: its RMAOS map's mean times (roughness scale, 1, 1, specular level); 0 for a legacy set
	};
	STATIC_ASSERT_ALIGNAS_16(WindowCB);

	/**
	 * @brief `texels` unloaded data texels. Zero weights: an unfilled slot blends nothing and keeps the LOD diffuse. Its elevation
	 * is the no-heights sentinel: cell (0, 0) matches the zero key before its upload, and must not read as ground at z 0.
	 */
	static std::vector<uint32_t> UnloadedTexels(size_t texels);

private:
	struct LoadRequest
	{
		uint64_t id;
		int32_t x, y;
	};
	struct ReleaseRequest
	{
		uint64_t id;
	};
	struct ResetRequest
	{
		RE::TESWorldSpace* worldSpace;
		bool reread;  // RequestReset, not a new worldspace
	};
	using Request = std::variant<LoadRequest, ReleaseRequest, ResetRequest>;

	/// A palette slice to upload: per palette layer, kPaletteMips mips of kPaletteFormat blocks, largest first.
	struct PaletteJob
	{
		uint32_t slice;
		uint8_t specularExponent;
		float4 pbr;
		std::vector<uint8_t> pixels;
	};
	/// A cell's texels: kSlotTexels^2 vertex texels and 2x2 quads of two texels each, as the shader reads them.
	struct CellJob
	{
		uint64_t id;
		int32_t x, y;
		bool hasLand = false;
		std::vector<uint32_t> vertices;  // uint4 per texel
		std::array<uint32_t, 32> quads{};
	};
	using Job = std::variant<PaletteJob, CellJob>;
	/// A land texture and its texture set after any seasonal swap, so a new season decodes anew.
	using LayerKey = std::pair<const RE::TESLandTexture*, const RE::BGSTextureSet*>;

	/// The LAND record of one cell.
	struct LandRecord
	{
		std::array<LandscapeSeamsFix::Quad, 4> quads;  // south-west, south-east, north-west, north-east
		std::array<uint8_t, 33 * 33 * 3> colors{};
		bool hasColors = false;
		/// VHGT heights, world units, row 0 south; kNoHeight without a VHGT.
		std::array<float, 33 * 33> heights{};
	};

	/// Elevation of a vertex whose cell has no heights; the shader reads anything this low as no ground.
	static constexpr float kNoHeight = -1e38f;

	enum class CellState
	{
		Waiting,  // for the reading lane, or on it
		Loaded,
	};
	struct CellEntry
	{
		uint64_t id;
		CellState state;
	};

	/** @brief The reading lane's work on one request. */
	void Run(Request& a_request);
	void StartLane();
	void Finish(Job a_job);
	bool ReadLand(RE::TESWorldSpace* worldSpace, int32_t x, int32_t y, LandRecord& out);
	/** @brief Cell (x, y)'s LAND of the reading lane's worldspace, or nullptr when it has none; kept until TakeLand. */
	const LandRecord* PeekLand(int32_t x, int32_t y);
	std::unique_ptr<LandRecord> TakeLand(int32_t x, int32_t y);
	/** @brief Registers the quads that decide how cell (x, y) blends: its own and its eight neighbours'. */
	void RegisterQuads(int32_t x, int32_t y);
	uint8_t AcquireLayer(const RE::TESLandTexture* landTexture, std::vector<uint8_t>& acquired);
	void Release(uint64_t id);
	CellJob BuildCell(const LoadRequest& request, const LandRecord& land, std::vector<uint8_t>& acquired);

	void Post(Request request);
	void Upload(PaletteJob& job);
	void Upload(CellJob& job);
	/** @brief Makes every data slot unreadable: a key no cell has. */
	void ClearData();
	/** @brief Resets cell (x, y)'s data slot to unloaded. */
	void ClearSlot(int32_t x, int32_t y);
	/** @brief Writes a box of the data texture (the whole of it when a_box is null). */
	void WriteData(const D3D11_BOX* a_box, const void* a_bytes, uint32_t a_rowPitch);
	/** @brief Sends cbData to ORGTerrainVT. */
	void WriteConstants();
	/** @brief Lists the cells of loaded quads whose blend changed kSeamBindTime ago. */
	void TakeSeamChanges();
	static uint32_t Key(int32_t x, int32_t y) { return (static_cast<uint32_t>(x) & 0xFFFF) | (static_cast<uint32_t>(y) << 16); }

	// ORGTerrainVT holds the GPU side.
	ORGTerrainVT::Writes *writes = nullptr, *constantWrites = nullptr;
	std::function<void()> wake;
	std::atomic<bool> resetRequested{ false };

	// The owner's.
	uint64_t world = 0;
	RE::TESWorldSpace* worldSpace = nullptr;
	int32_t corner[2]{};
	bool placed = false;
	uint64_t nextId = 1;
	std::unordered_map<uint32_t, CellEntry> cells;
	std::vector<std::pair<int32_t, int32_t>> uploadedCells;
	std::deque<std::pair<std::chrono::steady_clock::time_point, LandscapeSeamsFix::QuadKey>> seamChanges;
	WindowCB cbData{};
	std::deque<LoadRequest> waiting;  // cells to read, nearest first
	std::deque<Job> ready;            // results to upload, in order
	uint32_t inFlight = 0;

	// From the reading lane to the owner. A cell's palette slices come before the cell.
	RenderGraph::Frame::EventQueue<Job, 256> results;

	// The reading lane's.
	RE::TESWorldSpace* workerWorldSpace = nullptr;
	std::unordered_map<RE::TESFile*, RE::TESFile*> duplicates;
	/// LAND read for a neighbour ahead of the cell's own request; null where a cell has none.
	std::unordered_map<uint32_t, std::unique_ptr<LandRecord>> lands;
	std::array<uint32_t, kPaletteSize> paletteRefs{};
	std::array<LayerKey, kPaletteSize> paletteOwner{};
	std::map<LayerKey, uint8_t> paletteSlots;
	std::set<LayerKey> failedTextures;
	bool failureLogged = false;

	std::unordered_map<uint64_t, std::vector<uint8_t>> cellRefs;

	// Last: it stops before what it uses goes.
	std::unique_ptr<RenderGraph::Frame::JobLane<Request>> lane;
};
