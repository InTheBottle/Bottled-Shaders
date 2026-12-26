#pragma once

#include "Feature.h"
#include "RenderGraph/Frame/Declare.h"
#include "Snapshot/FrameSnapshot.h"

#include <span>

struct CapsuleShadows : Feature
{
	virtual inline std::string GetName() override { return "Capsule Shadows"; }
	virtual std::string GetDisplayName() override { return T("feature.capsule_shadows.name", "Capsule Shadows"); }
	virtual inline std::string GetShortName() override { return "CapsuleShadows"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kShadows; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.capsule_shadows.description", "Grounds characters with soft shadows built from their skeleton, including under lights that cast no shadows."),
			{ T("feature.capsule_shadows.key_feature_1", "Soft contact darkening under and around characters, indoors and out"),
				T("feature.capsule_shadows.key_feature_2", "Soft shadows away from the strongest nearby light that casts none of its own"),
				T("feature.capsule_shadows.key_feature_3", "Follows animation, and adds no cost to surface shaders") } };
	}

	static constexpr uint32_t kMaxActors = 8;
	static constexpr uint32_t kMaxCapsulesPerActor = 12;
	static constexpr uint32_t kMaxCapsules = kMaxActors * kMaxCapsulesPerActor;
	static constexpr size_t kSkeletonNodes = 22;

	struct Settings
	{
		bool Enabled = true;
		float AmbientStrength = 0.75f;
		float ShadowStrength = 0.6f;
		float MaxDistance = 2048.0f;
	};

	struct Capsule
	{
		float3 A;
		float Radius;
		float3 B;
		float pad;
	};
	static_assert(sizeof(Capsule) == 32);

	struct ActorData
	{
		float3 Center;
		float BoundRadius;
		float3 LightPosition;
		float LightStrength;
		uint FirstCapsule;
		uint CapsuleCount;
		float ShadowLength;
		float pad;
	};
	static_assert(sizeof(ActorData) == 48);

	// CapsuleShadowsFrame in CapsuleShadowsCS.hlsl
	struct FrameData
	{
		uint ActorCount = 0;
		float AmbientStrength = 0.0f;
		float ShadowStrength = 0.0f;
		float pad = 0.0f;
		std::array<ActorData, kMaxActors> Actors{};
		std::array<Capsule, kMaxCapsules> Capsules{};
	};
	static_assert(sizeof(FrameData) == 16 + 48 * kMaxActors + 32 * kMaxCapsules);

	/** @brief The frame's actors, captured on the game thread. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::CapsuleShadows;
		FrameData frame;

		bool operator==(const Block& a_other) const { return std::memcmp(&frame, &a_other.frame, sizeof(frame)) == 0; }
	};

	/** @brief Contact darkening in x, light shadow in y, at half the render size. */
	static constexpr std::string_view kOcclusionId = "CapsuleShadows::Occlusion";

	Settings settings;

	virtual void SetupResources() override;
	virtual void PostPostLoad() override;
	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

private:
	// settings, between the menu on the render thread and the capture
	std::mutex settingsLock;

	struct NearbyLight
	{
		const RE::NiAVObject* node = nullptr;
		RE::NiPoint3 position;
		float radius = 0.0f;
		float luminance = 0.0f;
	};

	struct ActorState
	{
		RE::NiPoint3 position;
		float strength = 0.0f;
		uint32_t frame = 0;
		RE::NiPointer<RE::NiAVObject> root;                                 // holder: CapsuleShadows.Bones
		std::array<RE::NiPointer<RE::NiAVObject>, kSkeletonNodes> bones;  // holder: CapsuleShadows.Bones
	};

	static void Capture(Snapshot::Builder& a_builder);
	void Collect(const RE::NiPoint3& eye);
	void CollectLights();
	void AddActor(RE::Actor* a_actor, float a_deltaTime);
	uint32_t AddSkeletonCapsules(const ActorState& a_state, float a_scale);
	void RefreshBones(ActorState& a_state, RE::NiAVObject* a_root);
	void AddBoundCapsule(RE::Actor* a_actor, RE::NiAVObject* a_root);
	bool FindDominantLight(const RE::NiPoint3& a_position, const RE::NiAVObject* a_root, std::span<const Capsule> a_body, RE::NiPoint3& a_light, float& a_dominance) const;

	std::vector<NearbyLight> lights;
	std::vector<std::pair<float, RE::ActorPtr>> candidates;  // holder: CapsuleShadows.Bones
	std::unordered_map<RE::FormID, ActorState> actorStates;
	FrameData frame{};
	uint32_t captureCount = 0;
	uint32_t capsuleCount = 0;
	uint32_t actorCount = 0;
	float sunLuminance = 0.0f;
	RenderGraph::Frame::DeclaredTexture2D occlusion;
	RenderGraph::Frame::DeclaredClient client;
};
