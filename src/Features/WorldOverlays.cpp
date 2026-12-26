// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "WorldOverlays.h"

#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/ExponentialHeightFog/ORGExponentialHeightFog.h"
#include "Features/PhysicalSky.h"
#include "Features/PhysicalSky/ORGPhysicalSky.h"
#include "Features/PhysicalSky/ORGVolumetricClouds.h"
#include "Features/ViewAtmosphere/ORGViewAtmosphere.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/ProgramService.h"
#include "Snapshot/EngineReads.h"

namespace
{
	namespace Targets = RenderGraph::Engine::Targets;

	bool s_running = false;
	std::unique_ptr<RenderGraph::Frame::Observed<WorldOverlays::SkyReads>> s_sky;

	FrameAnchors::Texture Engine(Targets::TargetRef a_target)
	{
		auto texture = FrameAnchors::EngineTexture(a_target);
		if (!texture)
			RenderGraph::Fatal("World overlays", "an engine target could not be imported");
		return texture;
	}

	rhi::Format FormatOf(std::uint32_t a_target)
	{
		return rhi::helpers::ToRHI(Targets::ViewFormat(Targets::Colour(a_target, Targets::View::Rtv)));
	}

	struct ProgramKey
	{
		RasterProgram::Desc desc;

		bool operator==(const ProgramKey& a_other) const
		{
			return std::ranges::equal(desc.targets, a_other.desc.targets, {}, &RasterProgram::Target::format, &RasterProgram::Target::format);
		}
	};
}

void WorldOverlays::Run()
{
	s_running = true;
	FrameAnchors::Run(FrameAnchors::Anchor::EngineDraws);
	s_running = false;
}

bool WorldOverlays::Running()
{
	return s_running;
}

float4 WorldOverlays::CaptureFog()
{
	auto smState = CS_ENGINE_READ(ShaderManagerState, CapturePoint, globals::game::smState);
	auto sceneNode = smState ? smState->shadowSceneNode[0] : nullptr;
	const auto* fog = sceneNode ? sceneNode->GetRuntimeData().fogProperty.get() : nullptr;
	if (!fog)
		return {};
	const float range = fog->farDistance - fog->nearDistance;
	if (!(range > 1.0f) || !std::isfinite(range))
		return {};
	return { fog->nearDistance / range, 1.0f / range, std::max(fog->power, 0.0f), std::clamp(fog->clamp, 0.0f, 1.0f) };
}

FrameAnchors::Texture WorldOverlays::MainColour()
{
	return Engine(FrameAnchors::Colour(RE::RENDER_TARGETS::kMAIN));
}

FrameAnchors::Texture WorldOverlays::TemporalMask()
{
	return Engine(FrameAnchors::Colour(RE::RENDER_TARGETS::kTEMPORAL_AA_MASK));
}

FrameAnchors::Texture WorldOverlays::MainDepth()
{
	return Engine(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN));
}

rhi::Format WorldOverlays::MainFormat()
{
	return FormatOf(RE::RENDER_TARGETS::kMAIN);
}

rhi::Format WorldOverlays::TemporalMaskFormat()
{
	return FormatOf(RE::RENDER_TARGETS::kTEMPORAL_AA_MASK);
}

rhi::BlendAttachment WorldOverlays::AdditiveBlend()
{
	return { .enable = true,
		.srcColor = rhi::BlendFactor::One,
		.dstColor = rhi::BlendFactor::One,
		.srcAlpha = rhi::BlendFactor::Zero,
		.dstAlpha = rhi::BlendFactor::One };
}

RenderGraph::Frame::DeclaredProgram<RasterProgram> WorldOverlays::DeclareRaster(std::string a_name, RasterDescFn a_desc)
{
	using namespace RenderGraph::Frame;
	return DeclareProgram(
		std::move(a_name), DependsOn(Vars::RenderSize()),
		[make = std::move(a_desc)](const Inputs&) {
			ProgramKey key{ make() };
			RenderGraph::Programs::ResolveDefines(key.desc);
			return key;
		},
		[](const ProgramKey& a_key) { return RenderGraph::Programs::Load(a_key.desc); });
}

void WorldOverlays::SetupSky()
{
	if (!s_sky)
		s_sky = std::make_unique<RenderGraph::Frame::Observed<SkyReads>>("WorldOverlays.Sky");
}

WorldOverlays::SkyReads WorldOverlays::SeeSky()
{
	const auto& sky = globals::features::physicalSky;
	return { .medium = ORGViewAtmosphere::Get().MediumPublished(),
		.fog = globals::features::exponentialHeightFog.loaded,
		.sky = sky.loaded,
		.clouds = sky.loaded && sky.VolumetricCloudsEnabled() };
}

void WorldOverlays::ObserveSky()
{
	if (s_sky)
		s_sky->Observe(SeeSky());
}

RenderGraph::Frame::Dependencies WorldOverlays::SkyDependencies()
{
	return RenderGraph::Frame::DependsOn(s_sky->Var(), RenderGraph::Frame::Vars::RenderSize());
}

WorldOverlays::SkyReads WorldOverlays::SkyAt(const RenderGraph::Frame::Inputs& a_in)
{
	const auto* reads = s_sky->Get(a_in);
	return reads ? *reads : SkyReads{};
}

std::vector<WorldOverlays::Bind> WorldOverlays::SkyTable(const SkyReads& a_reads)
{
	const auto when = [null = NullTexture()](bool a_have, std::string_view a_id) { return a_have ? Bind::Published(a_id) : Bind::Handle(null); };
	return { when(a_reads.sky, ORGPhysicalSky::kTransmittanceLutId), when(a_reads.sky, ORGPhysicalSky::kSkyViewLutId), when(a_reads.sky, ORGPhysicalSky::kSkyTailId),
		when(a_reads.clouds, ORGVolumetricClouds::kVolTrId), when(a_reads.clouds, ORGVolumetricClouds::kVolLumId), when(a_reads.clouds, ORGVolumetricClouds::kVolAuxId),
		when(a_reads.clouds, ORGVolumetricClouds::kVolCubeTrId), when(a_reads.clouds, ORGVolumetricClouds::kVolCubeLumId),
		when(a_reads.clouds, ORGVolumetricClouds::kVolCubeDepthId), when(a_reads.medium, ORGViewAtmosphere::kLuminanceId),
		when(a_reads.medium, ORGViewAtmosphere::kTransmittanceId), when(a_reads.medium, ORGViewAtmosphere::kParametersId),
		when(a_reads.fog, ORGExponentialHeightFog::kNearIntegratedId), when(a_reads.fog, ORGExponentialHeightFog::kFarIntegratedId) };
}

std::vector<std::pair<std::string, std::string>> WorldOverlays::SkyDefines()
{
	std::vector<std::pair<std::string, std::string>> defines;
	if (globals::features::physicalSky.loaded)
		defines.emplace_back("PHYSICAL_SKY", "");
	if (globals::features::exponentialHeightFog.loaded)
		defines.emplace_back("EXP_HEIGHT_FOG", "");
	return defines;
}

std::uint32_t WorldOverlays::NullTexture()
{
	static const auto* null = new auto(DCLF::GpuTextures::Get().NullBinding());
	return null->index;
}
