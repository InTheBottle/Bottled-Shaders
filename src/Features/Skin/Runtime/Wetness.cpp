#include "SceneRenderer/Gpu/WriterPublish.h"
#include "Features/Skin.h"
#include "Globals.h"
#include "Simulation/Publication.h"
#include "Simulation/Step.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/ThreadSide.h"

#include <algorithm>
#include <cmath>
#include "Features/WetnessEffects.h"
#include "RE/B/bhkPickData.h"
#include "Utils/Game.h"

namespace
{
	constexpr uint32_t kMaxSkyPicksPerFrame = 4;
	constexpr float kSkyPickInterval = 0.75f;
	constexpr float kSkyPickHeight = 3000.0f;
	constexpr float kRainThreshold = 0.01f;

	bool IsUnderOpenSky(RE::FormID a_actor, const RE::NiPoint3& a_position)
	{
		auto* tes = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton());
		auto* actor = RE::TESForm::LookupByID<RE::Actor>(a_actor);
		if (!tes || !actor)
			return true;
		const float scale = RE::bhkWorld::GetWorldScale();
		RE::NiPoint3 from = a_position;
		from.z += actor->GetHeight() + 24.0f;
		RE::bhkPickData pick{};
		pick.rayInput.from = RE::hkVector4(from.x * scale, from.y * scale, from.z * scale, 0.0f);
		pick.rayInput.to = RE::hkVector4(from.x * scale, from.y * scale, (from.z + kSkyPickHeight) * scale, 0.0f);
		pick.rayInput.filterInfo.SetCollisionLayer(RE::COL_LAYER::kLOS);
		tes->Pick(pick);
		if (!pick.rayOutput.HasHit() || !pick.rayOutput.rootCollidable)
			return !pick.rayOutput.HasHit();
		const auto layer = pick.rayOutput.rootCollidable->GetCollisionLayer();
		return layer == RE::COL_LAYER::kCharController || layer == RE::COL_LAYER::kBiped || layer == RE::COL_LAYER::kBipedNoCC || layer == RE::COL_LAYER::kDeadBip;
	}
}

// By PO3
// https://github.com/powerof3/Splashes-of-Skyrim/blob/master/src/Manager.cpp
float Skin::GetWaterHeight(const RE::TESObjectREFR* a_ref, const RE::NiPoint3& a_pos)
{
	return WaterHeightAt(a_ref->GetWaterHeight(), a_pos);
}

float Skin::WaterHeightAt(float a_own, const RE::NiPoint3& a_pos)
{
	float waterHeight = -RE::NI_INFINITY;

	if (const auto waterManager = CS_ENGINE_READ(Water, CapturePoint, RE::TESWaterSystem::GetSingleton())) {
		waterHeight = a_own;

		if (waterHeight != -RE::NI_INFINITY) {
			return waterHeight;
		}

		const auto get_nearest_water_object_height = [&]() {
			for (const auto& waterObject : waterManager->waterObjects) {
				if (waterObject) {
					for (const auto& bound : waterObject->multiBounds) {
						if (bound) {
							if (auto size{ bound->size }; size.z <= 10.0f) {  //avoid sloped water
								auto center{ bound->center };
								const auto boundMin = center - size;
								const auto boundMax = center + size;
								if (!(a_pos.x < boundMin.x || a_pos.x > boundMax.x || a_pos.y < boundMin.y || a_pos.y > boundMax.y)) {
									return center.z;
								}
							}
						}
					}
				}
			}

			return -RE::NI_INFINITY;
		};

		waterHeight = get_nearest_water_object_height();
	}

	return waterHeight;
}

float4 Skin::GetWetness(RE::BSGeometry* geometry, bool a_gear)
{
	// The capture took every loaded actor's wetness for the snapshot (CaptureWetness). The owner is only a key here. DCLF asks
	// from its game half in native (the frame values' inputs), which reads the snapshot it is building; the render side reads
	// the adopted one.
	const auto& snapshot = ThreadSide::GameSideOfRunningSplit() ? Snapshot::Building() : Snapshot::Current();
	const auto* block = snapshot ? snapshot->Block<WetnessBlock>() : nullptr;
	const auto* owner = geometry ? geometry->GetUserData() : nullptr;
	if (!block || !owner)
		return float4(0.0f, 0.0f, 0.0f, 0.0f);
	const auto& actors = block->actors;
	const auto it = std::ranges::lower_bound(actors, owner, std::less{}, &WetnessBlock::Entry::actor);
	return it != actors.end() && it->actor == owner ? (a_gear ? it->gear : it->wetness) : float4(0.0f, 0.0f, 0.0f, 0.0f);
}

namespace
{
	/** @brief What the wetness of one actor is made from: its stamina, death, water and height. */
	struct WetnessInputs
	{
		RE::NiPoint3 position{};
		float stamina = 0.0f;
		float staminaPermanent = 0.0f;
		float staminaTemporary = 0.0f;
		float ownWaterHeight = 0.0f;  // the reference's own water height, read only in water
		bool dead = false;
		bool inWater = false;
	};

	WetnessInputs RecordInputs(const SceneRenderer::WriterPublish::ActorVitals& a_vitals)
	{
		return { a_vitals.position, a_vitals.stamina, a_vitals.staminaPermanent, a_vitals.staminaTemporary, a_vitals.waterHeight, a_vitals.dead, a_vitals.inWater };
	}
}

void Skin::UpdateGearWetness(RE::FormID a_formID, const RE::NiPoint3& a_position, ActorWetnessCacheEntry& a_entry, bool a_inWater, float a_depth)
{
	const bool fresh = a_entry.clock == 0.0;
	const float elapsed = fresh ? 0.0f : static_cast<float>(std::clamp(gearWeather.clock - a_entry.clock, 0.0, 600.0));
	a_entry.clock = gearWeather.clock;

	const bool raining = gearWeather.rain > kRainThreshold;
	if (!raining) {
		a_entry.skyKnown = false;
		a_entry.skyTimer = 0.0f;
	} else {
		a_entry.skyTimer -= elapsed;
		if (a_entry.skyTimer <= 0.0f && gearWeather.picks < kMaxSkyPicksPerFrame) {
			gearWeather.picks++;
			const bool first = !a_entry.skyKnown;
			a_entry.openSky = IsUnderOpenSky(a_formID, a_position);
			a_entry.skyKnown = true;
			a_entry.skyTimer = kSkyPickInterval;
			if (first && a_entry.openSky)
				a_entry.soak = std::max(a_entry.soak, gearWeather.wetness);
		}
	}

	const float dry = elapsed / std::max(settings.GearDryTime, 1.0f);
	if (raining && a_entry.skyKnown && a_entry.openSky)
		a_entry.soak = std::min(1.0f, a_entry.soak + elapsed * std::lerp(0.4f, 1.0f, gearWeather.rain) / std::max(settings.GearSoakTime, 1.0f));
	else
		a_entry.soak = std::max(0.0f, a_entry.soak - dry);

	if (a_inWater) {
		a_entry.gearWater = 2.0f;
		a_entry.gearDepth = std::max(a_entry.gearDepth, a_depth);
	} else {
		a_entry.gearWater = std::max(0.0f, a_entry.gearWater - 2.0f * dry);
		if (a_entry.gearWater == 0.0f)
			a_entry.gearDepth = 0.0f;
	}

	const float waterLine = a_entry.gearWater > 0.0f ? a_position.z + a_entry.gearDepth : 0.0f;
	a_entry.gearOutput = float4(a_entry.output.x, a_entry.gearWater, waterLine, std::max(a_entry.output.w, a_entry.soak));
}

void Skin::CaptureWetness(Snapshot::Builder& a_builder)
{
	ThreadSide::ExpectGame("Advanced Skin's wetness fades");
	const std::uint32_t capture = ++wetnessCaptures;
	// The fade is game time: once per update, by the update's game delta (0 while paused). NPCs are read once a lane step, so their
	// fade is the time since their last read.
	const float fadeTime = std::max(settings.WetFadeTime, 0.001f);
	float fadeStep = a_builder.Built().gameDelta / fadeTime;
	wetnessNpcFadeSeconds += a_builder.Built().gameDelta;
	const auto npcGeneration = Simulation::NpcGeneration();
	const bool readNpcs = std::exchange(wetnessNpcGeneration, npcGeneration) != npcGeneration;
	// The two sliders are independent, so order them before building the ramp.
	const float sweatStart = std::max(settings.StartSweat, settings.FullSweat);
	const float sweatFull = std::min(settings.StartSweat, settings.FullSweat);
	const float sweatRange = sweatStart - sweatFull;

	// Drop actors not seen since the last NPC read; clearing everything would reset the wetness fade of actors still loaded.
	if (readNpcs && actorWetnessMap.size() > 1024)
		std::erase_if(actorWetnessMap, [last = wetnessNpcCapture](const auto& entry) { return entry.second.capture < last; });
	if (readNpcs)
		wetnessNpcCapture = capture;

	// The inputs come from the actors' records.
	using SceneRenderer::WriterPublish::ActorReader;
	using SceneRenderer::WriterPublish::ReaderCheck;
	const auto* records = SceneRenderer::WriterPublish::ReadActors(a_builder.Built().sim.get());

	gearWeather.picks = 0;
	gearWeather.rain = 0.0f;
	gearWeather.wetness = 0.0f;
	gearWeather.clock += std::max(a_builder.Built().gameDelta, 0.0f);
	if (const auto& wetnessEffects = globals::features::wetnessEffects; wetnessEffects.loaded && wetnessEffects.settings.EnableWetnessEffects && !Util::IsInterior()) {
		const auto& building = Snapshot::Building();
		if (const auto* weather = building ? building->Block<WetnessEffects::Block>() : nullptr; weather && weather->sky) {
			const auto& debug = wetnessEffects.debugSettings;
			gearWeather.rain = std::clamp(debug.EnableRainOverride ? debug.RainOverride.y : weather->precipitation ? weather->raining :
																													 0.0f,
				0.0f, 1.0f);
			gearWeather.wetness = std::clamp(debug.EnableWetnessOverride ? debug.WetnessOverride.y : weather->wetness, 0.0f, 1.0f);
		}
	}

	WetnessBlock block;
	// a_actor is a key only.
	const auto apply = [&](const RE::TESObjectREFR* a_actor, RE::FormID a_formID, const WetnessInputs& a_inputs) {
		auto [it, inserted] = actorWetnessMap.try_emplace(a_formID);
		auto& cached = it->second;
		// A form ID can name another actor object after a reload, so its entry starts again.
		if (!inserted && cached.actor != a_actor) {
			cached = {};
			inserted = true;
		}
		cached.actor = a_actor;
		if (!inserted && cached.capture == capture)
			return;
		cached.capture = capture;

		float4 wetness = float4(0.0f, 0.0f, 0.0f, 0.0f);
		const float positionZ = a_inputs.position.z;
		wetness.z = positionZ;
		const float maxStamina = std::max(a_inputs.staminaPermanent + a_inputs.staminaTemporary, 1.0f);
		const float staminaPercentage = a_inputs.dead ? 1.0f : (a_inputs.stamina / maxStamina);
		wetness.x = (sweatRange < 1e-5f)              ? 0.0f :
		            (staminaPercentage >= sweatStart) ? 0.0f :
		            (staminaPercentage <= sweatFull)  ? 1.0f :
		                                                (sweatStart - staminaPercentage) / sweatRange;
		if (a_inputs.inWater) {
			wetness.y = 2.0f;
			const float waterHeight = WaterHeightAt(a_inputs.ownWaterHeight, a_inputs.position);
			wetness.w = std::max(0.0f, waterHeight - positionZ);
		}

		const float waterDepth = wetness.w;

		ExternalWetness external;
		{
			std::scoped_lock lock(externalWetnessLock);
			if (const auto ext = externalWetnessMap.find(a_formID); ext != externalWetnessMap.end())
				external = ext->second;
		}
		const float externalWet = external.wet * 2.0f;

		if (inserted) {
			cached.wetness = wetness;
			cached.externalSweat = external.sweat;
			cached.externalWet = externalWet;
		} else {
			if (cached.wetness.x < wetness.x) {
				cached.wetness.x = wetness.x;
			} else if (cached.wetness.x > wetness.x) {
				cached.wetness.x -= fadeStep;
				cached.wetness.x = std::max(cached.wetness.x, wetness.x);
			}
			wetness.x = cached.wetness.x;

			if (cached.wetness.y < wetness.y) {
				cached.wetness.y = wetness.y;
				if (cached.wetness.w < wetness.w) {
					cached.wetness.w = wetness.w;
				} else {
					wetness.w = cached.wetness.w;
				}
			} else if (cached.wetness.y > wetness.y) {
				cached.wetness.y -= fadeStep;
				cached.wetness.y = std::max(cached.wetness.y, wetness.y);
				wetness.y = cached.wetness.y;
				if (wetness.y == 0.0f) {
					wetness.w = 0.0f;
					cached.wetness.w = 0.0f;
				} else if (cached.wetness.w < wetness.w) {
					cached.wetness.w = wetness.w;
				} else {
					wetness.w = cached.wetness.w;
				}
			} else if (cached.wetness.w < wetness.w) {
				cached.wetness.w = wetness.w;
			} else {
				wetness.w = cached.wetness.w;
			}
			cached.wetness = wetness;

			const float externalStep = std::max(fadeStep, 0.0f);
			cached.externalSweat += std::clamp(external.sweat - cached.externalSweat, -externalStep, externalStep);
			cached.externalWet += std::clamp(externalWet - cached.externalWet, -externalStep, externalStep);
		}

		const float waterLine = wetness.y > 0.0f ? wetness.z + wetness.w : 0.0f;
		cached.output = float4(std::max(wetness.x, cached.externalSweat), wetness.y, waterLine, cached.externalWet);
		if (settings.GearWetness)
			UpdateGearWetness(a_formID, a_inputs.position, cached, a_inputs.inWater, waterDepth);
		else
			cached.gearOutput = cached.output;
		block.actors.push_back({ a_actor, cached.output, cached.gearOutput });
	};
	constexpr RE::FormID kPlayer = 0x14;
	if (records)
		if (const auto* player = records->Record(CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton()))) {
			SceneRenderer::WriterPublish::NoteReader(ActorReader::Wetness, ReaderCheck::FromRecord);
			auto inputs = RecordInputs(player->vitals);
			// The player's position is the main thread's own state (its movement runs after its 3D update).
			inputs.position = static_cast<const RE::TESObjectREFR*>(CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton()))->GetPosition();
			apply(static_cast<const RE::TESObjectREFR*>(player->actor), player->formID, inputs);
		}
	if (readNpcs) {
		const std::size_t first = block.actors.size();
		fadeStep = wetnessNpcFadeSeconds / fadeTime;
		wetnessNpcFadeSeconds = 0.0f;
		if (records)
			records->ForEach([&](const void* a_actor, const SceneRenderer::WriterPublish::ActorRecord& a_record) {
				if (a_record.formID == kPlayer)
					return;
				SceneRenderer::WriterPublish::NoteReader(ActorReader::Wetness, ReaderCheck::FromRecord);
				apply(static_cast<const RE::TESObjectREFR*>(a_actor), a_record.formID, RecordInputs(a_record.vitals));
			});
		wetnessNpcEntries.assign(block.actors.begin() + static_cast<std::ptrdiff_t>(first), block.actors.end());
	} else {
		block.actors.insert(block.actors.end(), wetnessNpcEntries.begin(), wetnessNpcEntries.end());
	}
	std::ranges::sort(block.actors, std::less{}, &WetnessBlock::Entry::actor);
	a_builder.Set(std::move(block));
}

void Skin::SetExternalWetness(uint32_t a_formID, float a_sweat, float a_wet)
{
	const float sweat = std::isnan(a_sweat) ? 0.0f : std::clamp(a_sweat, 0.0f, 1.0f);
	const float wet = std::isnan(a_wet) ? 0.0f : std::clamp(a_wet, 0.0f, 1.0f);

	std::scoped_lock lock(externalWetnessLock);
	if (sweat == 0.0f && wet == 0.0f) {
		externalWetnessMap.erase(a_formID);
		return;
	}
	if (externalWetnessMap.size() > 1024 && !externalWetnessMap.contains(a_formID))
		externalWetnessMap.clear();
	externalWetnessMap[a_formID] = { sweat, wet };
}

void Skin::ClearExternalWetness(uint32_t a_formID)
{
	std::scoped_lock lock(externalWetnessLock);
	externalWetnessMap.erase(a_formID);
}

extern "C" __declspec(dllexport) uint32_t BottledShaders_WetnessAPIVersion()
{
	return 1;
}

extern "C" __declspec(dllexport) void BottledShaders_SetActorWetness(uint32_t a_formID, float a_sweat, float a_wet)
{
	globals::features::skin.SetExternalWetness(a_formID, a_sweat, a_wet);
}

extern "C" __declspec(dllexport) void BottledShaders_ClearActorWetness(uint32_t a_formID)
{
	globals::features::skin.ClearExternalWetness(a_formID);
}
