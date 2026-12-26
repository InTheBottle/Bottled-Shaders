#include "Features/DrawcallLimitFix/Integrations/ParticleSim/ParticleSim.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/ParticleSim.h"
#include "Globals.h"

namespace DCLF::Integrations::ParticleSim
{
	namespace
	{
		Api::ReferenceFactId fireFact;

		bool IsFire(const RE::TESObjectREFR& a_reference)
		{
			const auto* base = const_cast<RE::TESObjectREFR&>(a_reference).GetBaseObject();
			return base && globals::features::particleSim.IsFireBase(base->GetFormID());
		}

		bool PlacedFire(const Api::LightingJoinView& a_view)
		{
			return !a_view.property.lighting && a_view.leaf.node && a_view.leaf.node->userData && a_view.Fact(fireFact);
		}

		void Install(Api::InstallContext& a_context)
		{
			fireFact = a_context.RegisterReferenceFact({ .name = "placed fire", .none = false, .sample = &IsFire });
			a_context.RegisterFeatureObjectBit({ .bit = kPlacedFire, .applies = &PlacedFire, .ports = true });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "particle simulation", .install = &Install, .status = [] { return FeatureStatus(globals::features::particleSim); } };
	}
}
