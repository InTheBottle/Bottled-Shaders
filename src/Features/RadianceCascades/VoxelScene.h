#pragma once

#include "Buffer.h"
#include "Features/RadianceCascades/VoxelModels.h"

#include <deque>
#include <memory>
#include <unordered_map>

/// World-space voxel clipmap of the loaded static meshes and, on the far levels, the worldspace's terrain and object LOD: each unique model is voxelized once and stamped per instance, landscape is voxelized from its triangles.
class VoxelScene
{
public:
	static constexpr uint kLevels = 6;           ///< Mirrors Voxel.hlsli.
	static constexpr uint kFirstLODLevel = 4;    ///< LOD meshes fill this level and coarser ones.
	static constexpr int kDim = 64;              ///< Voxels per axis per level; mirrors Voxel.hlsli.
	static constexpr float kVoxelSize0 = 32.0f;  ///< Game units per level-0 voxel; mirrors Voxel.hlsli.
	static constexpr uint kMaxEmitters = 8;      ///< Mirrors Voxel.hlsli.

	struct Stats
	{
		size_t meshes = 0;
		size_t lodMeshes = 0;
		size_t jobs = 0;
		size_t textures = 0;
		size_t items = 0;
		size_t triangles = 0;
		size_t stamps = 0;
		size_t entries = 0;
		size_t models = 0;
		size_t modelsPending = 0;
		size_t poolEntries = 0;
		size_t emitters = 0;
		size_t treeBlocks = 0;
		size_t lodTrees = 0;
	};

	/** @brief Creates the clipmap textures and work buffers. */
	void SetupResources();
	/** @brief Compiles the voxel shaders; the scene stays empty while one is missing. */
	void CompileShaders();
	/** @brief Whether the shaders compiled and the resources exist. */
	bool Ready() const;
	/** @brief Gathers the loaded meshes, scrolls the clipmap with the camera, voxelizes this frame's share of the pending work and relights one slab. */
	void Update();
	/** @brief Drops every mesh, texture average and voxel; the next Update starts over. */
	void Reset();
	/** @brief Renders the debug view from the camera this frame. */
	void DrawDebugView(uint a_mode, bool a_behind);

	/** @brief Whether the clipmap has been filled since the last reset or jump past a level's window, so the cascades can trace it. */
	bool Active() const { return Ready() && valid && filled; }
	/** @brief Sets the share of the game's ambient that lights the voxels; mirrors the cascades' AmbientBounce. */
	void SetAmbientScale(float a_scale) { cbData.AmbientScale = a_scale; }
	/** @brief Sets the share of the voxels' own gathered light that bounces again; mirrors the cascades' multi-bounce on the screen radiance. */
	void SetBounce(float a_bounce) { cbData.Bounce = a_bounce; }
	/** @brief Constant buffer holding the level windows (VoxelCB), as the last Update left it. */
	ID3D11Buffer* GetCB() const { return cb ? cb->CB() : nullptr; }
	ID3D11ShaderResourceView* GetGeometrySRV() const { return geometry ? geometry->srv.get() : nullptr; }
	ID3D11ShaderResourceView* GetRadianceSRV() const { return radiance ? radiance->srv.get() : nullptr; }
	ID3D11ShaderResourceView* GetAveragesSRV() const { return averages ? averages->srv.get() : nullptr; }

	Texture2D* GetDebugTexture() const { return debugTexture.get(); }
	const Stats& GetStats() const { return stats; }

private:
	struct Mesh
	{
		RE::NiPointer<RE::BSTriShape> shape;
		RE::NiTransform world;
		RE::NiPoint3 center;
		float radius = 0.0f;
		const void* model = nullptr;  ///< Key of the cached model; null for landscape, which always takes the triangle path.
		bool lod = false;
		bool prebuilt = false;  ///< Cells built here and stored with VoxelModels::Submit, with no triangles behind them.
		TriShapeRef data;  ///< Keeps vertexBuffer and indexBuffer alive after the shape drops or swaps them.
		ID3D11Buffer* vertexBuffer = nullptr;
		ID3D11Buffer* indexBuffer = nullptr;
		uint vertexBytes = 0;
		uint indexBytes = 0;
		uint triangleCount = 0;
		uint stride = 0;
		uint flags = 0;
		uint uvOffset = 0;
		uint colorOffset = 0;
		uint landOffset = 0;
		uint normalOffset = 0;
		std::array<RE::NiPointer<RE::NiSourceTexture>, 6> textures;
		float3 emissive{ 0.0f, 0.0f, 0.0f };
	};

	struct Job
	{
		uint level = 0;
		std::array<int, 3> lo{};
		std::array<int, 3> hi{};
		bool started = false;
		bool scroll = false;
		std::vector<std::shared_ptr<const Mesh>> meshes;
		size_t next = 0;
	};

	struct Addition
	{
		std::shared_ptr<const Mesh> mesh;
		uint level = 0;
	};

	struct Batch
	{
		std::unordered_map<const RE::BSTriShape*, std::pair<uint, uint>> staged;
		uint vertexCursor = 0;
		uint indexCursor = 0;
		uint triangleStart = 0;
		uint entryStart = 0;
		size_t triangleBudget = 0;
		size_t entryBudget = 0;
		uint textureBudget = 0;
	};

	enum class Emit
	{
		Emitted,
		Skipped,
		Stalled
	};

	/// Mirrors VoxelCB in Voxel.hlsli.
	struct VoxelCB
	{
		int LevelOrigin[kLevels][4];
		int ClearMin[4];
		int ClearMax[4];
		uint ItemCount;
		uint WorkCount;
		uint TextureSlot;
		uint DebugMode;
		float DebugNDCToViewMul[2];
		float DebugNDCToViewAdd[2];
		uint DebugSize[2];
		uint DebugBehind;
		float AmbientScale;
		uint LightPeriod;
		uint LightFreshPeriod;
		uint LightCount;
		uint LightFlags;
		float EmitterSphere[kMaxEmitters][4];
		float EmitterColor[kMaxEmitters][4];
		uint EmitterCount;
		uint LightFrame;
		float LightBlend;
		float Bounce;
		float EmitterWeight[kMaxEmitters];
		float TraceCamera[4];
		float EmitterGain[kMaxEmitters];
	};
	static_assert(sizeof(VoxelCB) % 16 == 0);

	/// Mirrors VoxelItem in VoxelizeCS.hlsl.
	struct Item
	{
		float transform[3][4];
		int boxMin[4];
		int boxMax[4];
		uint vertexOffset;
		uint indexOffset;
		uint stride;
		uint flags;
		uint uvOffset;
		uint colorOffset;
		uint landOffset;
		uint triangleStart;
		uint triangleCount;
		uint normalOffset;
		uint thumbSlot;
		uint pad;
		uint textureSlots[4];
		float emissive[4];
	};
	static_assert(sizeof(Item) == 160);

	/// Mirrors StampItem in VoxelStampCS.hlsl.
	struct StampItem
	{
		float transform[3][4];
		int boxMin[4];
		int boxMax[4];
		float origin[4];
		uint entryOffset;
		uint entryStart;
		uint entryCount;
		uint flags;
		uint diffuseSlot;
		uint glowSlot;
		uint thumbSlot;
		uint pad;
		float emissive[4];
	};
	static_assert(sizeof(StampItem) == 144);

	void Gather();
	/// Picks the glowing meshes that light the camera's surroundings most as sphere emitters that light the voxels and are sampled directly by the cascades.
	void SelectEmitters();
	void WriteEmitters();
	/// Texture slots of one per-texture GPU table, filled by one compute pass per texture.
	struct SlotTable
	{
		std::unordered_map<RE::NiSourceTexture*, uint16_t> slots;
		std::vector<uint16_t> free;
	};

	/// A billboard tree LOD block's visible trees as one prebuilt model of forest cells at the LOD levels.
	struct TreeBlock
	{
		std::unique_ptr<char> key;  ///< Model key unique to this record for its lifetime.
		uint64_t signature = 0;
		std::shared_ptr<const Mesh> mesh;
		size_t trees = 0;
		bool seen = false;
	};

	void GatherTreeLOD(std::unordered_map<RE::BSTriShape*, std::shared_ptr<const Mesh>>& a_found);
	void AddTreeBlock(RE::BGSDistantTreeBlock& a_block, std::unordered_map<RE::BSTriShape*, std::shared_ptr<const Mesh>>& a_found);
	void Visit(RE::NiAVObject* a_object, int a_depth, bool a_lod, std::unordered_map<RE::BSTriShape*, std::shared_ptr<const Mesh>>& a_found, const RE::NiTransform* a_parentWorld = nullptr);
	std::shared_ptr<const Mesh> MakeMesh(RE::BSTriShape& a_shape, bool a_lod, const RE::NiTransform* a_world = nullptr) const;
	bool Qualifies(const Mesh& a_mesh, uint a_level) const;
	bool IsSubVoxel(const Mesh& a_mesh, uint a_level) const;
	bool JobFits(const Job& a_job, const Batch& a_batch) const;
	bool BoundsBox(const Mesh& a_mesh, uint a_level, std::array<int, 3>& o_lo, std::array<int, 3>& o_hi) const;
	void MarkDirty(const Mesh& a_mesh);
	void AddJob(uint a_level, const std::array<int, 3>& a_lo, const std::array<int, 3>& a_hi, bool a_scroll);
	void Scroll(const RE::NiPoint3& a_camera);
	void Clear(uint a_level, const std::array<int, 3>& a_lo, const std::array<int, 3>& a_hi, bool a_radiance);
	bool TextureSlot(RE::NiSourceTexture* a_texture, SlotTable& a_table, ID3D11ComputeShader* a_shader, Buffer& a_output, uint a_groups, uint& o_slot, uint& a_budget);
	void PruneTextures();
	void Voxelize();
	Emit EmitMesh(const Mesh& a_mesh, uint a_level, const std::array<int, 3>& a_lo, const std::array<int, 3>& a_hi, Batch& a_batch);
	Emit EmitSubVoxel(const Mesh& a_mesh, uint a_level, const std::array<int, 3>& a_lo, const std::array<int, 3>& a_hi, Batch& a_batch);
	void Dispatch(uint a_triangles, uint a_entries);
	void Light();
	void BindClipmap(bool a_writable);
	void Unbind();

	winrt::com_ptr<ID3D11ComputeShader> clearCS;
	winrt::com_ptr<ID3D11ComputeShader> averageCS;
	winrt::com_ptr<ID3D11ComputeShader> thumbCS;
	winrt::com_ptr<ID3D11ComputeShader> voxelizeCS;
	winrt::com_ptr<ID3D11ComputeShader> stampCS;
	winrt::com_ptr<ID3D11ComputeShader> lightCS;
	winrt::com_ptr<ID3D11ComputeShader> debugCS;
	eastl::unique_ptr<ConstantBuffer> cb;
	winrt::com_ptr<ID3D11SamplerState> linearSampler;
	eastl::unique_ptr<Texture3D> geometry;
	eastl::unique_ptr<Texture3D> albedo;
	eastl::unique_ptr<Texture3D> emissive;
	eastl::unique_ptr<Texture3D> radiance;
	eastl::unique_ptr<Buffer> averages;
	eastl::unique_ptr<Buffer> thumbs;
	eastl::unique_ptr<Buffer> items;
	eastl::unique_ptr<Buffer> stampItems;
	eastl::unique_ptr<Buffer> scratchVertices;
	eastl::unique_ptr<Buffer> scratchIndices;
	eastl::unique_ptr<Texture2D> debugTexture;

	VoxelCB cbData{};
	std::unordered_map<RE::BSTriShape*, std::shared_ptr<const Mesh>> meshes;
	SlotTable averageSlots;
	SlotTable thumbSlots;
	std::deque<Job> jobs;
	std::deque<Addition> additions;
	/// A selected emitter fading in while wanted and out once dropped, so the set changes without a step in light.
	struct Emitter
	{
		std::shared_ptr<const Mesh> mesh;
		float weight = 0.0f;
		bool wanted = true;
	};
	std::vector<Emitter> emitters;
	std::vector<std::shared_ptr<const Mesh>> wantedEmitters;
	std::unordered_map<const RE::BGSDistantTreeBlock*, TreeBlock> treeBlocks;
	std::vector<Item> batch;
	std::vector<StampItem> stamps;
	VoxelModels models;
	std::unordered_set<const void*> changedModels;
	std::array<std::array<int, 3>, kLevels> origin{};
	bool valid = false;
	bool filled = false;  ///< Every job queued since the last reset has run once.
	const void* owner = nullptr;
	uint32_t lastGather = 0;
	uint lightFrame = 0;
	Stats stats;
	uint32_t skinnedSeen = 0;  ///< Skinned shapes Visit has met, so a switch can tell its drawn child held only those.
};
