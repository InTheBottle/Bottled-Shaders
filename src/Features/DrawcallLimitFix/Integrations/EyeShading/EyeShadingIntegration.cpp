// Eyes: the texture tests run at the property's capture, the race test at the node's, and the join puts them together.

#include "Features/DrawcallLimitFix/Integrations/EyeShading/EyeShading.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"

#include "Features/EyeShading.h"
#include "Globals.h"
#include "ShaderCache.h"
#include "Utils/EyeGeometry.h"

#include <cstdint>
#include <string_view>

namespace DCLF::Integrations::EyeShading
{
	namespace
	{
		// Its bit in the node records' facts, set at install before any capture.
		Api::ReferenceFactId humanEyesFact;

		std::uint16_t CaptureTexture(const RE::BSShaderProperty& a_property)
		{
			const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(a_property.material);  // lifetime-ok: the held property's own material
			if (!material || !material->diffuseTexture)
				return 0;
			const std::string_view path = material->diffuseTexture->name.c_str();
			return static_cast<std::uint16_t>((Util::EyeGeometry::IsEyeTexture(path) ? kEyeTexture : 0) | (Util::EyeGeometry::IsLashTexture(path) ? kLashTexture : 0));
		}

		bool IsEye(const Api::LightingJoinView& a_view)
		{
			const char* name = a_view.leaf.node ? a_view.leaf.node->name : nullptr;
			return Util::EyeGeometry::IsEye(static_cast<RE::BSShaderMaterial::Feature>(a_view.property.feature), a_view.Skinned(), name ? name : "",
				a_view.contributorBits & kEyeTexture, a_view.contributorBits & kLashTexture);
		}

		std::uint32_t PixelBits(std::uint32_t a_pixel, const Api::LightingJoinView& a_view)
		{
			return globals::features::eyeShading.IsEligible(a_pixel) && a_view.Fact(humanEyesFact) && IsEye(a_view) ?
			           static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::EyeShading) :
			           0u;
		}

		void Install(Api::InstallContext& a_context)
		{
			humanEyesFact = a_context.RegisterReferenceFact({ .name = "human eyes", .none = false, .sample = &::EyeShading::HasHumanEyes });
			a_context.RegisterPropertyBits({ .name = "eye texture", .bits = kEyeTexture | kLashTexture, .capture = &CaptureTexture });
			a_context.RegisterFeatureObjectBit({ .bit = kFeatureEye, .applies = &IsEye, .recordFlag = kRecordEye });
			a_context.RegisterLightingPassRules({ .pixelBits = &PixelBits });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "eye shading", .install = &Install, .status = [] { return FeatureStatus(globals::features::eyeShading); } };
	}
}
