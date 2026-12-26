#pragma once

#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/RadianceCascades/Voxelizer.h"
#include "Snapshot/FrameSnapshot.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

/// The game side of the interior voxels: collects the cell's static meshes, follows its doors, textures and glows, and has its voxels made on a thread of its own.
class InteriorScene :
	public RE::BSTEventSink<RE::TESOpenCloseEvent>,
	public RE::BSTEventSink<RE::TESCellFullyLoadedEvent>
{
public:
	static constexpr std::uint32_t kMaxTextures = 4096;
	static constexpr std::uint32_t kMaxRows = 32768;
	static constexpr std::uint32_t kNoTexture = 0xFFFFFFFFu;     // Voxels.hlsli
	static constexpr std::uint32_t kUntintedGlow = 0x80000000u;  // InteriorLightCS.hlsl

	/// A mesh's emit colour, and its glow map's place among the textures.
	struct Emit
	{
		std::array<float, 3> color{};
		std::uint32_t glow = kNoTexture;
		bool operator==(const Emit&) const = default;
	};

	/// What the voxels name their meshes by: a row per mesh, with its diffuse texture's place and its emission.
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::RadianceCascades;

		std::uint64_t serial = 0;  // of the scene
		std::shared_ptr<const std::vector<std::uint32_t>> textures;
		std::shared_ptr<const std::vector<Emit>> emits;
		std::uint32_t pendingTextures = 0;
		bool failed = false;  // the cell leaves no voxels
		bool operator==(const Block&) const = default;
	};

	/// A texture whose colour is to be averaged, as the import's reply names it.
	struct TextureKey
	{
		std::uint64_t serial = 0;
		std::uint32_t index = 0;
		std::uint32_t flags = 0;  // InteriorAlbedoCS.hlsl's TextureJob
	};
	static TextureKey KeyOf(std::uint64_t a_cookie) { return { a_cookie >> 32, static_cast<std::uint32_t>(a_cookie >> 16) & 0xFFFFu, static_cast<std::uint32_t>(a_cookie & 0xFFFFu) }; }

	/** @brief The property of a lit, opaque, unskinned mesh that shows, null for any other. */
	static RE::BSLightingShaderProperty* SolidProperty(RE::BSGeometry* a_geometry, const RE::NiAVObject* a_root);
	/** @brief The mesh as the engine keeps it on the cpu, null when it does not. a_shading: with its normals and colours. */
	static std::shared_ptr<const InteriorVoxel::Mesh> ReadMesh(const RE::BSGeometry& a_geometry, bool a_shading = true);
	/** @brief The mesh where a_geometry is now. */
	static InteriorVoxel::Instance Place(const RE::BSGeometry& a_geometry, const RE::BSLightingShaderProperty& a_property, std::shared_ptr<const InteriorVoxel::Mesh> a_mesh);

	/** @brief Before the first frame: the engine objects it holds between frames. */
	void RegisterHolders();
	void RegisterEvents();

	/** @brief Game thread, once a capture. a_active: whether an interior wants its voxels. */
	void Capture(Snapshot::Builder& a_builder, bool a_active);

	/** @brief The voxels made last. Any thread. */
	std::shared_ptr<const InteriorVoxel::Cell> Voxels() const;
	/** @brief The textures' descriptors as they are imported, for the thread that averages them. */
	DCLF::GpuTextures::Replies& Replies() { return replies; }

	RE::BSEventNotifyControl ProcessEvent(const RE::TESOpenCloseEvent* a_event, RE::BSTEventSource<RE::TESOpenCloseEvent>* a_source) override;
	RE::BSEventNotifyControl ProcessEvent(const RE::TESCellFullyLoadedEvent* a_event, RE::BSTEventSource<RE::TESCellFullyLoadedEvent>* a_source) override;

private:
	/// What a collected mesh is drawn with.
	struct Surface
	{
		RE::NiPointer<RE::BSShaderProperty> property;  // holder: RadianceCascades.InteriorSurfaces
		std::uint32_t alphaRef = 0;                    // 0 without an alpha test
		bool pbr = false;
		bool window = false;  // its glow takes Interior Sun's multiplier
	};

	/// A mesh still drawn with the engine's placeholder texture.
	struct PendingTexture
	{
		Surface surface;
		const RE::NiSourceTexture* current;
		std::uint32_t row;
	};

	/// A mesh whose glow can change.
	struct Emitter
	{
		Surface surface;
		std::uint32_t row;
	};

	/// A door or lid that sent an open or close event, until it stops.
	struct DoorWatch
	{
		RE::ObjectRefHandle handle;
		RE::NiBound last{};
		std::uint32_t still = 0;
	};

	using Instances = std::vector<InteriorVoxel::Instance>;
	using Handle = RE::ObjectRefHandle::native_handle_type;

	struct Job
	{
		std::uint64_t serial = 0;
		std::shared_ptr<const Instances> instances;
		InteriorVoxel::Vector around{};
		InteriorVoxel::Vector lo{};  // the box to make again
		InteriorVoxel::Vector hi{};
		InteriorVoxel::Working working{};
		bool whole = true;
	};

	void Clear();
	void Start(RE::TESObjectCELL* a_cell, const InteriorVoxel::Vector& a_around);
	void CollectReference(RE::TESObjectREFR* a_ref);
	void CollectGeometry(RE::BSGeometry* a_geometry, RE::NiAVObject* a_root, Handle a_owner);
	std::shared_ptr<const InteriorVoxel::Mesh> MeshOf(RE::BSGeometry* a_geometry);
	std::uint32_t RowOf(const Surface& a_surface);
	std::uint32_t TextureIndex(const RE::NiSourceTexture* a_texture, bool a_pbr, bool a_glow, std::uint32_t a_alphaRef);
	Emit EmissionOf(const Surface& a_surface);
	void CheckPendingTextures();
	void RefreshEmission();
	void WatchDoors();
	bool SettleDoor(DoorWatch& a_watch);
	void Send(Job a_job);
	void RunJobs();

	const RE::TESObjectCELL* cell = nullptr;
	std::uint64_t serial = 0;
	InteriorVoxel::Working working{};
	bool collected = false;
	InteriorVoxel::Vector around{};

	std::vector<InteriorVoxel::Instance> instances;
	std::vector<Handle> owners;                                                          // each instance's reference
	std::unordered_map<const void*, std::shared_ptr<const InteriorVoxel::Mesh>> meshes;  // by renderer data, while collecting
	std::unordered_map<Handle, RE::NiBound> doorBounds;                                  // as last voxelised
	std::vector<DoorWatch> watched;

	std::unordered_map<std::uintptr_t, std::uint32_t> textureIndex;
	std::unordered_map<const RE::BSShaderProperty*, std::uint32_t> rows;
	std::vector<std::uint32_t> textures;
	std::vector<Emit> emits;
	std::vector<PendingTexture> pending;
	std::vector<Emitter> emitters;
	bool texturesChanged = false;
	bool emitsChanged = false;
	Block block;

	std::mutex eventLock;
	std::vector<RE::ObjectRefHandle> doorEvents;
	std::atomic<bool> watchingDoors = false;
	std::atomic<const RE::TESObjectCELL*> loadedCell = nullptr;

	DCLF::GpuTextures::Replies replies;

	mutable std::mutex jobLock;
	std::vector<Job> jobs;
	std::shared_ptr<const InteriorVoxel::Cell> voxels;
	std::uint64_t failedSerial = 0;
	std::atomic<bool> busy = false;
	std::jthread worker;
};
