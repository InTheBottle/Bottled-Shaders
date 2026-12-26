#include "Features/DrawcallLimitFix/Integrations/NeuralRendering/NeuralRendering.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/NeuralRendering.h"
#include "Globals.h"

#include <string_view>

namespace DCLF::Integrations::NeuralRendering
{
	namespace
	{
		using Owner = ::NeuralRendering::Owner;

		Api::ReferenceFactId ownerFact;

		std::uint32_t OwnerOf(const RE::TESObjectREFR& a_reference)
		{
			return static_cast<std::uint32_t>(globals::features::neuralRendering.OwnerOf(a_reference));
		}

		bool Hair(const Api::LightingJoinView& a_view, bool a_actor)
		{
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			if (a_view.property.feature == static_cast<std::uint32_t>(RE::BSShaderMaterial::Feature::kHairTint) ||
				(a_view.PropertyFlags() & static_cast<std::uint64_t>(Flag::kHairTint)))
				return true;
			const char* name = a_view.leaf.node ? a_view.leaf.node->name : nullptr;
			return a_actor && name && globals::features::neuralRendering.IsHairHeadPart(name);
		}

		Code CodeOf(const Api::LightingJoinView& a_view)
		{
			if (!globals::features::neuralRendering.loaded || !a_view.property.lighting)
				return Code::kNone;
			const auto owner = static_cast<Owner>(a_view.FactValue(ownerFact));
			const bool hair = Hair(a_view, owner != Owner::kNone);
			switch (owner) {
			case Owner::kPlayer:
				return hair ? Code::kPlayerHair : Code::kPlayer;
			case Owner::kPlayerCreature:
				return hair ? Code::kPlayerHair : Code::kPlayerCreature;
			case Owner::kNpc:
				return hair ? Code::kNpcHair : Code::kNpc;
			case Owner::kCreature:
				return Code::kCreature;
			default:
				return hair ? Code::kHair : Code::kNone;
			}
		}

		template <std::uint32_t Bit>
		bool CodeBit(const Api::LightingJoinView& a_view)
		{
			return (static_cast<std::uint32_t>(CodeOf(a_view)) >> Bit) & 1u;
		}

		void Install(Api::InstallContext& a_context)
		{
			ownerFact = a_context.RegisterReferenceFact({ .name = "neural rendering owner", .width = 3, .noneValue = 0, .value = &OwnerOf });
			a_context.RegisterFeatureObjectBit({ .bit = kCodeBit << 0, .applies = &CodeBit<0> });
			a_context.RegisterFeatureObjectBit({ .bit = kCodeBit << 1, .applies = &CodeBit<1> });
			a_context.RegisterFeatureObjectBit({ .bit = kCodeBit << 2, .applies = &CodeBit<2> });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "neural rendering", .install = &Install, .status = [] { return FeatureStatus(globals::features::neuralRendering); } };
	}
}
