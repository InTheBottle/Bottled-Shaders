#pragma once

#include "Buffer.h"
#include "Feature.h"
#include "Features/SnowDeformation/LandMesh.h"
#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/Ticks.h"

#include <atomic>
#include <bitset>
#include <memory>
#include <mutex>

struct SnowDeformation : Feature
{
	SnowDeformation();
	~SnowDeformation();

	virtual inline std::string GetName() override { return "Snow Deformation"; }
	virtual std::string GetDisplayName() override { return T("feature.snow_deformation.name", "Snow Deformation"); }
	virtual inline std::string GetShortName() override { return "SnowDeformation"; }
	virtual std::string_view GetShaderDefineName() override { return "SNOW_DEFORMATION"; }
	virtual bool HasShaderDefine(RE::BSShader::Type a_type) override { return a_type == RE::BSShader::Type::Lighting; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kSky; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.snow_deformation.description", "Presses footprints and trails into snowy landscape as real displaced geometry that slowly fills back in."), { T("feature.snow_deformation.key_feature_1", "Footprints and body impressions from the player, NPCs and creatures"), T("feature.snow_deformation.key_feature_2", "Works on vanilla snow textures and on Winter Cover snow"), T("feature.snow_deformation.key_feature_3", "Prints fill back in over time, faster while it snows"), T("feature.snow_deformation.key_feature_4", "Optional snow blanket raises snowy ground so prints become trenches down to the ground"), T("feature.snow_deformation.key_feature_5", "Mud, sand and ash take prints too, each with its own depth, shape and fade time") } };
	}

	static constexpr uint32_t kTexels = 2048;
	static constexpr uint32_t kTileTexels = 64;
	static constexpr uint32_t kSlots = kTexels / kTileTexels;
	static constexpr int32_t kWindowTiles = 15;
	static constexpr int32_t kWindowSpan = 2 * kWindowTiles + 1;
	static constexpr uint32_t kLevels = 2;
	static constexpr float kCellSize = 0.75f;
	static constexpr float kCoarseScale = 4.0f;
	static constexpr float kTileSize = kCellSize * static_cast<float>(kTileTexels);
	static constexpr float kCoarseTileSize = kTileSize * kCoarseScale;
	static constexpr uint32_t kMaxStamps = 96;
	static constexpr uint32_t kMaxStampsPerActor = 12;
	static constexpr uint32_t kMaxTileEntries = kSlots * kSlots;
	static constexpr int32_t kBlanketTexels = 128;
	static constexpr float kBlanketCell = 64.0f;
	static constexpr float kMaxBlanketHeight = 64.0f;

	// The published ids of the maps.
	static constexpr std::string_view kFieldId = "SnowDeformation::Field";
	static constexpr std::string_view kFieldCoarseId = "SnowDeformation::FieldCoarse";
	static constexpr std::string_view kBlanketId = "SnowDeformation::Blanket";
	static constexpr std::string_view kBlanketLandId = "SnowDeformation::BlanketLand";

	static_assert((kBlanketTexels & (kBlanketTexels - 1)) == 0);

	static_assert((kTexels & (kTexels - 1)) == 0);
	static_assert(kWindowSpan < static_cast<int32_t>(kSlots));

	struct Settings
	{
		bool Enabled = true;
		bool IncludeNPCs = true;
		bool IncludeObjects = true;
		bool UseSnowCover = true;
		bool DisplaceShadows = true;
		bool SinkActors = true;
		bool FirmRoads = true;
		bool SoftGround = true;
		bool SnowHeightVariable = true;
		float BlanketHeight = 20.0f;
		float Depth = 6.0f;
		float Lifetime = 240.0f;
		float TrianglePixels = 24.0f;
		bool operator==(const Settings&) const = default;
	};

	/** @brief What the render side reads of a game update. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::SnowDeformation;

		bool active = false;
		bool snowCover = false;  // Winter Cover's snow takes prints here
		RE::FormID worldspace = 0;
		RE::NiPoint3 position;
		float snowfall = 0.0f;
		float rainfall = 0.0f;
		Settings settings;
		bool operator==(const Block&) const = default;
	};
	/** @brief Game thread. Sets the block and queues the gather of what presses into the snow. */
	static void Capture(Snapshot::Builder& a_builder);

	Settings settings;

	virtual void SetupResources() override;
	virtual void PostPostLoad() override;
	virtual void DataLoaded() override;
	virtual void GameLoaded() override;
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/** @brief Updates the footprint field once per frame; called before the shadow maps. The render graph's early prepass runs it. */
	void UpdateFieldOnce();

	struct ImpactEvent
	{
		uint8_t kind = 0;
		uint8_t element = 0;
		bool voice = false;
		RE::NiPoint3 position;
		RE::NiPoint3 direction;
		RE::FormID source = 0;
		RE::FormID space = 0;
		float radius = 0.0f;
		std::chrono::steady_clock::time_point time{};
	};

	/** @brief Queues a spell, shout or explosion impact for the next footprint gather; safe from any thread. */
	void QueueImpact(ImpactEvent a_event);

	/** @brief Remembers a geometry decal attached to landscape so its draws follow the displaced surface. */
	void RegisterDecal(RE::BSTempEffectSimpleDecal* a_decal);
	/** @brief Any thread. Whether a geometry is a decal on the land. */
	bool IsLandDecal(const void* a_geometry) const;

	struct WadeEmitter
	{
		float x = 0.0f;
		float y = 0.0f;
		float landZ = 0.0f;
		float clearance = 0.0f;
		float radius = 0.0f;
		float halfWidth = 0.0f;
		float forwardX = 0.0f;
		float forwardY = 0.0f;
		float motionX = 0.0f;
		float motionY = 0.0f;
		RE::FormID owner = 0;
		bool trail = false;
	};

	// Mirrors SnowBlanketSettings in SharedData.hlsli
	struct alignas(16) CommonBufferData
	{
		float4 Fade;
		float4 Fine;
		float4 Coarse;
		int32_t Texels[4];
		uint32_t Maps[4];
		float4 Eye;
	};
	STATIC_ASSERT_ALIGNAS_16(CommonBufferData);
	CommonBufferData GetCommonBufferData() const;

	/** @brief Where the maps lie in the world. The maps are read by their published ids. */
	struct SurfaceView
	{
		bool blanket = false;
		bool field = false;
		int32_t blanketMinX = 0;
		int32_t blanketMinY = 0;
		int32_t fieldTileX = 0;
		int32_t fieldTileY = 0;
	};

	const std::vector<WadeEmitter>& GetWadeEmitters() const { return wadeEmitters; }
	uint32_t GetWadeFrame() const { return wadeFrame; }
	SurfaceView GetSurfaceView() const;

	struct SpellCastSink : RE::BSTEventSink<RE::TESSpellCastEvent>
	{
		RE::BSEventNotifyControl ProcessEvent(const RE::TESSpellCastEvent* a_event, RE::BSTEventSource<RE::TESSpellCastEvent>*) override;
	};

	struct EquipSink : RE::BSTEventSink<RE::TESEquipEvent>
	{
		RE::BSEventNotifyControl ProcessEvent(const RE::TESEquipEvent* a_event, RE::BSTEventSource<RE::TESEquipEvent>*) override;
	};

	struct Hooks
	{
		template <class T>
		struct Projectile_AddImpact
		{
			static RE::Projectile::ImpactData* thunk(RE::Projectile* a_projectile, RE::TESObjectREFR* a_ref, const RE::NiPoint3& a_position, const RE::NiPoint3& a_velocity, RE::hkpCollidable* a_collidable, int32_t a_arg6, uint32_t a_arg7);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Explosion_Initialize
		{
			static void thunk(RE::Explosion* a_explosion);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSTempEffectSimpleDecal_Initialize
		{
			static void thunk(RE::BSTempEffectSimpleDecal* a_decal);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		static void Install();
	};

private:
	struct Stamp
	{
		double x = 0.0;
		double y = 0.0;
		float radius = 0.0f;
		float depth = 0.0f;
		float forwardX = 0.0f;
		float forwardY = 0.0f;
		float halfWidth = 0.0f;
		float rim = 0.0f;
		float motionX = 0.0f;
		float motionY = 0.0f;
		float vanillaSnow = 0.0f;
		float landZ = 0.0f;
		float normalZ = 1.0f;
		float clearance = 0.0f;
		float coverage = 0.0f;  // the most Winter Cover snow the ground under it can have
		RE::FormID owner = 0;
		uint8_t kind = 0;
		uint8_t ground = 0;
		bool trail = false;
		bool road = false;
	};

	struct SnowHeight
	{
		float value = 0.0f;
		float sinceMeasure = 0.0f;
	};

	struct ActorSink
	{
		RE::ObjectRefHandle handle;
		RE::NiPoint3 written;
		RE::NiPoint3 offset;
		float sink = 0.0f;
		float target = 0.0f;
		float sinceMeasure = 0.0f;
		uint64_t frame = 0;
		bool applied = false;
	};

	struct Contact
	{
		const void* key = nullptr;
		RE::NiPoint3 centre;
		float radius = 0.0f;
		RE::bhkNiCollisionObject* object = nullptr;
	};

	struct CachedShape
	{
		RE::NiPointer<RE::bhkNiCollisionObject> object;  // holder: SnowDeformation.ActorShapes
		RE::NiPointer<RE::NiAVObject> owner;  // holder: SnowDeformation.ActorShapes
	};

	struct ActorShapes
	{
		RE::NiPointer<RE::NiAVObject> root;  // holder: SnowDeformation.ActorShapes
		std::vector<CachedShape> shapes;
		uint64_t audit = 0;
		uint64_t seen = 0;
		bool ragdoll = false;
	};

	struct BlanketRequest
	{
		int32_t x = 0;
		int32_t y = 0;
		float landZ = 0.0f;
		bool wantLand = false;
		bool wantCap = false;
	};

	struct BlanketResult
	{
		int32_t x = 0;
		int32_t y = 0;
		float landZ = 0.0f;
		float snow = -1.0f;
		float cap = 1.0f;
		float road = 0.0f;
		bool hasLand = false;
		bool hasCap = false;
	};

	struct Slot
	{
		int32_t tileX = 0;
		int32_t tileY = 0;
		float bound = 0.0f;
		bool active = false;
	};

	struct Level
	{
		std::array<Slot, kSlots * kSlots> slots{};
		float cellSize = 1.0f;
		float tileSize = 1.0f;
		float fadeStart = 0.0f;
		float fadeEnd = 1.0f;
		int32_t windowTileX = 0;
		int32_t windowTileY = 0;
		int32_t prevTileX = 0;
		int32_t prevTileY = 0;
		bool windowValid = false;
		bool prevValid = false;
		bool anyActive = false;
		bool clearPending = false;
	};

	/** @brief The land cells the trail maps change, by LandLevels::IndexOf. */
	struct LandActivity
	{
		std::bitset<SnowDeformationLand::LandLevels::kSize * SnowDeformationLand::LandLevels::kSize> cells;
	};

	struct TrackedShape
	{
		float x = 0.0f;
		float y = 0.0f;
		uint64_t frame = 0;
		bool contact = false;
		float width = 0.0f;
	};

	struct DebugInfo
	{
		uint32_t stamps = 0;
		uint32_t activeTiles = 0;
		uint32_t dispatchedTiles = 0;
		uint32_t groundStamps = 0;
		bool snowCover = false;
	};

	bool IsActiveContext() const;
	bool IsSnowCoverActive() const;
	float SnowCoverUpperBound(float a_x, float a_y, float a_landZ, float a_normalZ, float a_reach) const;
	void UpdateBlanket(const Block& a_block);
	void ClearLevel(Level& a_level);
	void ClearField();
	void UpdateField();
	void CommitField();
	void PublishLandActivity();
	void UpdateLandMesh();
	/** @brief Main thread. Gives new land decals finer meshes and lets go of the ones the engine did, or of all. */
	void UpdateDecals(bool a_clear);
	void GatherStamps();
	void MeasureBlanket();
	void AppendActorStamps(RE::Actor* a_actor, const RE::NiPoint3& a_anchor, std::vector<Stamp>& a_stamps);
	const std::vector<CachedShape>& ActorCollisions(RE::Actor* a_actor, RE::NiAVObject* a_root);
	void AppendObjectStamps(std::vector<Stamp>& a_stamps);
	void AppendHeatStamps(std::vector<Stamp>& a_stamps);
	void AppendImpactStamps(std::vector<Stamp>& a_stamps);
	void BuildImpact(const ImpactEvent& a_event, std::vector<Stamp>& a_stamps);
	void TrackShapeMotion(const void* a_key, const RE::NiPoint3& a_position, bool a_contact, float& a_motionX, float& a_motionY);
	void UpdateActorSinks(const std::vector<RE::ActorPtr>& a_actors);
	void ApplySink(RE::TESObjectREFR* a_ref, ActorSink& a_state, float a_sink);
	void RestoreActorSinks();
	bool IsSinkBlocked(RE::Actor* a_actor) const;
	void ReadProbes();
	void PublishMeasurements(const std::vector<std::pair<RE::FormID, float>>& a_measurements);
	void UpdateSnowHeights(const std::vector<RE::ActorPtr>& a_actors, float a_deltaTime);
	uint8_t GroundKind(RE::TESLandTexture* a_texture);
	void ApplyGround(Stamp& a_stamp, RE::TESLandTexture* a_texture);
	void UpdateLevel(uint32_t a_index, const Block& a_block, float a_decay, const float4& a_surfaceKeep, float a_deltaTime, bool a_probing);
	void LoadRoadTextures();
	bool IsRoad(const RE::TESLandTexture* a_texture) const;
	using VertexShare = float (SnowDeformation::*)(const RE::TESObjectLAND::LoadedLandData&, uint32_t, uint32_t) const;
	float VertexRoadShare(const RE::TESObjectLAND::LoadedLandData& a_data, uint32_t a_quad, uint32_t a_vertex) const;
	float VertexSnowShare(const RE::TESObjectLAND::LoadedLandData& a_data, uint32_t a_quad, uint32_t a_vertex) const;
	float LandShare(RE::TES* a_tes, const RE::NiPoint3& a_point, VertexShare a_share) const;
	float RoadShare(RE::TES* a_tes, const RE::NiPoint3& a_point) const;
	float SnowShare(RE::TES* a_tes, const RE::NiPoint3& a_point) const;
	// Render thread.
	struct Pass;
	std::unique_ptr<Pass> pass;
	std::array<Level, kLevels> levels{};
	std::vector<std::array<float, 4>> blanketLand;
	std::vector<std::array<int32_t, 2>> blanketOwner;
	std::vector<uint64_t> blanketRetry;
	std::vector<uint64_t> blanketCapFrame;
	uint32_t blanketCapCursor = 0;
	RE::FormID blanketWorldspace = 0;
	int32_t blanketMinX = 0;
	int32_t blanketMinY = 0;
	RE::NiPoint3 blanketCentre;
	RE::NiPoint3 blanketTextureCentre;
	bool blanketTextureValid = false;
	float blanketHeight = 0.0f;
	bool blanketActive = false;
	uint32_t blanketReady = 0;
	bool windowValid = false;
	RE::FormID windowWorldspace = 0;
	bool displaceShadows = true;
	bool landActivityDirty = false;
	uint32_t frameStampCount = 0;
	std::vector<Stamp> frameStamps;
	std::vector<float> stampSnow;
	std::vector<float> stampReach;
	std::vector<RE::FormID> probeOwners;
	std::vector<WadeEmitter> wadeEmitters;
	uint32_t wadeFrame = UINT32_MAX;
	uint32_t updatedFrame = UINT32_MAX;
	uint64_t frameIndex = 0;
	Snapshot::UpdateTick steppedSnapshot;
	DebugInfo debug;
	DebugInfo debugShown;

	// The gather on the game thread and the update on the render thread both change these, under stampLock.
	std::mutex stampLock;
	std::vector<Stamp> pendingStamps;
	std::vector<BlanketRequest> blanketRequests;
	std::vector<BlanketResult> blanketResults;
	std::unordered_map<RE::FormID, float> measuredSinks;
	std::unordered_map<RE::FormID, float> measuredRaise;
	std::shared_ptr<const LandActivity> landActivity;
	bool landBlanket = false;
	std::atomic<float> blanketMaxLand{ 0.0f };
	std::atomic<bool> blanketSnowPossible{ false };

	// Game thread.
	Settings gameSettings;
	float gatherRainfall = 0.0f;
	bool gatherSnowCover = false;
	bool gathered = false;
	uint64_t gatherFrame = 0;
	std::vector<Stamp> gatherStamps;
	std::vector<BlanketRequest> blanketScratch;
	std::unordered_map<const void*, TrackedShape> shapeMotion;
	std::unordered_map<RE::FormID, bool> bootedRaces;
	std::unordered_map<RE::FormID, float> gatherMeasured;
	std::unordered_map<RE::FormID, float> gatherRaise;
	std::unordered_map<RE::FormID, SnowHeight> snowHeights;
	std::unordered_map<const RE::TESLandTexture*, uint8_t> groundKinds;
	std::unordered_map<RE::FormID, ActorSink> actorSinks;
	std::unordered_map<RE::FormID, ActorShapes> actorShapes;  // holder: SnowDeformation.ActorShapes
	std::vector<Contact> contactScratch;
	std::vector<RE::ObjectRefHandle> objectRefs;
	uint64_t objectScanFrame = 0;
	std::unordered_set<RE::FormID> dirtyScratch;
	uint64_t sinkFrame = 0;
	SnowDeformationLand::LandMesh landMesh;
	SnowDeformationLand::LandLevels landLevels;
	RE::NiPoint3 landEye;
	float landPixelScale = 0.0f;
	float landElapsed = 0.0f;

	// Any thread.
	std::mutex settingsLock;
	std::unordered_set<const RE::TESLandTexture*> roadTextures;  // written at load
	bool grassControlFound = false;
	std::array<ImpactEvent, 64> impactQueue{};
	size_t impactHead = 0;
	size_t impactCount = 0;
	std::mutex impactLock;
	std::unordered_set<RE::FormID> dirtyActors;
	std::mutex dirtyLock;
	struct LandDecal
	{
		RE::NiPointer<RE::BSGeometry> geometry;  // holder: SnowDeformation.Decals
		bool refined = false;
	};
	std::unordered_map<const RE::BSGeometry*, LandDecal> decalGeometries;  // holder: SnowDeformation.Decals
	mutable std::mutex decalLock;
	SpellCastSink spellCastSink;
	EquipSink equipSink;
	std::atomic<bool> gatherEnabled = false;
	std::atomic<bool> loadClearField = false;
	std::atomic<bool> loadClearMotion = false;

	// The debug section's.
	std::atomic<uint32_t> snowHeightActors{ 0 };
	std::atomic<float> playerSnowHeight{ 0.0f };
	std::atomic<uint32_t> sunkActors{ 0 };
	std::atomic<float> deepestSink{ 0.0f };
	std::atomic<uint32_t> landPieces{ 0 };
	std::atomic<uint64_t> landTriangles{ 0 };
};
