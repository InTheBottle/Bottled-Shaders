#include "SnowDeformation.h"

#include "Features/Skylighting.h"
#include "Features/SnowCover.h"
#include "Features/SnowDeformation/Values.h"
#include "Globals.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/ActorUtils.h"
#include "Utils/DebugSection.h"
#include "Utils/Game.h"
#include "Utils/GameThread.h"
#include "Utils/UI.h"

#include "RE/B/bhkPickData.h"

#include <charconv>
#include <fstream>

#define I18N_KEY_PREFIX "feature.snow_deformation."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	SnowDeformation::Settings,
	Enabled,
	IncludeNPCs,
	IncludeObjects,
	UseSnowCover,
	DisplaceShadows,
	SinkActors,
	FirmRoads,
	SoftGround,
	SnowHeightVariable,
	BlanketHeight,
	Depth,
	Lifetime,
	TrianglePixels)

using namespace SnowDeformationValues;

namespace
{
	constexpr float kFootReach = 48.0f;
	constexpr float kGroundClearance = 2.0f;
	constexpr float kCapFloor = 8.0f;
	constexpr float kCapClearance = 4.0f;
	constexpr float kObjectReach = 576.0f;
	constexpr uint64_t kObjectScanFrames = 12;
	constexpr size_t kMaxObjectRefs = 256;
	constexpr size_t kMaxObjectShapes = 3;
	constexpr float kObjectContact = 48.0f;
	constexpr float kHeatMelt = 0.85f;
	constexpr float kHeatDepthScale = 0.8f;
	constexpr float kTorchRadius = 40.0f;
	constexpr float kTorchScale = 0.45f;
	constexpr float kImpactReach = 2800.0f;
	constexpr float kImpactRadius = 36.0f;
	constexpr float kImpactDepth = 32.0f;
	constexpr float kShoutRange = 1200.0f;
	constexpr float kShoutWidth = 500.0f;
	constexpr float kShoutDepth = 24.0f;
	constexpr float kExplosionRadiusScale = 0.5f;
	constexpr float kExplosionMaxRadius = 256.0f;
	constexpr float kExplosionDepth = 18.0f;
	constexpr float kImpactRimScale = 0.1f;
	constexpr float kImpactSnowMelt = 0.3f;
	constexpr float kImpactMaxDepth = 64.0f;
	constexpr float kWadeSpread = 1.6f;
	constexpr float kWadeMinDepth = 0.5f;
	constexpr float kWadeReachMargin = 8.0f;
	constexpr float kTrailMinMotion = 0.1f;
	constexpr float kTrailSteer = 0.5f;
	constexpr float kTrailNarrowRate = 8.0f;
	constexpr float kTrailMaxWidth = 48.0f;
	constexpr float kMaxContactMotion = 96.0f;
	constexpr uint8_t kImpactProjectile = 0;
	constexpr uint8_t kImpactShout = 1;
	constexpr uint8_t kImpactExplosion = 2;
	constexpr uint8_t kElementForce = 0;
	constexpr uint8_t kElementFire = 1;
	constexpr uint8_t kElementFrost = 2;
	constexpr uint8_t kElementShock = 3;
	constexpr float kMaxActorMotion = 48.0f;
	constexpr uint64_t kMotionForgetFrames = 120;
	constexpr uint64_t kShapeAuditFrames = 60;
	constexpr std::string_view kGrassControlPath = "Data/SKSE/Plugins/GrassControl.ini";
	constexpr std::string_view kGrassControlTextureKey = "Ray-cast-texture-forms";
	constexpr float kFootLength = 1.3f;
	constexpr float kFootAspect = 0.5f;
	constexpr float kSlopeProbe = 48.0f;
	constexpr float kBelowGroundLimit = 32.0f;
	constexpr float kSinkResponse = 0.12f;
	constexpr float kSinkHold = 0.6f;
	constexpr float kMinSink = 0.05f;
	constexpr float kBlanketSpacing = 32.0f;
	constexpr float kRainSoften = 0.5f;
	constexpr float kSnowHeightHold = 0.5f;
	constexpr float kLandMeshInterval = 0.25f;
	constexpr std::size_t kDecalsPerUpdate = 4;
	constexpr float kMinLandSpacing = 4.0f;
	constexpr float kNearLand = 192.0f;
	constexpr int32_t kLandReach = 32;

	bool IsLandscapeGeometry(RE::BSGeometry* a_geometry)
	{
		if (!a_geometry || a_geometry->GetGeometryRuntimeData().skinInstance)
			return false;
		auto property = a_geometry->GetGeometryRuntimeData().shaderProperty.get();
		auto material = property ? property->GetBaseMaterial() : nullptr;
		if (!material)
			return false;
		const auto feature = material->GetFeature();
		return feature == RE::BSShaderMaterial::Feature::kMultiTexLand || feature == RE::BSShaderMaterial::Feature::kMultiTexLandLODBlend;
	}

	bool IsVanillaSnow(const RE::TESLandTexture* a_texture)
	{
		const auto material = a_texture && a_texture->materialType ? a_texture->materialType->materialID : RE::MATERIAL_ID::kNone;
		return material == RE::MATERIAL_ID::kSnow || material == RE::MATERIAL_ID::kSnowStairs;
	}

	uint8_t ClassifyGround(RE::TESLandTexture* a_texture)
	{
		if (auto material = a_texture->materialType) {
			switch (material->materialID) {
			case RE::MATERIAL_ID::kMud:
				return kGroundMud;
			case RE::MATERIAL_ID::kSand:
				return kGroundSand;
			case RE::MATERIAL_ID::kAsh:
				return kGroundAsh;
			default:
				break;
			}
		}

		const char* path = a_texture->textureSet ? a_texture->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse) : nullptr;
		if (!path || !*path)
			return kGroundNone;
		std::string leaf(path);
		if (const auto slash = leaf.find_last_of("\\/"); slash != std::string::npos)
			leaf.erase(0, slash + 1);
		std::transform(leaf.begin(), leaf.end(), leaf.begin(), [](unsigned char a_c) { return static_cast<char>(std::tolower(a_c)); });
		if (leaf.find("snow") != std::string::npos)
			return kGroundNone;

		const auto contains = [&leaf](std::initializer_list<std::string_view> a_keywords) {
			return std::any_of(a_keywords.begin(), a_keywords.end(), [&leaf](std::string_view a_keyword) { return leaf.find(a_keyword) != std::string::npos; });
		};
		if (leaf.starts_with("ash") || contains({ "volcanicash", "ashland" }))
			return kGroundAsh;
		if (contains({ "mud", "coastoceanfloor", "frozenmarshlichen" }))
			return kGroundMud;
		if (contains({ "sand", "coastbeach01", "coastbeach02" }))
			return kGroundSand;
		return kGroundNone;
	}

	float LandNormalZ(RE::TES* a_tes, const RE::NiPoint3& a_position, float a_landZ)
	{
		float heightX0 = a_landZ, heightX1 = a_landZ, heightY0 = a_landZ, heightY1 = a_landZ;
		a_tes->GetLandHeight(RE::NiPoint3(a_position.x - kSlopeProbe, a_position.y, a_position.z), heightX0);
		a_tes->GetLandHeight(RE::NiPoint3(a_position.x + kSlopeProbe, a_position.y, a_position.z), heightX1);
		a_tes->GetLandHeight(RE::NiPoint3(a_position.x, a_position.y - kSlopeProbe, a_position.z), heightY0);
		a_tes->GetLandHeight(RE::NiPoint3(a_position.x, a_position.y + kSlopeProbe, a_position.z), heightY1);
		const float slopeX = (heightX1 - heightX0) / (2.0f * kSlopeProbe);
		const float slopeY = (heightY1 - heightY0) / (2.0f * kSlopeProbe);
		return 1.0f / std::sqrt(1.0f + slopeX * slopeX + slopeY * slopeY);
	}

	std::string_view TrimIniValue(std::string_view a_text)
	{
		constexpr std::string_view kTrimmed = " \t\r\n\"";
		const auto first = a_text.find_first_not_of(kTrimmed);
		if (first == std::string_view::npos)
			return {};
		return a_text.substr(first, a_text.find_last_not_of(kTrimmed) - first + 1);
	}

	bool EqualsIgnoreCase(std::string_view a_left, std::string_view a_right)
	{
		return a_left.size() == a_right.size() && std::equal(a_left.begin(), a_left.end(), a_right.begin(), [](char a_l, char a_r) {
			return std::tolower(static_cast<unsigned char>(a_l)) == std::tolower(static_cast<unsigned char>(a_r));
		});
	}

	std::vector<std::pair<RE::FormID, std::string>> ReadGrassControlTextures(bool& o_found)
	{
		std::vector<std::pair<RE::FormID, std::string>> entries;
		std::ifstream file{ std::filesystem::path(kGrassControlPath) };
		o_found = file.is_open();
		std::string line;
		while (o_found && std::getline(file, line)) {
			const std::string_view text = line;
			const auto equals = text.find('=');
			if (equals == std::string_view::npos || !EqualsIgnoreCase(TrimIniValue(text.substr(0, equals)), kGrassControlTextureKey))
				continue;
			std::string_view list = TrimIniValue(text.substr(equals + 1));
			while (!list.empty()) {
				const auto separator = list.find(';');
				const std::string_view entry = TrimIniValue(list.substr(0, separator));
				list = separator == std::string_view::npos ? std::string_view{} : list.substr(separator + 1);
				const auto colon = entry.find(':');
				if (colon == std::string_view::npos)
					continue;
				std::string_view id = TrimIniValue(entry.substr(0, colon));
				const std::string_view plugin = TrimIniValue(entry.substr(colon + 1));
				if (id.size() > 2 && id[0] == '0' && (id[1] == 'x' || id[1] == 'X'))
					id.remove_prefix(2);
				RE::FormID formID = 0;
				const auto [end, error] = std::from_chars(id.data(), id.data() + id.size(), formID, 16);
				if (error != std::errc{} || end != id.data() + id.size() || plugin.empty())
					continue;
				entries.emplace_back(formID, std::string(plugin));
			}
		}
		return entries;
	}

	bool IsActorLayer(RE::COL_LAYER a_layer)
	{
		return a_layer == RE::COL_LAYER::kCharController || a_layer == RE::COL_LAYER::kBiped || a_layer == RE::COL_LAYER::kBipedNoCC || a_layer == RE::COL_LAYER::kDeadBip;
	}

	float MeshCap(RE::TES* a_tes, float a_x, float a_y, float a_landZ, float a_height)
	{
		const float scale = RE::bhkWorld::GetWorldScale();
		RE::bhkPickData pick{};
		pick.rayInput.from = RE::hkVector4(a_x * scale, a_y * scale, (a_landZ + a_height + kCapFloor) * scale, 0.0f);
		pick.rayInput.to = RE::hkVector4(a_x * scale, a_y * scale, (a_landZ + kCapFloor) * scale, 0.0f);
		pick.rayInput.filterInfo.SetCollisionLayer(RE::COL_LAYER::kLOS);
		a_tes->Pick(pick);
		if (!pick.rayOutput.HasHit())
			return 1.0f;
		const auto layer = pick.rayOutput.rootCollidable->GetCollisionLayer();
		if (IsActorLayer(layer) || layer == RE::COL_LAYER::kTerrain || layer == RE::COL_LAYER::kGround)
			return 1.0f;
		const float above = a_height + kCapFloor - a_height * std::clamp(pick.rayOutput.hitFraction, 0.0f, 1.0f);
		return std::clamp((above - kCapFloor - kCapClearance) / a_height, 0.0f, 1.0f);
	}

	bool ClassifyElement(RE::MagicItem* a_spell, uint8_t& a_element)
	{
		if (!a_spell)
			return false;
		bool physical = false;
		for (const auto effect : a_spell->effects) {
			const auto base = effect ? effect->baseEffect : nullptr;
			if (!base || !base->IsHostile())
				continue;
			const auto& data = base->data;
			if (data.resistVariable == RE::ActorValue::kResistFire) {
				a_element = kElementFire;
				return true;
			}
			if (data.resistVariable == RE::ActorValue::kResistFrost) {
				a_element = kElementFrost;
				return true;
			}
			if (data.resistVariable == RE::ActorValue::kResistShock) {
				a_element = kElementShock;
				return true;
			}
			physical = physical || data.archetype == RE::EffectArchetypes::ArchetypeID::kStagger || data.archetype == RE::EffectArchetypes::ArchetypeID::kConcussion;
		}
		a_element = kElementForce;
		return physical;
	}

	bool GroundShout(RE::MagicItem* a_spell)
	{
		if (!a_spell || a_spell->GetSpellType() != RE::MagicSystem::SpellType::kVoicePower)
			return false;
		for (const auto effect : a_spell->effects) {
			const auto base = effect ? effect->baseEffect : nullptr;
			if (!base)
				continue;
			const auto projectile = base->data.projectileBase;
			if ((projectile && (projectile->IsCone() || projectile->IsFlamethrower())) || base->data.archetype == RE::EffectArchetypes::ArchetypeID::kStagger || base->data.archetype == RE::EffectArchetypes::ArchetypeID::kConcussion)
				return true;
		}
		return false;
	}

	RE::FormID SpaceOf(RE::TESObjectREFR* a_ref)
	{
		auto cell = a_ref ? a_ref->GetParentCell() : nullptr;
		if (!cell)
			return 0;
		auto world = cell->GetRuntimeData().worldSpace;
		return world ? world->GetFormID() : cell->GetFormID();
	}

	bool IsFinite(const RE::NiPoint3& a_point)
	{
		return std::isfinite(a_point.x) && std::isfinite(a_point.y) && std::isfinite(a_point.z);
	}

	struct ShapeSegment
	{
		RE::NiPoint3 low;
		RE::NiPoint3 high;
		float radius = 0.0f;
	};

	bool GetShapeSegment(RE::bhkNiCollisionObject* a_object, const RE::NiPoint3& a_centre, ShapeSegment& a_segment)
	{
		auto rigid = a_object && a_object->body ? a_object->body->AsBhkRigidBody() : nullptr;
		auto body = rigid ? skyrim_cast<RE::hkpRigidBody*>(rigid->referencedObject.get()) : nullptr;
		auto shape = body ? body->collidable.GetShape() : nullptr;
		if (!shape)
			return false;

		const auto& transform = body->motion.motionState.transform;
		float axes[3][4];
		float origin[4];
		_mm_storeu_ps(axes[0], transform.rotation.col0.quad);
		_mm_storeu_ps(axes[1], transform.rotation.col1.quad);
		_mm_storeu_ps(axes[2], transform.rotation.col2.quad);
		_mm_storeu_ps(origin, transform.translation.quad);
		const float scale = RE::bhkWorld::GetWorldScaleInverse();
		auto toWorld = [&](const RE::hkVector4& a_local) {
			float local[4];
			_mm_storeu_ps(local, a_local.quad);
			return RE::NiPoint3((origin[0] + axes[0][0] * local[0] + axes[1][0] * local[1] + axes[2][0] * local[2]) * scale, (origin[1] + axes[0][1] * local[0] + axes[1][1] * local[1] + axes[2][1] * local[2]) * scale, (origin[2] + axes[0][2] * local[0] + axes[1][2] * local[1] + axes[2][2] * local[2]) * scale);
		};

		if (shape->type == RE::hkpShapeType::kCapsule) {
			const auto capsule = static_cast<const RE::hkpCapsuleShape*>(shape);
			a_segment.low = toWorld(capsule->vertexA);
			a_segment.high = toWorld(capsule->vertexB);
			if (a_segment.low.z > a_segment.high.z)
				std::swap(a_segment.low, a_segment.high);
			a_segment.radius = capsule->radius * scale;
		} else {
			auto extent = [&](uint32_t a_axis) {
				const RE::hkVector4 positive{ axes[0][a_axis], axes[1][a_axis], axes[2][a_axis], 0.0f };
				const RE::hkVector4 negative{ -axes[0][a_axis], -axes[1][a_axis], -axes[2][a_axis], 0.0f };
				return 0.5f * (shape->GetMaximumProjection(positive) + shape->GetMaximumProjection(negative)) * scale;
			};
			const float reach = shape->GetMaximumProjection(RE::hkVector4{ -axes[0][2], -axes[1][2], -axes[2][2], 0.0f }) * scale;
			a_segment.radius = std::max(std::sqrt(std::max(extent(0) * extent(1), 0.0f)), 1.0f);
			a_segment.low = RE::NiPoint3(a_centre.x, a_centre.y, origin[2] * scale - reach + a_segment.radius);
			a_segment.high = a_segment.low;
		}
		return IsFinite(a_segment.low) && IsFinite(a_segment.high) && a_segment.radius > 0.0f && a_segment.radius < 128.0f;
	}

	bool ClearPath(RE::TES* a_tes, const RE::NiPoint3& a_from, const RE::NiPoint3& a_to)
	{
		const float scale = RE::bhkWorld::GetWorldScale();
		RE::bhkPickData pick{};
		pick.rayInput.from = RE::hkVector4(a_from.x * scale, a_from.y * scale, a_from.z * scale, 0.0f);
		pick.rayInput.to = RE::hkVector4(a_to.x * scale, a_to.y * scale, a_to.z * scale, 0.0f);
		pick.rayInput.filterInfo.SetCollisionLayer(RE::COL_LAYER::kLOS);
		a_tes->Pick(pick);
		return !pick.rayOutput.HasHit() || pick.rayOutput.hitFraction >= 0.98f;
	}

	struct Stroke
	{
		float x = 0.0f;
		float y = 0.0f;
		float motionX = 0.0f;
		float motionY = 0.0f;
		float radius = 0.0f;
		float strength = 0.0f;
	};

	struct Pattern
	{
		std::array<Stroke, 9> strokes{};
		size_t count = 0;
	};

	Pattern ExplosionPattern(float a_reach)
	{
		Pattern out{};
		if (!(a_reach > 0.0f) || !std::isfinite(a_reach))
			return out;
		out.strokes[out.count++] = { 0.0f, 0.0f, 0.0f, 0.0f, a_reach * 0.48f, 1.0f };
		for (int i = 0; i < 6; ++i) {
			const float angle = static_cast<float>(i) * 1.04719755f + 0.17f;
			const float x = std::cos(angle);
			const float y = std::sin(angle);
			out.strokes[out.count++] = { x * a_reach * 0.76f, y * a_reach * 0.76f, x * a_reach * 0.42f, y * a_reach * 0.42f, a_reach * 0.18f, (i % 2) ? 0.36f : 0.48f };
		}
		return out;
	}

	Pattern DirectionalPattern(float a_reach, float a_width, float a_forwardX, float a_forwardY, bool a_shout)
	{
		Pattern out{};
		const float length = std::hypot(a_forwardX, a_forwardY);
		if (!(a_reach > 0.0f) || !(a_width > 0.0f) || !std::isfinite(a_reach) || !std::isfinite(a_width) || !(length > 0.001f) || !std::isfinite(length))
			return out;
		const float fx = a_forwardX / length;
		const float fy = a_forwardY / length;
		const int lanes = a_shout ? 3 : 1;
		for (int lane = 0; lane < lanes; ++lane) {
			const float side = a_shout ? static_cast<float>(lane - 1) : 0.0f;
			for (int step = 0; step < 3; ++step) {
				const float t0 = static_cast<float>(step) / 3.0f;
				const float t1 = static_cast<float>(step + 1) / 3.0f;
				const float lateral0 = side * a_width * t0 * 0.52f;
				const float lateral1 = side * a_width * t1 * 0.52f;
				const float x0 = fx * a_reach * t0 - fy * lateral0;
				const float y0 = fy * a_reach * t0 + fx * lateral0;
				const float x1 = fx * a_reach * t1 - fy * lateral1;
				const float y1 = fy * a_reach * t1 + fx * lateral1;
				out.strokes[out.count++] = { x1, y1, x1 - x0, y1 - y0, a_width * (a_shout ? (0.14f + 0.13f * t1) : 0.5f), (1.0f - 0.5f * t1) * (side == 0.0f ? 1.0f : 0.65f) };
			}
		}
		return out;
	}

	bool LeavesAMark(RE::TESObjectREFR* a_ref)
	{
		if (auto projectile = a_ref->As<RE::Projectile>()) {
			const auto base = projectile->GetProjectileBase();
			const char* model = base ? base->GetModel() : nullptr;
			if (!model)
				return true;
			std::string_view name(model);
			if (const auto slash = name.find_last_of("/\\"); slash != std::string_view::npos)
				name.remove_prefix(slash + 1);
			return _strnicmp(name.data(), "bloodsprayprojectile", 20) != 0;
		}
		const auto base = a_ref->GetBaseObject();
		if (!base)
			return false;
		switch (base->GetFormType()) {
		case RE::FormType::Weapon:
		case RE::FormType::Armor:
		case RE::FormType::Ammo:
		case RE::FormType::Misc:
		case RE::FormType::Ingredient:
		case RE::FormType::AlchemyItem:
		case RE::FormType::Book:
		case RE::FormType::Scroll:
		case RE::FormType::SoulGem:
		case RE::FormType::KeyMaster:
		case RE::FormType::Apparatus:
		case RE::FormType::Light:
			return true;
		default:
			return false;
		}
	}

	RE::NiAVObject* FindSinkNode(RE::NiAVObject* a_root)
	{
		auto rootNode = a_root ? a_root->AsNode() : nullptr;
		if (!rootNode)
			return nullptr;
		static const RE::BSFixedString skeletonHolder{ "NPC" };
		static const RE::BSFixedString skeletonRoot{ "NPC Root [Root]" };
		for (const auto& child : rootNode->GetChildren()) {
			if (child && child->AsNode() && child->name == skeletonHolder)
				return child.get();
		}
		auto skeleton = rootNode->GetObjectByName(skeletonRoot);
		auto holder = skeleton ? skeleton->parent : nullptr;
		return holder && holder != rootNode && holder->parent == rootNode ? holder : nullptr;
	}

	float WeatherAmount(RE::TESWeather::WeatherDataFlag a_flag)
	{
		const auto* sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky);
		if (!sky || !sky->currentWeather)
			return 0.0f;
		const auto amount = [a_flag](const RE::TESWeather* a_weather) { return a_weather && a_weather->data.flags.any(a_flag) ? 1.0f : 0.0f; };
		const float current = amount(sky->currentWeather);
		return sky->lastWeather ? std::lerp(amount(sky->lastWeather), current, std::clamp(sky->currentWeatherPct, 0.0f, 1.0f)) : current;
	}
}

bool SnowDeformation::IsActiveContext() const
{
	if (!loaded || !gameSettings.Enabled || REL::Module::IsVR())
		return false;
	const auto* player = CS_ENGINE_READ(Player, CapturePoint, globals::game::player);
	if (!player || !player->Is3DLoaded() || Util::IsInterior())
		return false;
	const auto* cell = player->GetParentCell();
	return cell && !cell->IsInteriorCell() && player->GetWorldspace();
}

bool SnowDeformation::IsSnowCoverActive() const
{
	const auto& snowCover = globals::features::snowCover;
	return gameSettings.UseSnowCover && snowCover.loaded && snowCover.IsSnowReady();
}

void SnowDeformation::Capture(Snapshot::Builder& a_builder)
{
	auto& self = globals::features::snowDeformation;
	if (!self.loaded)
		return;
	{
		const std::scoped_lock lock(self.settingsLock);
		self.gameSettings = self.settings;
	}
	Block block{};
	block.active = self.IsActiveContext();
	if (block.active) {
		const auto* player = CS_ENGINE_READ(Player, CapturePoint, globals::game::player);
		block.worldspace = player->GetWorldspace()->GetFormID();
		block.position = player->GetPosition();
		block.settings = self.gameSettings;
		block.snowfall = WeatherAmount(RE::TESWeather::WeatherDataFlag::kSnow);
		block.rainfall = WeatherAmount(RE::TESWeather::WeatherDataFlag::kRainy);
		block.snowCover = self.IsSnowCoverActive();
		if (const auto& camera = a_builder.GameCamera(); camera.valid) {
			self.landEye = camera.position;
			self.landPixelScale = std::abs(camera.proj[5]) * 0.5f * Util::RenderSize().y;
		}
	}
	self.gatherRainfall = block.rainfall;
	self.gatherSnowCover = block.snowCover;
	self.gatherEnabled.store(block.active, std::memory_order_relaxed);
	if (block.active || self.gathered) {
		self.gathered = block.active;
		GameThread::Write(GameWrite::kSnowPrints, [] { globals::features::snowDeformation.GatherStamps(); });
	}
	a_builder.Set(std::move(block));
}

void SnowDeformation::TrackShapeMotion(const void* a_key, const RE::NiPoint3& a_position, bool a_contact, float& a_motionX, float& a_motionY)
{
	a_motionX = 0.0f;
	a_motionY = 0.0f;
	auto& tracked = shapeMotion[a_key];
	if (tracked.frame + 1 == gatherFrame) {
		const float dx = a_position.x - tracked.x;
		const float dy = a_position.y - tracked.y;
		const float limit = a_contact && tracked.contact ? kMaxContactMotion : kMaxActorMotion;
		if (dx * dx + dy * dy <= limit * limit) {
			a_motionX = dx;
			a_motionY = dy;
		}
	}
	tracked = { a_position.x, a_position.y, gatherFrame, a_contact };
}

void SnowDeformation::AppendActorStamps(RE::Actor* a_actor, const RE::NiPoint3& a_anchor, std::vector<Stamp>& a_stamps)
{
	if (!a_actor || a_stamps.size() >= kMaxStamps || a_actor->IsOnMount())
		return;

	auto root = a_actor->Get3D(false);
	auto tes = CS_ENGINE_READ(TES, Other, globals::game::tes);
	if (!root || !tes)
		return;

	const RE::NiPoint3 position = a_actor->GetPosition();
	const float reach = static_cast<float>(kWindowTiles) * kTileSize;
	if (std::abs(position.x - a_anchor.x) > reach || std::abs(position.y - a_anchor.y) > reach)
		return;

	float landZ = 0.0f;
	if (!tes->GetLandHeight(position, landZ))
		return;
	const float normalZ = LandNormalZ(tes, position, landZ);

	const float heading = a_actor->GetAngleZ();
	const float forwardX = std::sin(heading);
	const float forwardY = std::cos(heading);

	bool oriented = false;
	if (auto race = a_actor->GetRace()) {
		auto cached = bootedRaces.find(race->GetFormID());
		if (cached == bootedRaces.end())
			cached = bootedRaces.emplace(race->GetFormID(), race->HasKeywordString("ActorTypeNPC")).first;
		oriented = cached->second;
	}

	const float depth = std::clamp(gameSettings.Depth, 1.0f, 20.0f);
	const float rim = depth * kRimHeight;

	if (auto equipped = a_actor->GetEquippedObject(true); equipped && equipped->GetFormType() == RE::FormType::Light && !a_actor->IsDead()) {
		Stamp torch{};
		torch.x = position.x;
		torch.y = position.y;
		torch.radius = kTorchRadius;
		torch.depth = kHeatMelt * kTorchScale;
		torch.rim = -std::clamp(gameSettings.BlanketHeight, 0.0f, kMaxBlanketHeight) * kHeatDepthScale;
		torch.vanillaSnow = IsVanillaSnow(tes->GetLandTexture(position)) ? 1.0f : 0.0f;
		torch.landZ = landZ;
		torch.normalZ = normalZ;
		torch.kind = kKindMelt;
		a_stamps.push_back(torch);
		if (a_stamps.size() >= kMaxStamps)
			return;
	}

	const size_t firstStamp = a_stamps.size();
	const RE::FormID owner = a_actor->GetFormID();
	float applied = 0.0f;
	if (const auto sunk = actorSinks.find(owner); sunk != actorSinks.end() && sunk->second.applied)
		applied = sunk->second.sink;

	auto makeStamp = [&](const RE::NiPoint3& a_centre, float a_radius, float a_landZ, float a_motionX, float a_motionY) {
		Stamp stamp{};
		stamp.x = a_centre.x;
		stamp.y = a_centre.y;
		stamp.radius = a_radius;
		stamp.depth = depth;
		stamp.rim = rim;
		if (oriented) {
			stamp.forwardX = forwardX;
			stamp.forwardY = forwardY;
			stamp.radius *= kFootLength;
			stamp.halfWidth = stamp.radius * kFootAspect;
		}
		stamp.motionX = a_motionX;
		stamp.motionY = a_motionY;
		const auto texture = tes->GetLandTexture(a_centre);
		stamp.vanillaSnow = IsVanillaSnow(texture) ? 1.0f : 0.0f;
		stamp.road = IsRoad(texture);
		stamp.landZ = a_landZ;
		stamp.normalZ = normalZ;
		stamp.owner = owner;
		ApplyGround(stamp, texture);
		a_stamps.push_back(stamp);
	};

	const float wadeHeight = std::clamp(gameSettings.BlanketHeight, 0.0f, kMaxBlanketHeight);
	const float rootClearance = position.z - landZ;
	const bool trail = wadeHeight > 0.0f && rootClearance >= -kBelowGroundLimit && rootClearance < wadeHeight - kWadeMinDepth && !a_actor->IsDead() && !a_actor->IsInRagdollState();
	const void* trailKey = static_cast<const std::byte*>(static_cast<const void*>(a_actor)) + 1;
	float trailHeld = 0.0f;
	float trailX = 0.0f;
	float trailY = 0.0f;
	if (trail) {
		if (const auto held = shapeMotion.find(trailKey); held != shapeMotion.end() && held->second.frame + 1 == gatherFrame)
			trailHeld = held->second.width;
		TrackShapeMotion(trailKey, position, true, trailX, trailY);
	}
	const float trailLength = std::sqrt(trailX * trailX + trailY * trailY);
	const bool steered = trailLength > kTrailSteer;
	const float acrossX = steered ? trailY / trailLength : forwardY;
	const float acrossY = steered ? -trailX / trailLength : -forwardX;
	float trailWidth = 0.0f;
	auto widen = [&](const RE::NiPoint3& a_point, float a_radius) {
		const float side = std::abs((a_point.x - position.x) * acrossX + (a_point.y - position.y) * acrossY);
		trailWidth = std::max(trailWidth, side + a_radius * kWadeSpread);
	};
	auto boundRadius = [&]() {
		return std::clamp(a_actor->GetBoundMax().x - a_actor->GetBoundMin().x, 8.0f, 96.0f) * 0.25f;
	};

	auto makeWade = [&](const ShapeSegment& a_segment, float a_landZ, const void* a_key) {
		const float top = a_landZ + wadeHeight;
		const float lowBottom = a_segment.low.z - a_segment.radius;
		if (lowBottom > top - kWadeMinDepth)
			return;

		RE::NiPoint3 end = a_segment.high;
		if (a_segment.high.z - a_segment.radius > top) {
			const float t = (top - lowBottom) / std::max(a_segment.high.z - a_segment.low.z, 1e-3f);
			end = a_segment.low + (a_segment.high - a_segment.low) * std::clamp(t, 0.0f, 1.0f);
		}
		widen(a_segment.low, a_segment.radius);
		widen(end, a_segment.radius);

		const float width = a_segment.radius * kWadeSpread;
		const float spanX = end.x - a_segment.low.x;
		const float spanY = end.y - a_segment.low.y;
		const float span = std::sqrt(spanX * spanX + spanY * spanY);
		const RE::NiPoint3 centre(a_segment.low.x + spanX * 0.5f, a_segment.low.y + spanY * 0.5f, a_segment.low.z);

		float motionX = 0.0f;
		float motionY = 0.0f;
		TrackShapeMotion(a_key, centre, true, motionX, motionY);

		Stamp stamp{};
		stamp.x = centre.x;
		stamp.y = centre.y;
		stamp.radius = span * 0.5f + width;
		if (span > 1e-3f) {
			stamp.forwardX = spanX / span;
			stamp.forwardY = spanY / span;
			stamp.halfWidth = width;
		}
		stamp.clearance = std::max(lowBottom - a_landZ, 0.0f);
		stamp.rim = rim * std::clamp(1.0f - stamp.clearance / wadeHeight, 0.0f, 1.0f);
		stamp.motionX = motionX;
		stamp.motionY = motionY;
		const auto texture = tes->GetLandTexture(centre);
		stamp.vanillaSnow = IsVanillaSnow(texture) ? 1.0f : 0.0f;
		stamp.road = IsRoad(texture);
		stamp.landZ = a_landZ;
		stamp.normalZ = normalZ;
		stamp.owner = owner;
		stamp.kind = kKindWade;
		a_stamps.push_back(stamp);
	};

	contactScratch.clear();
	double bodyOffset = 0.0;
	uint32_t bodyCount = 0;
	for (const auto& shape : ActorCollisions(a_actor, root)) {
		auto a_object = shape.object.get();
		RE::NiPoint3 centre;
		float radius = 0.0f;
		if (!Util::GetShapeBound(a_object, centre, radius) || !(radius > 0.0f) || radius > 128.0f)
			continue;
		contactScratch.push_back({ a_object, centre, radius, a_object });

		if (applied > 0.0f) {
			if (auto body = a_object->body ? a_object->body->AsBhkRigidBody() : nullptr) {
				RE::hkVector4 origin;
				body->GetPosition(origin);
				float originValues[4];
				_mm_storeu_ps(originValues, origin.quad);
				bodyOffset += originValues[2] * RE::bhkWorld::GetWorldScaleInverse() - shape.owner->world.translate.z;
				++bodyCount;
			}
		}
	}

	const float lift = bodyCount > 0 && std::abs(bodyOffset / bodyCount) < 0.5 * applied ? applied : 0.0f;
	const float shapeReach = std::max(kFootReach, wadeHeight + kWadeReachMargin);
	const size_t reserve = trail ? 1 : 0;
	for (const auto& contact : contactScratch) {
		if (a_stamps.size() + reserve >= kMaxStamps || a_stamps.size() - firstStamp + reserve >= kMaxStampsPerActor)
			break;

		const float bottom = contact.centre.z + lift - contact.radius;
		if (bottom > position.z + shapeReach)
			continue;

		float shapeLandZ = 0.0f;
		const bool landed = tes->GetLandHeight(contact.centre, shapeLandZ) && bottom >= shapeLandZ - kBelowGroundLimit;
		const bool pressed = landed && bottom - shapeLandZ <= kGroundClearance;

		float motionX = 0.0f;
		float motionY = 0.0f;
		TrackShapeMotion(contact.key, contact.centre, pressed, motionX, motionY);
		const void* wadeKey = static_cast<const std::byte*>(contact.key) + 1;

		if (pressed) {
			makeStamp(contact.centre, contact.radius, shapeLandZ, motionX, motionY);
			if (wadeHeight > 0.0f) {
				float wadeX = 0.0f;
				float wadeY = 0.0f;
				TrackShapeMotion(wadeKey, contact.centre, true, wadeX, wadeY);
				widen(contact.centre, contact.radius);
			}
			continue;
		}

		ShapeSegment segment;
		if (landed && wadeHeight > 0.0f && GetShapeSegment(contact.object, contact.centre, segment)) {
			segment.low.z += lift;
			segment.high.z += lift;
			makeWade(segment, shapeLandZ, wadeKey);
		}
	}

	if (contactScratch.empty() && a_stamps.size() + reserve < kMaxStamps) {
		const bool pressed = position.z - landZ <= kGroundClearance && position.z - landZ >= -kBelowGroundLimit;
		float motionX = 0.0f;
		float motionY = 0.0f;
		TrackShapeMotion(a_actor, position, pressed, motionX, motionY);
		if (pressed)
			makeStamp(position, boundRadius(), landZ, motionX, motionY);
	}

	if (trail && a_stamps.size() < kMaxStamps) {
		const float deltaTime = std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, kMaxDeltaTime);
		float width = std::max(trailWidth, trailHeld - kTrailNarrowRate * deltaTime);
		if (!(width > 0.0f))
			width = boundRadius() * kWadeSpread;
		width = std::min(width, kTrailMaxWidth);
		shapeMotion[trailKey].width = width;

		if (trailLength > kTrailMinMotion) {
			Stamp stamp{};
			stamp.x = position.x;
			stamp.y = position.y;
			stamp.radius = width;
			stamp.clearance = std::max(rootClearance, 0.0f);
			stamp.rim = rim * std::clamp(1.0f - stamp.clearance / wadeHeight, 0.0f, 1.0f);
			stamp.motionX = trailX;
			stamp.motionY = trailY;
			const auto texture = tes->GetLandTexture(position);
			stamp.vanillaSnow = IsVanillaSnow(texture) ? 1.0f : 0.0f;
			stamp.road = IsRoad(texture);
			stamp.landZ = landZ;
			stamp.normalZ = normalZ;
			stamp.owner = owner;
			stamp.kind = kKindWade;
			stamp.trail = true;
			a_stamps.push_back(stamp);
		}
	}
}

const std::vector<SnowDeformation::CachedShape>& SnowDeformation::ActorCollisions(RE::Actor* a_actor, RE::NiAVObject* a_root)
{
	auto& entry = actorShapes[a_actor->GetFormID()];
	const bool ragdoll = a_actor->IsInRagdollState();
	bool rebuild = entry.root.get() != a_root || entry.ragdoll != ragdoll || dirtyScratch.contains(a_actor->GetFormID());
	if (!rebuild && gatherFrame >= entry.audit) {
		for (const auto& shape : entry.shapes) {
			RE::NiAVObject* owner = shape.owner.get();
			if (owner->collisionObject.get() != shape.object.get()) {
				rebuild = true;
				break;
			}
			uint32_t depth = 0;
			while (owner && owner != a_root && depth++ < 256)
				owner = owner->parent;
			if (owner != a_root) {
				rebuild = true;
				break;
			}
		}
		entry.audit = gatherFrame + kShapeAuditFrames + (a_actor->GetFormID() % 17);
	}
	if (rebuild) {
		entry.shapes.clear();
		entry.root.reset(a_root);
		entry.ragdoll = ragdoll;
		entry.audit = gatherFrame + kShapeAuditFrames + (a_actor->GetFormID() % 17);
		Util::TraverseCollision(a_root, [&](RE::bhkNiCollisionObject* a_object) -> RE::BSVisit::BSVisitControl {
			if (a_object->sceneObject && a_object->AsBhkBlendCollisionObject())
				entry.shapes.push_back({ RE::NiPointer<RE::bhkNiCollisionObject>(a_object), RE::NiPointer<RE::NiAVObject>(a_object->sceneObject) });
			return RE::BSVisit::BSVisitControl::kContinue;
		});
	}
	entry.seen = gatherFrame;
	return entry.shapes;
}

RE::BSEventNotifyControl SnowDeformation::EquipSink::ProcessEvent(const RE::TESEquipEvent* a_event, RE::BSTEventSource<RE::TESEquipEvent>*)
{
	if (a_event && a_event->actor) {
		auto& singleton = globals::features::snowDeformation;
		std::scoped_lock lock(singleton.dirtyLock);
		if (singleton.dirtyActors.size() < 4096)
			singleton.dirtyActors.insert(a_event->actor->GetFormID());
	}
	return RE::BSEventNotifyControl::kContinue;
}

void SnowDeformation::GatherStamps()
{
	if (loadClearMotion.exchange(false, std::memory_order_relaxed)) {
		shapeMotion.clear();
		actorShapes.clear();
		RestoreActorSinks();
	}
	if (!gatherEnabled.load(std::memory_order_relaxed)) {
		shapeMotion.clear();
		actorShapes.clear();
		RestoreActorSinks();
		if (!snowHeights.empty())
			UpdateSnowHeights({}, 1.0e6f);
		landMesh.Clear();
		landLevels = {};
		UpdateDecals(true);
		std::scoped_lock lock(stampLock);
		pendingStamps.clear();
		measuredSinks.clear();
		measuredRaise.clear();
		return;
	}

	++gatherFrame;
	for (auto it = shapeMotion.begin(); it != shapeMotion.end();)
		it = (it->second.frame + kMotionForgetFrames < gatherFrame) ? shapeMotion.erase(it) : std::next(it);
	{
		std::scoped_lock lock(dirtyLock);
		dirtyScratch.swap(dirtyActors);
		dirtyActors.clear();
	}

	gatherStamps.clear();
	std::vector<RE::ActorPtr> actors;
	auto player = CS_ENGINE_READ(Player, Other, globals::game::player);
	if (player && player->Is3DLoaded()) {
		const RE::NiPoint3 anchor = player->GetPosition();
		AppendImpactStamps(gatherStamps);
		if (auto handle = player->GetHandle().get())
			actors.push_back(handle);
		RE::ActorPtr mount;
		if (player->IsOnMount() && player->GetMount(mount) && mount && mount->Is3DLoaded())
			actors.push_back(mount);
		const size_t fixedActors = actors.size();

		if (gameSettings.IncludeNPCs) {
			if (auto lists = CS_ENGINE_READ(Data, Other, RE::ProcessLists::GetSingleton())) {
				for (auto& handle : lists->highActorHandles) {
					auto actor = handle.get();
					if (actor && actor.get() != player && actor != mount && actor->Is3DLoaded())
						actors.push_back(actor);
				}
			}
			std::sort(actors.begin() + fixedActors, actors.end(), [&anchor](const RE::ActorPtr& a_lhs, const RE::ActorPtr& a_rhs) {
				return anchor.GetSquaredDistance(a_lhs->GetPosition()) < anchor.GetSquaredDistance(a_rhs->GetPosition());
			});
		}

		for (const auto& actor : actors) {
			AppendActorStamps(actor.get(), anchor, gatherStamps);
			if (gatherStamps.size() >= kMaxStamps)
				break;
		}
		if (gameSettings.IncludeObjects)
			AppendObjectStamps(gatherStamps);
		AppendHeatStamps(gatherStamps);
	}
	UpdateActorSinks(actors);
	MeasureBlanket();
	dirtyScratch.clear();
	for (auto it = actorShapes.begin(); it != actorShapes.end();)
		it = it->second.seen != gatherFrame ? actorShapes.erase(it) : std::next(it);

	for (auto& stamp : gatherStamps)
		stamp.coverage = gatherSnowCover ? SnowCoverUpperBound(static_cast<float>(stamp.x), static_cast<float>(stamp.y), stamp.landZ, stamp.normalZ, StampReach(stamp.radius, stamp.halfWidth, kCellSize * kCoarseScale)) : 0.0f;
	UpdateDecals(false);
	if (player)
		UpdateLandMesh();

	std::scoped_lock lock(stampLock);
	// The render side may not have taken the last update's yet.
	pendingStamps.insert(pendingStamps.end(), gatherStamps.begin(), gatherStamps.end());
	if (pendingStamps.size() > kMaxStamps)
		pendingStamps.erase(pendingStamps.begin(), pendingStamps.end() - kMaxStamps);
}

void SnowDeformation::MeasureBlanket()
{
	{
		std::scoped_lock lock(stampLock);
		blanketScratch.swap(blanketRequests);
		blanketRequests.clear();
	}
	auto tes = CS_ENGINE_READ(TES, Other, globals::game::tes);
	if (const auto* player = CS_ENGINE_READ(Player, Other, globals::game::player); player && gatherSnowCover) {
		const auto position = player->GetPosition();
		blanketSnowPossible.store(SnowCoverUpperBound(position.x, position.y, blanketMaxLand.load(std::memory_order_relaxed), 1.0f, kBlanketCell * static_cast<float>(kBlanketTexels / 2)) > 0.0f, std::memory_order_relaxed);
	} else {
		blanketSnowPossible.store(false, std::memory_order_relaxed);
	}
	if (blanketScratch.empty() || !tes)
		return;

	const float height = std::clamp(gameSettings.BlanketHeight, 0.0f, kMaxBlanketHeight);
	std::vector<BlanketResult> results;
	results.reserve(blanketScratch.size());
	for (const auto& request : blanketScratch) {
		BlanketResult result{};
		result.x = request.x;
		result.y = request.y;
		const RE::NiPoint3 point(static_cast<float>(request.x) * kBlanketCell, static_cast<float>(request.y) * kBlanketCell, 0.0f);
		float landZ = request.landZ;
		bool landValid = !request.wantLand;
		if (request.wantLand) {
			result.hasLand = true;
			if (tes->GetLandHeight(point, landZ) && std::isfinite(landZ)) {
				result.landZ = landZ;
				result.snow = SnowShare(tes, point);
				result.road = RoadShare(tes, point);
				landValid = true;
			}
		}
		if (request.wantCap && landValid) {
			result.hasCap = true;
			result.cap = height > 0.0f ? MeshCap(tes, point.x, point.y, landZ, height) : 1.0f;
		}
		results.push_back(result);
	}
	blanketScratch.clear();

	std::scoped_lock lock(stampLock);
	if (blanketResults.size() < 4 * (kBlanketLandBudget + kCapRaysPerFrame))
		blanketResults.insert(blanketResults.end(), results.begin(), results.end());
}

void SnowDeformation::AppendObjectStamps(std::vector<Stamp>& a_stamps)
{
	auto tes = CS_ENGINE_READ(TES, Other, globals::game::tes);
	auto player = CS_ENGINE_READ(Player, Other, globals::game::player);
	if (!tes || !player || a_stamps.size() >= kMaxStamps)
		return;

	if (objectScanFrame == 0 || gatherFrame - objectScanFrame >= kObjectScanFrames) {
		objectScanFrame = gatherFrame;
		const RE::NiPoint3 anchor = player->GetPosition();
		std::vector<std::pair<float, RE::ObjectRefHandle>> found;
		tes->ForEachReferenceInRange(player, kObjectReach, [&](RE::TESObjectREFR* a_ref) {
			if (found.size() >= kMaxObjectRefs)
				return RE::BSContainer::ForEachResult::kStop;
			if (a_ref && !a_ref->As<RE::Actor>() && a_ref->Is3DLoaded() && !a_ref->IsDisabled() && !a_ref->IsMarkedForDeletion() && LeavesAMark(a_ref))
				found.emplace_back(anchor.GetSquaredDistance(a_ref->GetPosition()), a_ref->CreateRefHandle());
			return RE::BSContainer::ForEachResult::kContinue;
		});
		std::sort(found.begin(), found.end(), [](const auto& a_lhs, const auto& a_rhs) { return a_lhs.first < a_rhs.first; });
		objectRefs.clear();
		for (const auto& entry : found)
			objectRefs.push_back(entry.second);
	}

	const float depth = std::clamp(gameSettings.Depth, 1.0f, 20.0f);
	const float rim = depth * kRimHeight;
	const float carve = std::clamp(gameSettings.BlanketHeight, 0.0f, kMaxBlanketHeight);
	for (const auto& handle : objectRefs) {
		if (a_stamps.size() >= kMaxStamps)
			break;
		auto ref = handle.get();
		auto root = ref && ref->Is3DLoaded() ? ref->Get3D() : nullptr;
		if (!root)
			continue;

		contactScratch.clear();
		Util::TraverseCollision(root, [&](RE::bhkNiCollisionObject* a_object) -> RE::BSVisit::BSVisitControl {
			RE::NiPoint3 centre;
			float radius = 0.0f;
			if (Util::GetShapeBound(a_object, centre, radius) && radius > 0.1f && radius <= 128.0f)
				contactScratch.push_back({ a_object, centre, radius });
			return RE::BSVisit::BSVisitControl::kContinue;
		});
		if (contactScratch.empty()) {
			const auto& bound = root->worldBound;
			if (!(bound.radius > 0.1f) || bound.radius > 128.0f)
				continue;
			contactScratch.push_back({ root, bound.center, bound.radius });
		}
		std::sort(contactScratch.begin(), contactScratch.end(), [](const Contact& a_lhs, const Contact& a_rhs) { return a_lhs.radius > a_rhs.radius; });
		if (contactScratch.size() > kMaxObjectShapes)
			contactScratch.resize(kMaxObjectShapes);

		float bottom = contactScratch[0].centre.z - contactScratch[0].radius;
		for (const auto& contact : contactScratch)
			bottom = std::min(bottom, contact.centre.z - contact.radius);
		const RE::NiPoint3 probe = contactScratch[0].centre;
		float landZ = 0.0f;
		if (!tes->GetLandHeight(probe, landZ))
			continue;
		const float drop = bottom - landZ;
		if (drop > kObjectContact || drop < -(carve + kBelowGroundLimit))
			continue;

		const float normalZ = LandNormalZ(tes, probe, landZ);
		const auto texture = tes->GetLandTexture(probe);
		const float vanillaSnow = IsVanillaSnow(texture) ? 1.0f : 0.0f;
		const bool road = IsRoad(texture);
		for (const auto& contact : contactScratch) {
			if (a_stamps.size() >= kMaxStamps)
				break;
			Stamp stamp{};
			stamp.x = contact.centre.x;
			stamp.y = contact.centre.y;
			stamp.radius = contact.radius;
			stamp.depth = depth;
			stamp.rim = rim;
			TrackShapeMotion(contact.key, contact.centre, false, stamp.motionX, stamp.motionY);
			stamp.vanillaSnow = vanillaSnow;
			stamp.road = road;
			stamp.landZ = landZ;
			stamp.normalZ = normalZ;
			ApplyGround(stamp, texture);
			a_stamps.push_back(stamp);
		}
	}
}

void SnowDeformation::AppendHeatStamps(std::vector<Stamp>& a_stamps)
{
	const auto& snowCover = globals::features::snowCover;
	auto tes = CS_ENGINE_READ(TES, Other, globals::game::tes);
	if (!tes || !snowCover.loaded || !snowCover.fireMeltSettings.Enabled || a_stamps.size() >= kMaxStamps)
		return;

	const auto& fires = snowCover.perFrame.fireMelt;
	const float meltFloor = -std::clamp(gameSettings.BlanketHeight, 0.0f, kMaxBlanketHeight) * kHeatDepthScale;
	const uint32_t count = std::min<uint32_t>(fires.Count, static_cast<uint32_t>(std::size(fires.Spheres)));
	for (uint32_t i = 0; i < count && a_stamps.size() < kMaxStamps; ++i) {
		const auto& sphere = fires.Spheres[i];
		const RE::NiPoint3 position(sphere.x, sphere.y, sphere.z);
		float landZ = 0.0f;
		if (!tes->GetLandHeight(position, landZ) || std::abs(position.z - landZ) > 128.0f)
			continue;
		Stamp stamp{};
		stamp.x = position.x;
		stamp.y = position.y;
		stamp.radius = std::clamp(sphere.w * fires.RadiusScale * 0.5f, 8.0f, kExplosionMaxRadius);
		stamp.depth = kHeatMelt;
		stamp.rim = meltFloor;
		stamp.vanillaSnow = IsVanillaSnow(tes->GetLandTexture(position)) ? 1.0f : 0.0f;
		stamp.landZ = landZ;
		stamp.normalZ = LandNormalZ(tes, position, landZ);
		stamp.kind = kKindMelt;
		a_stamps.push_back(stamp);
	}
}

void SnowDeformation::QueueImpact(ImpactEvent a_event)
{
	if (!gatherEnabled.load(std::memory_order_relaxed) || !a_event.space || !IsFinite(a_event.position) || !IsFinite(a_event.direction))
		return;
	a_event.time = std::chrono::steady_clock::now();
	std::scoped_lock lock(impactLock);
	for (size_t i = 0; i < impactCount; ++i) {
		const auto& previous = impactQueue[(impactHead + i) % impactQueue.size()];
		if (previous.source == a_event.source && previous.kind == a_event.kind && a_event.time - previous.time < std::chrono::milliseconds(100) && previous.position.GetSquaredDistance(a_event.position) < 256.0f)
			return;
	}
	if (impactCount == impactQueue.size())
		return;
	impactQueue[(impactHead + impactCount++) % impactQueue.size()] = a_event;
}

void SnowDeformation::AppendImpactStamps(std::vector<Stamp>& a_stamps)
{
	if (a_stamps.size() + 9 > kMaxStamps)
		return;
	ImpactEvent event{};
	bool found = false;
	{
		std::scoped_lock lock(impactLock);
		while (impactCount > 0) {
			event = impactQueue[impactHead];
			impactHead = (impactHead + 1) % impactQueue.size();
			--impactCount;
			if (std::chrono::steady_clock::now() - event.time < std::chrono::seconds(1)) {
				found = true;
				break;
			}
		}
	}
	if (found)
		BuildImpact(event, a_stamps);
}

void SnowDeformation::BuildImpact(const ImpactEvent& a_event, std::vector<Stamp>& a_stamps)
{
	auto tes = CS_ENGINE_READ(TES, Other, globals::game::tes);
	auto player = CS_ENGINE_READ(Player, Other, globals::game::player);
	if (!tes || !player || a_event.space != SpaceOf(player) || player->GetPosition().GetSquaredDistance(a_event.position) > kImpactReach * kImpactReach)
		return;
	float landZ = 0.0f;
	if (!tes->GetLandHeight(a_event.position, landZ))
		return;
	const float above = a_event.position.z - landZ;

	float reach = kImpactRadius;
	float depth = kImpactDepth;
	Pattern pattern{};
	if (a_event.kind == kImpactExplosion) {
		reach = std::clamp(a_event.radius * kExplosionRadiusScale, 0.0f, kExplosionMaxRadius);
		if (!(reach > 1.0f) || above < -16.0f || above >= reach)
			return;
		reach = std::sqrt(std::max(0.0f, reach * reach - above * above));
		depth = kExplosionDepth;
		pattern = ExplosionPattern(reach);
	} else if (a_event.kind == kImpactShout) {
		if (a_event.direction.z > 0.45f || above < 0.0f || above > 150.0f)
			return;
		reach = kShoutRange;
		depth = kShoutDepth;
		pattern = DirectionalPattern(reach, kShoutWidth, a_event.direction.x, a_event.direction.y, true);
	} else {
		if (above < -16.0f || above > 48.0f)
			return;
		const float planar = std::hypot(a_event.direction.x, a_event.direction.y);
		if (planar > std::abs(a_event.direction.z) * 0.35f && planar > 0.001f)
			pattern = DirectionalPattern(reach * 1.8f, reach, a_event.direction.x, a_event.direction.y, false);
		else
			pattern.strokes[pattern.count++] = { 0.0f, 0.0f, 0.0f, 0.0f, reach, 1.0f };
	}

	const float elementScale = a_event.element == kElementFrost ? 0.45f : (a_event.element == kElementFire ? 0.7f : 1.0f);
	const float blanket = std::clamp(gameSettings.BlanketHeight, 0.0f, kMaxBlanketHeight);
	const float support = 1.0f + 2.0f * kRimWidth;
	for (size_t i = 0; i < pattern.count && a_stamps.size() < kMaxStamps; ++i) {
		const auto& stroke = pattern.strokes[i];
		RE::NiPoint3 point(a_event.position.x + stroke.x, a_event.position.y + stroke.y, landZ);
		float groundZ = 0.0f;
		if (!tes->GetLandHeight(point, groundZ))
			continue;
		point.z = groundZ + 3.0f;
		if (a_event.kind == kImpactShout) {
			const float distance = std::hypot(stroke.x, stroke.y);
			const float planar = std::max(std::hypot(a_event.direction.x, a_event.direction.y), 0.01f);
			const float beamZ = a_event.position.z + a_event.direction.z * distance / planar;
			if (beamZ - groundZ > 140.0f || beamZ - groundZ < -40.0f)
				continue;
		}
		RE::NiPoint3 origin = a_event.position;
		origin.z += 8.0f;
		if (!ClearPath(tes, origin, point))
			continue;

		Stamp stamp{};
		stamp.x = point.x;
		stamp.y = point.y;
		stamp.radius = stroke.radius / support;
		if (stamp.radius <= 0.5f)
			continue;
		stamp.motionX = stroke.motionX;
		stamp.motionY = stroke.motionY;
		stamp.depth = std::clamp(depth * elementScale * stroke.strength, 0.0f, kImpactMaxDepth);
		if (a_event.element == kElementFire)
			stamp.depth = std::clamp(std::max(stamp.depth, blanket * kImpactSnowMelt * stroke.strength), 0.0f, kImpactMaxDepth);
		stamp.rim = stamp.depth * kImpactRimScale;
		const auto texture = tes->GetLandTexture(point);
		stamp.vanillaSnow = IsVanillaSnow(texture) ? 1.0f : 0.0f;
		stamp.road = IsRoad(texture);
		stamp.landZ = groundZ;
		stamp.normalZ = LandNormalZ(tes, point, groundZ);
		ApplyGround(stamp, texture);
		a_stamps.push_back(stamp);
	}
}

bool SnowDeformation::IsSinkBlocked(RE::Actor* a_actor) const
{
	if (!gameSettings.SinkActors || a_actor->IsDead() || a_actor->IsInRagdollState() || a_actor->IsOnMount())
		return true;
	if (auto state = a_actor->AsActorState(); state && state->GetSitSleepState() != RE::SIT_SLEEP_STATE::kNormal)
		return true;
	auto controller = a_actor->GetCharController();
	if (!controller)
		return true;
	const auto support = controller->supportBody.get();
	return support && support->collidable.GetCollisionLayer() != RE::COL_LAYER::kTerrain;
}

void SnowDeformation::ApplySink(RE::TESObjectREFR* a_ref, ActorSink& a_state, float a_sink)
{
	auto root = a_ref ? a_ref->Get3D(false) : nullptr;
	auto node = FindSinkNode(root);
	if (!node) {
		a_state.applied = false;
		return;
	}

	const RE::NiPoint3 current = node->local.translate;
	const RE::NiPoint3 base = a_state.applied && current == a_state.written ? current - a_state.offset : current;
	RE::NiPoint3 offset;
	if (a_sink > 0.0f) {
		const auto& world = root->world;
		const float scale = world.scale > 1e-3f ? world.scale : 1.0f;
		offset = RE::NiPoint3(world.rotate.entry[2][0], world.rotate.entry[2][1], world.rotate.entry[2][2]) * (-a_sink / scale);
	}
	node->local.translate = base + offset;
	a_state.written = node->local.translate;
	a_state.offset = offset;
	a_state.applied = a_sink > 0.0f;
}

void SnowDeformation::RestoreActorSinks()
{
	for (auto& [id, state] : actorSinks) {
		if (state.applied) {
			if (auto ref = state.handle.get())
				ApplySink(ref.get(), state, 0.0f);
		}
	}
	actorSinks.clear();
	sunkActors = 0;
	deepestSink = 0.0f;
}

void SnowDeformation::UpdateActorSinks(const std::vector<RE::ActorPtr>& a_actors)
{
	gatherMeasured.clear();
	gatherRaise.clear();
	{
		std::scoped_lock lock(stampLock);
		gatherMeasured.swap(measuredSinks);
		gatherRaise.swap(measuredRaise);
	}

	++sinkFrame;
	auto* ui = CS_ENGINE_READ(UI, Other, globals::game::ui);
	const bool paused = ui && ui->GameIsPaused();
	const float deltaTime = paused ? 0.0f : std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, kMaxDeltaTime);
	UpdateSnowHeights(a_actors, deltaTime);
	const float response = deltaTime > 0.0f ? 1.0f - std::exp(-deltaTime / kSinkResponse) : 0.0f;
	constexpr float amount = 1.0f;
	sunkActors = 0;
	deepestSink = 0.0f;

	for (const auto& actor : a_actors) {
		const RE::FormID id = actor->GetFormID();
		const auto measured = gatherMeasured.find(id);
		const bool blocked = IsSinkBlocked(actor.get());
		auto found = actorSinks.find(id);
		if (found == actorSinks.end()) {
			if (blocked || measured == gatherMeasured.end() || measured->second * amount < kMinSink)
				continue;
			found = actorSinks.emplace(id, ActorSink{ .handle = actor->GetHandle() }).first;
		}

		auto& state = found->second;
		state.frame = sinkFrame;
		if (blocked) {
			state.target = 0.0f;
		} else if (measured != gatherMeasured.end()) {
			state.target = measured->second * amount;
			state.sinceMeasure = 0.0f;
		} else if ((state.sinceMeasure += deltaTime) > kSinkHold) {
			state.target = 0.0f;
		}
		state.sink += (state.target - state.sink) * response;
		if (state.target <= 0.0f && state.sink < kMinSink)
			state.sink = 0.0f;

		ApplySink(actor.get(), state, state.sink);
		if (state.applied) {
			++sunkActors;
			deepestSink = std::max(deepestSink.load(), state.sink);
		}
	}

	for (auto it = actorSinks.begin(); it != actorSinks.end();) {
		auto& state = it->second;
		if (state.frame == sinkFrame && (state.applied || state.target > 0.0f)) {
			++it;
			continue;
		}
		if (state.frame != sinkFrame && state.applied) {
			if (auto ref = state.handle.get())
				ApplySink(ref.get(), state, 0.0f);
		}
		it = actorSinks.erase(it);
	}
}

float SnowDeformation::SnowCoverUpperBound(float a_x, float a_y, float a_landZ, float a_normalZ, float a_reach) const
{
	const auto& snowCover = globals::features::snowCover;
	const auto& perFrame = snowCover.perFrame;
	const auto& world = perFrame.wsettings;
	float map = world.mapZscale < 0.0f ? 0.0f : 1.0f;
	const float u0 = (a_x - a_reach) * world.mapScale.x + world.mapOffset.x;
	const float u1 = (a_x + a_reach) * world.mapScale.x + world.mapOffset.x;
	const float v0 = (a_y - a_reach) * world.mapScale.y + world.mapOffset.y;
	const float v1 = (a_y + a_reach) * world.mapScale.y + world.mapOffset.y;
	if (const auto value = world.mapZscale >= 0.0f ? snowCover.GetSnowMapMaximum(u0, v0, u1, v1) : std::nullopt)
		map = *value;

	const float environment = (a_landZ - perFrame.settings.SnowHeightOffset + (map - 0.5f) * world.mapZscale + perFrame.SeasonalAltitude) / std::max(world.BlendSmoothness, 1.0f);
	const float weather = std::clamp(perFrame.TimeSnowing * std::max(world.MinAngle, a_normalZ), -1.0f, 1.0f);
	const float slope = std::clamp((a_normalZ - world.MinAngle) / std::max(world.MaxAngle - world.MinAngle, 1e-4f), 0.0f, 1.0f);
	return std::clamp(std::max(environment, weather), 0.0f, 1.0f) * slope * slope * (3.0f - 2.0f * slope);
}

void SnowDeformation::UpdateLandMesh()
{
	using SnowDeformationLand::LandLevels;
	landMesh.Poll();
	landPieces.store(landMesh.Pieces(), std::memory_order_relaxed);
	landTriangles.store(landMesh.Triangles(), std::memory_order_relaxed);
	landElapsed += std::max(RE::GetSecondsSinceLastFrame(), 0.0f);
	if (landElapsed < kLandMeshInterval || !landMesh.Idle() || landPixelScale <= 0.0f)
		return;
	landElapsed = 0.0f;

	std::shared_ptr<const LandActivity> activity;
	bool blanket = false;
	{
		std::scoped_lock lock(stampLock);
		activity = landActivity;
		blanket = landBlanket;
	}
	LandLevels wanted;
	if (blanket || activity) {
		const float pixels = std::clamp(gameSettings.TrianglePixels, 2.0f, 32.0f) / landPixelScale;
		const int32_t centreX = FloorDiv(landEye.x, LandLevels::kCell), centreY = FloorDiv(landEye.y, LandLevels::kCell);
		for (int32_t y = centreY - kLandReach; y <= centreY + kLandReach; ++y) {
			for (int32_t x = centreX - kLandReach; x <= centreX + kLandReach; ++x) {
				const float offsetX = std::max(std::abs((static_cast<float>(x) + 0.5f) * LandLevels::kCell - landEye.x) - 0.5f * LandLevels::kCell, 0.0f);
				const float offsetY = std::max(std::abs((static_cast<float>(y) + 0.5f) * LandLevels::kCell - landEye.y) - 0.5f * LandLevels::kCell, 0.0f);
				const float distance = std::hypot(offsetX, offsetY);
				float spacing = LandLevels::kCell;
				if (blanket && std::max(offsetX, offsetY) < kBlanketFadeEnd)
					spacing = kBlanketSpacing;
				if (distance < kNearLand || (activity && activity->cells.test(LandLevels::IndexOf(x, y))))
					spacing = std::min(spacing, std::clamp(pixels * distance, kMinLandSpacing, kBlanketSpacing));
				const auto level = static_cast<uint8_t>(std::clamp(std::lround(std::log2(LandLevels::kCell / spacing)), 0l, static_cast<long>(LandLevels::kMaxLevel)));
				const auto current = landLevels.At(x, y);
				wanted.At(x, y) = level > 0 && current == level + 1 ? current : level;
			}
		}
	}
	landMesh.Update(wanted, landEye.x, landEye.y);
	landLevels = wanted;
}

void SnowDeformation::UpdateDecals(bool a_clear)
{
	std::vector<RE::NiPointer<RE::BSGeometry>> gone, refine;
	{
		const std::scoped_lock lock(decalLock);
		for (auto it = decalGeometries.begin(); it != decalGeometries.end();) {
			auto& decal = it->second;
			if (a_clear || decal.geometry->GetRefCount() <= 1) {
				if (decal.refined)
					gone.push_back(decal.geometry);
				it = decalGeometries.erase(it);
				continue;
			}
			if (!decal.refined && refine.size() < kDecalsPerUpdate) {
				decal.refined = true;
				refine.push_back(decal.geometry);
			}
			++it;
		}
	}
	for (const auto& geometry : gone)
		DrawcallLimitFix::SetGeometryMesh(*geometry, nullptr);
	for (const auto& geometry : refine)
		if (const auto* shape = geometry->AsTriShape())
			if (const auto mesh = SnowDeformationLand::RefineDecal(*shape))
				DrawcallLimitFix::SetGeometryMesh(*geometry, &*mesh);
}

bool SnowDeformation::IsLandDecal(const void* a_geometry) const
{
	std::scoped_lock lock(decalLock);
	return decalGeometries.contains(static_cast<const RE::BSGeometry*>(a_geometry));
}

void SnowDeformation::GameLoaded()
{
	loadClearField.store(true, std::memory_order_relaxed);
	loadClearMotion.store(true, std::memory_order_relaxed);
}

template <class T>
RE::Projectile::ImpactData* SnowDeformation::Hooks::Projectile_AddImpact<T>::thunk(RE::Projectile* a_projectile, RE::TESObjectREFR* a_ref, const RE::NiPoint3& a_position, const RE::NiPoint3& a_velocity, RE::hkpCollidable* a_collidable, int32_t a_arg6, uint32_t a_arg7)
{
	auto& singleton = globals::features::snowDeformation;
	if (a_projectile && singleton.gatherEnabled.load(std::memory_order_relaxed)) {
		auto spell = a_projectile->GetProjectileRuntimeData().spell;
		uint8_t element = 0;
		if (ClassifyElement(spell, element) && !a_projectile->GetProjectileRuntimeData().explosion) {
			ImpactEvent event{};
			event.kind = kImpactProjectile;
			event.element = element;
			event.voice = spell->GetSpellType() == RE::MagicSystem::SpellType::kVoicePower;
			event.position = a_position;
			event.direction = a_velocity;
			event.source = a_projectile->GetFormID();
			event.space = SpaceOf(a_projectile);
			singleton.QueueImpact(event);
		}
	}
	return func(a_projectile, a_ref, a_position, a_velocity, a_collidable, a_arg6, a_arg7);
}

void SnowDeformation::Hooks::Explosion_Initialize::thunk(RE::Explosion* a_explosion)
{
	func(a_explosion);
	auto& singleton = globals::features::snowDeformation;
	if (!a_explosion || !singleton.gatherEnabled.load(std::memory_order_relaxed))
		return;
	auto object = a_explosion->GetBaseObject();
	auto base = object ? object->As<RE::BGSExplosion>() : nullptr;
	if (!base)
		return;
	const auto& data = a_explosion->GetExplosionRuntimeData();
	uint8_t element = 0;
	RE::MagicItem* magic = data.magicCaster ? data.magicCaster->currentSpell : nullptr;
	if (!ClassifyElement(magic, element) && base->data.damage <= 0.0f && base->data.force <= 0.0f)
		return;
	ImpactEvent event{};
	event.kind = kImpactExplosion;
	event.element = element;
	event.position = a_explosion->GetPosition();
	event.direction = RE::NiPoint3(-data.negativeVelocity.x, -data.negativeVelocity.y, -data.negativeVelocity.z);
	event.source = a_explosion->GetFormID();
	event.space = SpaceOf(a_explosion);
	event.radius = data.radius > 0.0f ? data.radius : base->data.radius;
	singleton.QueueImpact(event);
}

void SnowDeformation::Hooks::BSTempEffectSimpleDecal_Initialize::thunk(RE::BSTempEffectSimpleDecal* a_decal)
{
	func(a_decal);
	globals::features::snowDeformation.RegisterDecal(a_decal);
}

void SnowDeformation::RegisterDecal(RE::BSTempEffectSimpleDecal* a_decal)
{
	if (!a_decal || !a_decal->effect3D || !gatherEnabled.load(std::memory_order_relaxed) || !IsLandscapeGeometry(a_decal->GetRuntimeData().avShape.get()))
		return;
	std::scoped_lock lock(decalLock);
	if (decalGeometries.size() < 4096)
		decalGeometries.try_emplace(a_decal->effect3D.get(), LandDecal{ a_decal->effect3D });
}

RE::BSEventNotifyControl SnowDeformation::SpellCastSink::ProcessEvent(const RE::TESSpellCastEvent* a_event, RE::BSTEventSource<RE::TESSpellCastEvent>*)
{
	auto& singleton = globals::features::snowDeformation;
	if (!a_event || !a_event->object || !singleton.gatherEnabled.load(std::memory_order_relaxed))
		return RE::BSEventNotifyControl::kContinue;
	auto spell = RE::TESForm::LookupByID<RE::SpellItem>(a_event->spell);
	uint8_t element = 0;
	if (!GroundShout(spell) || !ClassifyElement(spell, element))
		return RE::BSEventNotifyControl::kContinue;
	auto ref = a_event->object.get();
	const float yaw = ref->GetAngleZ();
	const float pitch = ref->GetAngleX();
	ImpactEvent event{};
	event.kind = kImpactShout;
	event.element = element;
	event.position = ref->GetPosition() + RE::NiPoint3(std::sin(yaw) * 40.0f, std::cos(yaw) * 40.0f, 60.0f);
	event.direction = RE::NiPoint3(std::sin(yaw) * std::cos(pitch), std::cos(yaw) * std::cos(pitch), -std::sin(pitch));
	event.source = ref->GetFormID();
	event.space = SpaceOf(ref);
	singleton.QueueImpact(event);
	return RE::BSEventNotifyControl::kContinue;
}

void SnowDeformation::Hooks::Install()
{
	stl::write_vfunc<0xBD, Projectile_AddImpact<RE::MissileProjectile>>(RE::VTABLE_MissileProjectile[0]);
	stl::write_vfunc<0xBD, Projectile_AddImpact<RE::BeamProjectile>>(RE::VTABLE_BeamProjectile[0]);
	stl::write_vfunc<0xBD, Projectile_AddImpact<RE::FlameProjectile>>(RE::VTABLE_FlameProjectile[0]);
	stl::write_vfunc<0xBD, Projectile_AddImpact<RE::ConeProjectile>>(RE::VTABLE_ConeProjectile[0]);
	stl::write_vfunc<0xBD, Projectile_AddImpact<RE::GrenadeProjectile>>(RE::VTABLE_GrenadeProjectile[0]);
	stl::write_vfunc<0xA2, Explosion_Initialize>(RE::VTABLE_Explosion[0]);
	stl::write_vfunc<0x25, BSTempEffectSimpleDecal_Initialize>(RE::VTABLE_BSTempEffectSimpleDecal[0]);
	logger::info("[SnowDeformation] Installed hooks");
}

void SnowDeformation::PostPostLoad()
{
	if (GetModuleHandleW(L"NMN_DeformableTerrain.dll")) {
		loaded = false;
		failedLoadedMessage = "Dynamic Terrain Deformation (NMN_DeformableTerrain.dll) is installed and handles terrain deformation instead.";
		logger::info("[SnowDeformation] NMN_DeformableTerrain.dll detected, deferring to it; hooks not installed");
		return;
	}
	if (REL::Module::IsVR()) {
		logger::info("[SnowDeformation] Not supported in VR, hooks not installed");
		return;
	}
	Hooks::Install();
	Snapshot::RegisterCapture(&SnowDeformation::Capture);
	using namespace Snapshot::Holders;
	const auto end = [] {
		auto& self = globals::features::snowDeformation;
		self.actorShapes.clear();
		self.landMesh.Clear();
		self.landLevels = {};
		self.UpdateDecals(true);
	};
	Register({ .name = "SnowDeformation.ActorShapes", .bound = Bound::World, .side = Side::Game,
		.count = [] { return Count{ .items = globals::features::snowDeformation.actorShapes.size() }; },
		.holds = "a nearby character's root and the collision shapes that press into the snow",
		.end = end });
	Register({ .name = "SnowDeformation.Decals", .bound = Bound::World, .side = Side::Game,
		.count = [] {
			const auto& self = globals::features::snowDeformation;
			const std::scoped_lock lock(self.decalLock);
			return Count{ .items = self.decalGeometries.size() };
		},
		.holds = "a decal on the land, until the engine lets go of it",
		.end = end });
	Register({ .name = "SnowDeformation.Land", .bound = Bound::World, .side = Side::Game,
		.count = [] { return Count{ .items = globals::features::snowDeformation.landMesh.Pieces() }; },
		.holds = "a piece of land drawn with a finer mesh",
		.end = end });
}

void SnowDeformation::DataLoaded()
{
	if (REL::Module::IsVR())
		return;
	if (auto source = RE::ScriptEventSourceHolder::GetSingleton()) {
		source->AddEventSink<RE::TESSpellCastEvent>(&spellCastSink);
		source->AddEventSink<RE::TESEquipEvent>(&equipSink);
	}
	LoadRoadTextures();
}

void SnowDeformation::LoadRoadTextures()
{
	roadTextures.clear();
	const auto entries = ReadGrassControlTextures(grassControlFound);
	auto* dataHandler = CS_ENGINE_READ(Data, Other, RE::TESDataHandler::GetSingleton());
	if (!dataHandler)
		return;
	for (const auto& [rawID, plugin] : entries) {
		const auto* file = dataHandler->LookupModByName(plugin);
		if (!file)
			continue;
		const RE::FormID localID = rawID & (file->IsLight() ? 0xFFFu : 0xFFFFFFu);
		if (const auto* texture = dataHandler->LookupForm<RE::TESLandTexture>(localID, plugin))
			roadTextures.insert(texture);
	}
	if (grassControlFound)
		logger::info("[SnowDeformation] Firm roads: {} of {} GrassControl.ini landscape textures resolved", roadTextures.size(), entries.size());
}

bool SnowDeformation::IsRoad(const RE::TESLandTexture* a_texture) const
{
	return a_texture && !roadTextures.empty() && roadTextures.contains(a_texture);
}

float SnowDeformation::VertexRoadShare(const RE::TESObjectLAND::LoadedLandData& a_data, uint32_t a_quad, uint32_t a_vertex) const
{
	float layers = 0.0f;
	float road = 0.0f;
	for (uint32_t layer = 0; layer < 5; ++layer) {
		const float percent = static_cast<float>(static_cast<uint8_t>(a_data.percents[a_quad][a_vertex][layer])) / 255.0f;
		layers += percent;
		if (IsRoad(a_data.quadTextures[a_quad][layer])) {
			road += percent;
		}
	}
	if (IsRoad(a_data.defQuadTextures[a_quad])) {
		road += std::max(1.0f - layers, 0.0f);
	}
	return std::min(road, 1.0f);
}

float SnowDeformation::VertexSnowShare(const RE::TESObjectLAND::LoadedLandData& a_data, uint32_t a_quad, uint32_t a_vertex) const
{
	float layers = 0.0f;
	float snow = 0.0f;
	for (uint32_t layer = 0; layer < 5; ++layer) {
		const float percent = static_cast<float>(static_cast<uint8_t>(a_data.percents[a_quad][a_vertex][layer])) / 255.0f;
		layers += percent;
		if (IsVanillaSnow(a_data.quadTextures[a_quad][layer])) {
			snow += percent;
		}
	}
	if (IsVanillaSnow(a_data.defQuadTextures[a_quad])) {
		snow += std::max(1.0f - layers, 0.0f);
	}
	return std::min(snow, 1.0f);
}

float SnowDeformation::RoadShare(RE::TES* a_tes, const RE::NiPoint3& a_point) const
{
	if (roadTextures.empty())
		return 0.0f;
	return LandShare(a_tes, a_point, &SnowDeformation::VertexRoadShare);
}

float SnowDeformation::SnowShare(RE::TES* a_tes, const RE::NiPoint3& a_point) const
{
	return LandShare(a_tes, a_point, &SnowDeformation::VertexSnowShare);
}

float SnowDeformation::LandShare(RE::TES* a_tes, const RE::NiPoint3& a_point, VertexShare a_share) const
{
	const auto cell = a_tes->GetCell(a_point);
	if (!cell || !cell->IsExteriorCell())
		return 0.0f;
	const auto land = cell->GetRuntimeData().cellLand;
	const auto data = land ? land->loadedData : nullptr;
	const auto coordinates = cell->GetCoordinates();
	if (!data || !coordinates)
		return 0.0f;

	// 4096 cell, 2048 quad, 17x17 vertices 128 apart
	const float localX = std::clamp(a_point.x - static_cast<float>(coordinates->cellX) * 4096.0f, 0.0f, 4096.0f);
	const float localY = std::clamp(a_point.y - static_cast<float>(coordinates->cellY) * 4096.0f, 0.0f, 4096.0f);
	const uint32_t quadX = std::min(static_cast<uint32_t>(localX / 2048.0f), 1u);
	const uint32_t quadY = std::min(static_cast<uint32_t>(localY / 2048.0f), 1u);
	const uint32_t quad = quadX + quadY * 2;
	const float vertexX = (localX - static_cast<float>(quadX) * 2048.0f) / 128.0f;
	const float vertexY = (localY - static_cast<float>(quadY) * 2048.0f) / 128.0f;
	const uint32_t x = std::min(static_cast<uint32_t>(vertexX), 15u);
	const uint32_t y = std::min(static_cast<uint32_t>(vertexY), 15u);
	const uint32_t vertex = y * 17 + x;
	const float bottom = std::lerp((this->*a_share)(*data, quad, vertex), (this->*a_share)(*data, quad, vertex + 1), vertexX - static_cast<float>(x));
	const float top = std::lerp((this->*a_share)(*data, quad, vertex + 17), (this->*a_share)(*data, quad, vertex + 18), vertexX - static_cast<float>(x));
	return std::lerp(bottom, top, vertexY - static_cast<float>(y));
}

uint8_t SnowDeformation::GroundKind(RE::TESLandTexture* a_texture)
{
	if (!a_texture)
		return kGroundNone;
	auto [found, inserted] = groundKinds.try_emplace(a_texture, kGroundNone);
	if (inserted)
		found->second = ClassifyGround(a_texture);
	return found->second;
}

void SnowDeformation::ApplyGround(Stamp& a_stamp, RE::TESLandTexture* a_texture)
{
	if (!gameSettings.SoftGround || a_stamp.kind != kKindPress || a_stamp.vanillaSnow > 0.0f)
		return;
	a_stamp.ground = GroundKind(a_texture);
	if (a_stamp.ground == kGroundNone)
		return;
	const auto& response = kGroundResponse[a_stamp.ground];
	const float soften = a_stamp.ground == kGroundMud ? 1.0f + kRainSoften * gatherRainfall : 1.0f;
	a_stamp.depth *= response.depth * soften;
	a_stamp.radius *= response.radius;
	a_stamp.halfWidth *= response.radius;
	a_stamp.rim *= response.rim;
}

void SnowDeformation::UpdateSnowHeights(const std::vector<RE::ActorPtr>& a_actors, float a_deltaTime)
{
	static const RE::BSFixedString variable("NMN_SnowHeight");
	auto tes = CS_ENGINE_READ(TES, Other, globals::game::tes);
	const bool enabled = gameSettings.SnowHeightVariable && tes;
	for (auto& [id, height] : snowHeights)
		height.sinceMeasure += a_deltaTime;
	uint32_t standing = 0;
	float player = 0.0f;

	for (const auto& actor : a_actors) {
		const RE::FormID id = actor->GetFormID();
		const auto measured = gatherRaise.find(id);
		if (!enabled || (measured == gatherRaise.end() && !snowHeights.contains(id)))
			continue;
		auto& height = snowHeights[id];
		if (measured != gatherRaise.end()) {
			const RE::NiPoint3 position = actor->GetPosition();
			float landZ = 0.0f;
			const bool grounded = tes->GetLandHeight(position, landZ) && !actor->IsOnMount() && !actor->AsActorState()->IsSwimming();
			height.value = grounded ? std::max(landZ + measured->second - position.z, 0.0f) : 0.0f;
			height.sinceMeasure = 0.0f;
		} else if (height.sinceMeasure > kSnowHeightHold) {
			height.value = 0.0f;
		}
		actor->SetGraphVariableFloat(variable, height.value);
		if (height.value > 0.0f)
			++standing;
		if (actor->IsPlayerRef())
			player = height.value;
	}
	snowHeightActors = standing;
	playerSnowHeight = player;

	for (auto it = snowHeights.begin(); it != snowHeights.end();) {
		if (enabled && it->second.sinceMeasure <= kSnowHeightHold) {
			++it;
			continue;
		}
		if (it->second.value > 0.0f) {
			if (auto actor = RE::TESForm::LookupByID<RE::Actor>(it->first))
				actor->SetGraphVariableFloat(variable, 0.0f);
		}
		it = snowHeights.erase(it);
	}
}

void SnowDeformation::DrawSettings()
{
	const std::scoped_lock lock(settingsLock);
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	ImGui::Checkbox(T(TKEY("include_npcs"), "Include NPCs and Creatures"), &settings.IncludeNPCs);
	ImGui::Checkbox(T(TKEY("include_objects"), "Include Dropped Items"), &settings.IncludeObjects);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("include_objects_tooltip"), "Weapons, armour, loot, arrows and other items resting on the snow press into it too, and dig themselves out of the snow blanket."));

	{
		Util::DisableGuard disable(!globals::features::snowCover.loaded);
		ImGui::Checkbox(T(TKEY("use_snow_cover"), "Press Into Winter Cover Snow"), &settings.UseSnowCover);
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("use_snow_cover_tooltip"), "Ground that Winter Cover paints white takes prints too, not only vanilla snow textures."));

	ImGui::Checkbox(T(TKEY("displace_shadows"), "Displace Shadows"), &settings.DisplaceShadows);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("displace_shadows_tooltip"), "Also press prints into the sun shadow map, so prints are not shadowed by the flat snow surface above them."));

	ImGui::Checkbox(T(TKEY("sink_actors"), "Sink Into Prints"), &settings.SinkActors);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("sink_actors_tooltip"), "Lowers characters standing in prints by the print depth so they do not float above them. Snow trenches under the blanket already reach the ground."));

	ImGui::Checkbox(T(TKEY("soft_ground"), "Mud, Sand and Ash"), &settings.SoftGround);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("soft_ground_tooltip"), "Mud, sand and ash landscape takes prints too. Mud prints are deeper, wetter and last longest, and soften in rain; sand prints are wider and fill in fastest."));

	ImGui::Checkbox(T(TKEY("snow_height_variable"), "Snow Height For Animations"), &settings.SnowHeightVariable);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("snow_height_variable_tooltip"), "Writes how deep each character stands in the snow blanket to the NMN_SnowHeight behaviour variable, for animation mods that wade through deep snow. Needs Behavior Data Injector."));

	ImGui::Checkbox(T(TKEY("firm_roads"), "Firm Roads"), &settings.FirmRoads);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("firm_roads_tooltip"), "Landscape textures that NGIO keeps grass off (Ray-cast-texture-forms in GrassControl.ini, such as Northern Roads) still get snow, but no snow blanket and no prints, so roads stay packed and flat."));
	if (grassControlFound)
		ImGui::TextDisabled(T(TKEY("firm_roads_count"), "%zu road textures from GrassControl.ini"), roadTextures.size());
	else
		ImGui::TextDisabled("%s", T(TKEY("firm_roads_missing"), "GrassControl.ini not found"));

	ImGui::SliderFloat(T(TKEY("blanket_height"), "Snow Blanket Height"), &settings.BlanketHeight, 0.0f, kMaxBlanketHeight, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("blanket_height_tooltip"), "Raises snowy ground by this many units so footprints become trenches down to the real ground. Ground under roofs and trees stays low. 0 turns it off."));
	ImGui::SliderFloat(T(TKEY("depth"), "Print Depth"), &settings.Depth, 1.0f, 20.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("depth_tooltip"), "How deep a foot presses into the snow, in game units."));
	ImGui::SliderFloat(T(TKEY("lifetime"), "Lifetime"), &settings.Lifetime, 10.0f, 1800.0f, "%.0f s", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("lifetime_tooltip"), "Seconds until a print has filled back in to a tenth of its depth. Prints fill faster while it is snowing."));
	ImGui::SliderFloat(T(TKEY("triangle_size"), "Triangle Size"), &settings.TrianglePixels, 2.0f, 32.0f, "%.0f px", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("triangle_size_tooltip"), "On-screen size of the triangles the land is split into over prints, in pixels. Lower is sharper and costs more."));
}

void SnowDeformation::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;
	ImGui::Text("%s: %u", T(TKEY("debug_stamps"), "Stamps last frame"), debugShown.stamps);
	ImGui::Text("%s: %u", T(TKEY("debug_ground_stamps"), "Mud, sand and ash stamps"), debugShown.groundStamps);
	ImGui::Text("%s: %u (%.1f)", T(TKEY("debug_snow_heights"), "Actors standing in snow (player height)"), snowHeightActors.load(std::memory_order_relaxed), playerSnowHeight.load(std::memory_order_relaxed));
	ImGui::Text("%s: %u / %u", T(TKEY("debug_tiles"), "Active / updated tiles"), debugShown.activeTiles, debugShown.dispatchedTiles);
	ImGui::Text("%s: %s", T(TKEY("debug_snow_cover"), "Winter Cover gating"), debugShown.snowCover ? T("common.yes", "Yes") : T("common.no", "No"));
	ImGui::Text("%s: %u (%.1f)", T(TKEY("debug_sunk"), "Actors sunk into prints (deepest)"), sunkActors.load(std::memory_order_relaxed), deepestSink.load(std::memory_order_relaxed));
	ImGui::Text("%s: %s (%u / %d)", T(TKEY("debug_blanket"), "Snow blanket (land texels ready)"), blanketActive ? T("common.yes", "Yes") : T("common.no", "No"), blanketReady, kBlanketTexels * kBlanketTexels);
	ImGui::Text("%s: %u (%llu)", T(TKEY("debug_land"), "Finer land pieces (triangles)"), landPieces.load(std::memory_order_relaxed), static_cast<unsigned long long>(landTriangles.load(std::memory_order_relaxed)));
	if (Util::Button(T(TKEY("clear_prints"), "Clear Prints")))
		ClearField();
}

void SnowDeformation::LoadSettings(json& o_json)
{
	const std::scoped_lock lock(settingsLock);
	settings = o_json;
	const Settings defaults{};
	auto sanitize = [](float& a_value, float a_default, float a_min, float a_max) {
		a_value = std::clamp(std::isfinite(a_value) ? a_value : a_default, a_min, a_max);
	};
	sanitize(settings.BlanketHeight, defaults.BlanketHeight, 0.0f, kMaxBlanketHeight);
	sanitize(settings.Depth, defaults.Depth, 1.0f, 20.0f);
	sanitize(settings.Lifetime, defaults.Lifetime, 10.0f, 1800.0f);
	sanitize(settings.TrianglePixels, defaults.TrianglePixels, 2.0f, 32.0f);
}

void SnowDeformation::SaveSettings(json& o_json)
{
	o_json = settings;
}

void SnowDeformation::RestoreDefaultSettings()
{
	const std::scoped_lock lock(settingsLock);
	settings = {};
}

#undef I18N_KEY_PREFIX
