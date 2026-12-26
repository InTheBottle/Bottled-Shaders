// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "FinishedScene.h"

#include "EnginePorts/UiTargets.h"
#include "Features/Effects11.h"
#include "Features/HDRDisplay.h"
#include "Features/LinearLighting.h"
#include "Globals.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ShaderBindings.h"
#include "State.h"

namespace
{
	namespace UiTargets = RenderGraph::Engine::UiTargets;
	using namespace RenderGraph::Frame;

	bool s_running = false;

	// COPY_RESOURCES order.
	struct CopyBlock
	{
		ShaderBindings::Handle source, output, linearSampler;
	};

	struct ProgramKey
	{
		RasterProgram::Desc desc;

		bool operator==(const ProgramKey& a_other) const
		{
			return std::ranges::equal(desc.targets, a_other.desc.targets, {}, &RasterProgram::Target::format, &RasterProgram::Target::format);
		}
	};
}

void FinishedScene::Run()
{
	s_running = true;
	FrameAnchors::Run(FrameAnchors::Anchor::EngineDraws);
	s_running = false;
}

bool FinishedScene::Running()
{
	return s_running;
}

Dependencies FinishedScene::TargetDependencies(Dependencies a_more)
{
	a_more.append_range(DependsOn(Vars::DisplaySize(), Vars::PresenterFormat(), Vars::HdrEnabled()));
	return a_more;
}

FinishedScene::Target FinishedScene::At(const Inputs& a_in)
{
	const auto targets = UiTargets::Current(a_in);
	return { targets.sceneTarget, rhi::helpers::ToRHI(targets.sceneFormat), a_in.Get(Vars::DisplaySize()) };
}

rhi::Format FinishedScene::CurrentFormat()
{
	return rhi::helpers::ToRHI(UiTargets::With(Vars::Written(Vars::HdrEnabled())).sceneFormat);
}

float FinishedScene::Encoding()
{
	if (!UiTargets::Current().hdr)
		return 0.0f;
	auto* state = globals::state;
	if (state->GetTonemapOwner() == State::TonemapOwner::kPostProcessing && !state->IsMainOrLoadingMenuOpen())
		return 2.0f;
	const bool linear = globals::features::linearLighting.IsLinearLightingActive() && !globals::features::effects11.ReplacedTonemapperThisFrame() && !state->IsFlatWorldMapOpen();
	return linear ? 1.0f : 0.0f;
}

DeclaredProgram<RasterProgram> FinishedScene::DeclareRaster(std::string a_name, std::function<RasterProgram::Desc(rhi::Format)> a_desc)
{
	return DeclareProgram(
		std::move(a_name), TargetDependencies(),
		[make = std::move(a_desc)](const Inputs& a_in) {
			ProgramKey key{ make(At(a_in).format) };
			RenderGraph::Programs::ResolveDefines(key.desc);
			return key;
		},
		[](const ProgramKey& a_key) { return RenderGraph::Programs::Load(a_key.desc); });
}

FinishedScene::Copier FinishedScene::Copier::Create(std::string_view a_owner)
{
	Copier copier;
	copier.program = RenderGraph::Programs::Queue(a_owner, ComputeProgram::Desc{ .source = "FinishedScene/CopyCS.hlsl", .constantWords = ShaderBindings::Words<CopyBlock>() });
	copier.sampler = std::make_shared<org::OwnedDescriptorBinding>(ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp));
	return copier;
}

std::uint32_t FinishedScene::Copier::Sampler() const
{
	return sampler->Index();
}

void FinishedScene::Copier::AddMip(RenderGraph::AnchorPasses::Builder& a_builder, std::string a_step, RenderGraph::AnchorPasses::Bind a_source,
	RenderGraph::AnchorPasses::Bind a_target, std::uint32_t a_gate) const
{
	using namespace RenderGraph::AnchorPasses;
	a_builder.Add(Dispatch{ .name = std::move(a_step),
		.program = program.Get(),
		.bindings = { std::move(a_source), std::move(a_target), Bind::Handle(sampler->Index()) },
		.gate = a_gate });
}

void FinishedScene::Copier::Add(RenderGraph::AnchorPasses::Builder& a_builder, std::string_view a_step, const FrameAnchors::Texture& a_source,
	const GraphResources::Texture2D& a_target, std::uint32_t a_mips, std::uint32_t a_gate) const
{
	using RenderGraph::AnchorPasses::Bind;
	AddMip(a_builder, std::string(a_step), Bind::Srv(a_source), Bind::Uav(a_target, 0), a_gate);
	AddMips(a_builder, a_step, a_target, a_mips, a_gate + 1);
}

void FinishedScene::Copier::AddMips(RenderGraph::AnchorPasses::Builder& a_builder, std::string_view a_step, const GraphResources::Texture2D& a_target, std::uint32_t a_mips,
	std::uint32_t a_gate) const
{
	using RenderGraph::AnchorPasses::Bind;
	for (std::uint32_t mip = 1; mip < a_mips; ++mip)
		AddMip(a_builder, std::format("{}-mip{}", a_step, mip), Bind::Srv(a_target, mip - 1), Bind::Uav(a_target, mip), a_gate + mip - 1);
}

std::array<std::uint32_t, 2> FinishedScene::CopyGroups(Vars::Extent2D a_size, std::uint32_t a_mip)
{
	const auto groups = [a_mip](std::uint32_t a_texels) { return (std::max(a_texels >> a_mip, 1u) + 7) / 8; };
	return { groups(a_size.width), groups(a_size.height) };
}

DeclaredTexture2D FinishedScene::DeclareSceneCopy(std::string a_name, std::uint32_t a_mips)
{
	return DeclareTexture2D(std::move(a_name),
		DisplaySized({ .MipLevels = a_mips, .ArraySize = 1, .Format = DXGI_FORMAT_R16G16B16A16_FLOAT, .SampleDesc = { .Count = 1 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS }),
		GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient });
}
