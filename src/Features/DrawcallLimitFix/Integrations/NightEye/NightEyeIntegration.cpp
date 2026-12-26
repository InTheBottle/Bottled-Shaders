#include "Features/DrawcallLimitFix/Integrations/NightEye/NightEye.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/NightEye.h"
#include "Globals.h"

#include <span>
#include <string_view>

namespace DCLF::Integrations::NightEye
{
	namespace
	{
		static_assert(::NightEye::EyeshineMasks::kMaxMasks == kMaskBits >> kMaskShift);

		Api::GeometryExtraId eyeshineExtra;

		std::uint32_t CaptureProperty(const RE::BSShaderProperty& a_property)
		{
			const auto& feature = globals::features::nightEye;
			if (!feature.loaded)
				return 0;
			std::uint32_t mask = 0;
			if (a_property.material && a_property.material->GetType() == RE::BSShaderMaterial::Type::kLighting) {
				const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(a_property.material);  // lifetime-ok: the held property's own material
				if (material->diffuseTexture)
					mask = feature.eyeshineMasks.IndexOf(material->diffuseTexture->name.c_str());
			}
			return mask << kMaskShift | static_cast<std::uint32_t>(feature.RelationOf(&a_property)) << kRelationShift;
		}

		std::string_view NameOf(const Api::LightingJoinView& a_view)
		{
			const char* name = a_view.leaf.node ? a_view.leaf.node->name : nullptr;
			return name ? name : "";
		}

		std::uint32_t MaskOf(const Api::LightingJoinView& a_view)
		{
			const std::uint32_t mask = (a_view.contributorBits & kMaskBits) >> kMaskShift;
			const auto extra = a_view.Extra(eyeshineExtra);
			const bool allowed = extra == SceneCapture::GeometryRecord::kNoExtra || extra > 0;
			return mask && allowed && globals::features::nightEye.eyeshineMasks.Covers(mask, NameOf(a_view)) ? mask : 0u;
		}

		bool Eyeshine(const Api::LightingJoinView& a_view)
		{
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			if (MaskOf(a_view))
				return true;
			if (const auto extra = a_view.Extra(eyeshineExtra); extra != SceneCapture::GeometryRecord::kNoExtra)
				return extra > 0;
			const bool eyeMaterial = a_view.property.lighting && ((a_view.PropertyFlags() & static_cast<std::uint64_t>(Flag::kEyeReflect)) ||
																	 a_view.property.feature == static_cast<std::uint32_t>(RE::BSShaderMaterial::Feature::kEye));
			return eyeMaterial || ::NightEye::IsEyeName(NameOf(a_view));
		}

		::NightEye::Relation RelationIn(const Api::LightingJoinView& a_view)
		{
			return static_cast<::NightEye::Relation>((a_view.contributorBits & kRelationBits) >> kRelationShift);
		}

		bool Actor(const Api::LightingJoinView& a_view) { return RelationIn(a_view) != ::NightEye::Relation::kNone; }
		bool Enemy(const Api::LightingJoinView& a_view) { return RelationIn(a_view) == ::NightEye::Relation::kEnemy; }
		bool Ally(const Api::LightingJoinView& a_view) { return RelationIn(a_view) == ::NightEye::Relation::kAlly; }

		template <std::uint32_t Bit>
		bool MaskBit(const Api::LightingJoinView& a_view)
		{
			return (MaskOf(a_view) >> Bit) & 1u;
		}

		void* NoView() { return nullptr; }
		std::string_view AtlasId() { return ::NightEye::EyeshineMasks::kAtlasId; }
		std::span<const std::byte> MaskTable() { return std::as_bytes(globals::features::nightEye.eyeshineMasks.Table()); }

		void Install(Api::InstallContext& a_context)
		{
			eyeshineExtra = a_context.DeclareGeometryExtra("NightEyeEyeshine");
			a_context.RegisterPropertyBits({ .name = "night eye", .bits = kRelationBits | kMaskBits, .capture = &CaptureProperty, .ports = true });
			a_context.RegisterFeatureObjectBit({ .bit = kEyeshine, .applies = &Eyeshine, .ports = true });
			a_context.RegisterFeatureObjectBit({ .bit = kActor, .applies = &Actor, .ports = true });
			a_context.RegisterFeatureObjectBit({ .bit = kEnemy, .applies = &Enemy, .ports = true });
			a_context.RegisterFeatureObjectBit({ .bit = kAlly, .applies = &Ally, .ports = true });
			a_context.RegisterFeatureObjectBit({ .bit = kMaskObjectBit << 0, .applies = &MaskBit<0> });
			a_context.RegisterFeatureObjectBit({ .bit = kMaskObjectBit << 1, .applies = &MaskBit<1> });
			a_context.RegisterFeatureObjectBit({ .bit = kMaskObjectBit << 2, .applies = &MaskBit<2> });
			a_context.RegisterFeatureObjectBit({ .bit = kMaskObjectBit << 3, .applies = &MaskBit<3> });
			a_context.RegisterFeatureObjectBit({ .bit = kMaskObjectBit << 4, .applies = &MaskBit<4> });

			a_context.RegisterFrameTexture({ .name = "eyeshine masks", .textureRegister = kMaskAtlasRegister, .view = &NoView,
				.graphResources = { ::NightEye::EyeshineMasks::kAtlasId }, .graphId = &AtlasId });
			a_context.RegisterFrameData({ .name = "eyeshine mask table", .textureRegister = kMaskTableRegister, .stride = sizeof(::NightEye::EyeshineMasks::Entry),
				.elements = ::NightEye::EyeshineMasks::kMaxMasks + 1, .contents = &MaskTable });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "night eye", .install = &Install, .status = [] { return FeatureStatus(globals::features::nightEye); } };
	}
}
