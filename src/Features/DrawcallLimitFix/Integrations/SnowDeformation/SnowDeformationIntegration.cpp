#include "Features/DrawcallLimitFix/Integrations/SnowDeformation/SnowDeformation.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/SnowDeformation.h"
#include "Globals.h"

#include <array>
#include <string_view>

namespace DCLF::Integrations::SnowDeformation
{
	namespace
	{
		using Feature = ::SnowDeformation;

		constexpr std::array<std::string_view, 3> kShadowIds{ Feature::kFieldId, Feature::kFieldCoarseId, Feature::kBlanketId };

		bool Land(const Api::LightingJoinView& a_view)
		{
			using enum RE::BSShaderMaterial::Feature;
			return a_view.property.lighting && !a_view.Skinned() &&
			       (a_view.property.feature == static_cast<std::uint32_t>(kMultiTexLand) || a_view.property.feature == static_cast<std::uint32_t>(kMultiTexLandLODBlend));
		}

		bool LandDecal(const Api::LightingJoinView& a_view)
		{
			return a_view.leaf.node && globals::features::snowDeformation.IsLandDecal(a_view.leaf.node->key);
		}

		// Dynamic Bloodpool Framework's pools are skinned decals named Decal: or DecalExt: under DynamicDecal.
		bool BloodPool(const Api::LightingJoinView& a_view)
		{
			const char* name = a_view.leaf.node ? a_view.leaf.node->name : nullptr;
			const char* parent = a_view.leaf.parent ? a_view.leaf.parent->name : nullptr;
			if (!name || !parent || std::string_view(parent) != "DynamicDecal")
				return false;
			const std::string_view shape(name);
			return shape.starts_with("Decal:") || shape.starts_with("DecalExt:");
		}

		void* NoView() { return nullptr; }

		template <const std::string_view& Id>
		std::string_view MapId()
		{
			return globals::features::snowDeformation.loaded ? Id : std::string_view{};
		}

		template <const std::string_view& Id>
		void RegisterMap(Api::InstallContext& a_context, std::string_view a_name, std::uint32_t a_register)
		{
			a_context.RegisterFrameTexture({ .name = a_name, .textureRegister = a_register, .view = &NoView, .graphResources = { Id }, .facesGraphResources = { Id }, .graphId = &MapId<Id>, .depth = true });
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterFeatureObjectBit({ .bit = kLand, .applies = &Land, .ports = true });
			a_context.RegisterFeatureObjectBit({ .bit = kLandDecal, .applies = &LandDecal, .ports = true });
			a_context.RegisterFeatureObjectBit({ .bit = kBloodPool, .applies = &BloodPool, .ports = true });
			RegisterMap<Feature::kFieldId>(a_context, "snow deformation trails", kFieldRegister);
			RegisterMap<Feature::kFieldCoarseId>(a_context, "snow deformation far trails", kFieldCoarseRegister);
			RegisterMap<Feature::kBlanketId>(a_context, "snow deformation blanket", kBlanketRegister);
			RegisterMap<Feature::kBlanketLandId>(a_context, "snow deformation land", kBlanketLandRegister);
			Extensions::SetShadowTextureIds(kShadowIds);
		}
	}

	bool MapIndices(std::array<std::uint32_t, 3>& a_out) { return Extensions::PublishedIndices(kShadowIds, a_out); }

	Api::Feature Integration()
	{
		return { .name = "snow deformation", .install = &Install, .status = [] { return FeatureStatus(globals::features::snowDeformation); } };
	}
}
