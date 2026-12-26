#include "Features/DrawcallLimitFix/Integrations/LightBleedFix/LightBleedFix.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/LightBleedFix.h"
#include "Globals.h"

#include <span>
#include <string_view>

namespace DCLF::Integrations::LightBleedFix
{
	namespace
	{
		void* NoView() { return nullptr; }
		std::string_view DepthId() { return globals::features::lightBleedFix.loaded ? ::LightBleedFix::kDepthId : std::string_view{}; }
		std::span<const std::byte> Lights() { return std::as_bytes(globals::features::lightBleedFix.Table()); }

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterFrameTexture({ .name = "light bleed occluders", .textureRegister = kDepthRegister, .view = &NoView, .graphResources = { ::LightBleedFix::kDepthId }, .graphId = &DepthId });
			a_context.RegisterFrameData({ .name = "light bleed lights", .textureRegister = kLightsRegister, .stride = sizeof(::LightBleedFix::OccluderLight), .elements = ::LightBleedFix::kMaxLights, .contents = &Lights });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "light bleed fix", .install = &Install, .status = [] { return FeatureStatus(globals::features::lightBleedFix); } };
	}
}
