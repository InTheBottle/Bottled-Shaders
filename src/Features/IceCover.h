#pragma once

#include "Feature.h"
#include "RenderGraph/Frame/Declare.h"
#include "Utils/Game.h"

#include <mutex>
#include <shared_mutex>
#include <thread>

namespace IceBake
{
	struct Tile;
}

namespace RenderGraph
{
	class TextureUploads;
}

// C4324: the 16-byte-aligned PerFrame member requires padding in IceCover.
#pragma warning(push)
#pragma warning(disable: 4324)

// frozen lakes and river banks, owned and driven by Snow Cover
struct IceCover
{
private:
	static constexpr uint32_t MAX_LAKES = 16;
	static constexpr uint32_t MAX_STAMPS = 32;
	static constexpr uint32_t MAX_FIRES = 64;
	static constexpr int32_t BREAK_MAP_SIZE = 512;
	static constexpr float BREAK_TEXEL_SIZE = 16.0f;
	// the break map is uploaded in tiles of this size, one bit each
	static constexpr int32_t BREAK_TILE_SIZE = 64;
	static constexpr uint32_t LAND_CELL_VERTICES = 32;
	// a cell's share of the land map, its far edge is the next cell's first row
	static constexpr uint32_t LAND_BLOCK_TEXELS = 128;
	static constexpr uint32_t MAX_LAND_BLOCKS = 256;
	// four quads of 17 by 17 heights above a base, the base last (TESObjectLAND::LoadedLandData)
	static constexpr uint32_t LAND_CELL_HEIGHTS = 4 * 289 + 1;
	static constexpr uint32_t MAX_FOOTINGS = 64;

public:
	/** @brief The textures' published ids. */
	static constexpr std::string_view PLACED_WATER_ID = "IceCover::PlacedWater";
	static constexpr std::string_view LAND_VERTICES_ID = "IceCover::LandVertices";
	static constexpr std::string_view BREAK_MAP_ID = "IceCover::BreakMap";
	static constexpr std::string_view DETAIL_ID = "IceCover::Detail";

	struct Settings
	{
		bool Enabled = true;
		bool Rivers = true;
		float ShoreDepth = 128.0f;
		float RefreezeHours = 6.0f;
		float Opacity = 0.6f;
	};

	struct alignas(16) PerFrame
	{
		uint LakeCount = 0;
		float Hours = 0.0f;
		float RefreezeHours = 1.0f;
		float Opacity = 0.0f;

		int32_t Origin[2]{};
		int32_t LandOrigin[2]{};

		uint LandSize = 0;
		// distant water freezes from the seasonal snow line, the sea never does
		uint FarIce = 0;
		float SeaHeight = 0.0f;
		float IceAltitude = 0.0f;

		// one bit per land map block, set once the block holds the cell the grid has there
		uint ValidBlocks[MAX_LAND_BLOCKS / 32]{};

		float4 LakeBounds[MAX_LAKES]{};
		float4 LakeHeights[MAX_LAKES / 4]{};
		// river shelf depth, below zero a still lake that freezes over
		float4 LakeShelves[MAX_LAKES / 4]{};
		// how far the lake's water reaches above and below its height
		float4 LakeLevels[MAX_LAKES / 4]{};
	};
	static_assert(sizeof(PerFrame) == 48 + MAX_LAND_BLOCKS / 8 + 16 * MAX_LAKES + 12 * MAX_LAKES);

	Settings settings;

	/** @brief The captured frame's frozen lakes and map origins, or zeros. Render side. */
	PerFrame GetCommonBufferData() const;
	/** @brief Advances the ice and returns what the shaders read of it. Game thread. */
	const PerFrame& UpdateFrame();
	/** @brief Height of the frozen surface at (x, y) for water at about z, or nothing where there is no solid ice. */
	std::optional<float> GetIceHeight(float a_x, float a_y, float a_z) const;

	/** @brief Queues a fire hit; it breaks the ice when it lands on a frozen lake, or where its flight crossed one. */
	void QueueFire(const RE::NiPoint3& a_position, const RE::NiPoint3& a_velocity, float a_radius);

	/** @brief Makes and publishes the textures and declares the client that uploads into them. */
	void SetupResources();
	void PostPostLoad();
	/** @brief Bakes the ice art on a worker at the main menu, so no frame in game waits on it. */
	void DataLoaded();
	/** @brief Holes are not saved, so a load starts with whole ice. */
	void GameLoaded();
	/** @brief Nothing freezes any more: takes no more fires and lifts the floors. Game thread. */
	void Stop();
	/** @brief Lets go of the world's water shapes and floors. Main thread. */
	void LeaveWorld();

	void DrawSettings();
	void LoadSettings(const json& a_json);
	void SaveSettings(json& o_json);
	void RestoreDefaultSettings();

	std::atomic<bool> gathering{ false };
	std::atomic<bool> landDirty{ true };

private:
	struct Hooks;

	struct Lake
	{
		float4 bounds;
		float height = 0.0f;
		float distanceSq = 0.0f;
		float shelf = -1.0f;
		float level = 0.0f;
		// still frozen at the height of summer, a snowy region whose ice never breaks
		bool permanent = false;
	};

	// flat placed water, cell water is already known to the shaders
	struct WaterBox
	{
		float4 bounds;
		float height = 0.0f;
		float level = 0.0f;

		bool operator==(const WaterBox&) const = default;
	};

	// a placed water object and the flat boxes its multibounds gave, its triangles trace the water the snow fades under
	struct WaterMesh
	{
		RE::NiPointer<RE::BSTriShape> shape;  // holder: IceCover.Water
		size_t firstBox = 0;
		size_t boxCount = 0;
	};

	// a placed water object as the land map traced it, with the transform its cells were built with
	struct LandMesh
	{
		RE::NiPointer<RE::BSTriShape> shape;  // holder: IceCover.Water
		float4 bounds;
		RE::NiTransform world;
		// its triangles' corners in its own space, read the first time it is traced
		std::vector<RE::NiPoint3> corners;
		bool read = false;
		// the boxes its multibounds gave, traced where the engine holds no vertices for it
		std::vector<WaterBox> boxes;
	};

	// a cell's heights as the engine stores them, copied when its land loads
	using CellHeights = std::array<float, LAND_CELL_HEIGHTS>;

	// where an actor was probed and what the ice there showed
	struct Footing
	{
		RE::FormID actor = 0;
		float x = 0.0f;
		float y = 0.0f;
		float height = 0.0f;
		bool solid = false;
		// run time in ms when it was probed
		uint32_t time = 0;
	};

	// zero velocity for a blast that starts where it is
	struct Fire
	{
		RE::NiPoint3 position;
		RE::NiPoint3 velocity;
		float radius = 0.0f;
	};

	// a box of ice under an actor standing on whole ice, the shape outlives the body that uses it
	struct Floor
	{
		RE::NiPointer<RE::bhkShape> shape;     // holder: IceCover.Floors
		RE::NiPointer<RE::bhkRigidBody> body;  // holder: IceCover.Floors
	};

	void PruneCells(const RE::Calendar& a_calendar);
	void GatherLakes(RE::TESWaterSystem& a_waterSystem, const RE::NiPoint3& a_eye, bool a_freeze);
	void AddLake(const WaterBox& a_box, const RE::NiPoint3& a_eye, bool a_river, float a_snow, float a_summer);
	bool IsOnIce(const Lake& a_lake, float a_x, float a_y, float a_shelfScale) const;
	void UpdateLand();
	void ResetLand(RE::TESWorldSpace* a_worldSpace);
	void AssignSlots();
	void UpdateLandMeshes();
	void CheckLandCells();
	uint32_t LandSlot(int32_t a_x, int32_t a_y) const;
	void MarkCell(int32_t a_x, int32_t a_y);
	void MarkCellsAround(int32_t a_x, int32_t a_y);
	void MarkCellsUnder(const float4& a_bounds);
	void BuildCells();
	void BuildCell(int32_t a_x, int32_t a_y);
	float RingHeight(int32_t a_cellX, int32_t a_cellY, int32_t a_column, int32_t a_row) const;
	static void ReadMesh(LandMesh& a_mesh);
	void GatherActors(const RE::NiPoint3& a_eye);
	void AddActor(RE::Actor* a_actor, const RE::NiPoint3& a_eye);
	void DrainFires();
	const Lake* FindLake(float a_x, float a_y, float a_z) const;
	RE::NiPoint3 GetFireHit(const Fire& a_fire) const;
	void AddFooting(const RE::Actor& a_actor, const Lake& a_lake, const RE::NiPoint3& a_position);
	void AddStamp(float a_x, float a_y, float a_radius, float a_strength);
	void Crack(const RE::NiPoint3& a_position);
	void UpdateBreakMap();
	void ScrollBreakMap();
	void ApplyStamps();
	void QueueBreakTiles();
	float2 DecodeBreak(int32_t a_x, int32_t a_y) const;
	float SampleBreak(float a_x, float a_y) const;
	bool IsOpenShelf(float a_x, float a_y, float a_seed, const Lake& a_lake) const;
	bool IsSolid(const Lake& a_lake, float a_x, float a_y) const;
	void HoldFootings();
	void ClearFootings();
	void QueueFloors();
	void UpdateFloors();
	void RemoveFloor(RE::FormID a_actor);
	void BakeDetail();

	PerFrame perFrame{};
	float lastHour = -1.0f;
	// outside the peak winter months ice away from the snowy regions is too thin to stand on
	bool peakWinter = false;
	bool clearBreakMap = true;
	RE::TESWorldSpace* lastWorldSpace = nullptr;
	int32_t previousOrigin[2]{};
	std::vector<Lake> lakes;
	std::vector<float4> stamps;
	std::unordered_map<uint64_t, float> brokenCells;
	uint32_t cracksThisFrame = 0;
	uint32_t lastLakeCrack = 0;
	std::vector<Fire> fires;
	std::mutex fireLock;
	// the minute a spot broke in the high 24 bits, hit strength in the low 8, 0 is whole ice, wrapped around the world
	std::vector<uint32_t> breakMap;
	uint64_t dirtyBreakTiles = 0;
	// each stamped texel's strongest hole and crack this frame
	std::vector<float2> breakHits;
	std::vector<uint32_t> hitTexels;
	std::vector<WaterBox> waterBoxes;
	std::vector<WaterMesh> waterMeshes;
	std::vector<LandMesh> landMeshes;
	Util::ExteriorGrid landGrid{};
	RE::TESWorldSpace* landWorldSpace = nullptr;
	// per map block: the cell it holds, the land data last read there, whether it needs a new build
	std::vector<std::array<int32_t, 2>> slotCells;
	std::vector<const void*> landCells;
	std::vector<uint8_t> dirtyCells;
	bool cellsDirty = false;
	// every loaded cell's heights, one entry to a map block
	std::vector<CellHeights> cellHeights;
	// the widest grid the textures hold
	uint32_t maxGridWidth = 0;
	std::shared_ptr<RenderGraph::TextureUploads> uploads;
	std::vector<std::unique_ptr<GraphResources::Texture2D>> graphTextures;
	RenderGraph::Frame::DeclaredClient client;
	std::jthread bakeThread;
	// set once the tile's upload is queued
	std::atomic<std::shared_ptr<const IceBake::Tile>> tile;
	std::vector<Footing> footings;
	// who stands on whole ice, the floors follow them on the main thread
	std::unordered_map<RE::FormID, Footing> held;
	std::shared_mutex heldLock;
	// main thread only
	std::unordered_map<RE::FormID, Floor> floors;
	std::atomic<bool> floorQueued{ false };
	std::atomic<bool> hasFloors{ false };
};

#pragma warning(pop)
