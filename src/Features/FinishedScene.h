#pragma once

#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RasterProgram.h"

namespace org
{
	class OwnedDescriptorBinding;
}

/**
 * @brief What Bottled's lens and vision effects share: the step after the tonemapped scene is final and before the hudless copy
 * and the interface, where they draw into the scene at display size.
 */
namespace FinishedScene
{
	/** @brief The effects' order inside the step. Lens effects land on the graded scene. */
	enum Order : std::int32_t
	{
		kNightEye,
		kCameraFX = 100
	};

	/** @brief Render owner, once the post chain wrote the finished scene of a world frame. */
	void Run();
	/** @brief Whether Run taps the anchor now: an effect client's active callback. */
	bool Running();

	struct Target
	{
		FrameAnchors::Texture texture;
		rhi::Format format = rhi::Format::Unknown;
		RenderGraph::Frame::Vars::Extent2D size;

		bool operator==(const Target&) const = default;
	};

	/** @brief What a key that calls At depends on, and a_more. */
	RenderGraph::Frame::Dependencies TargetDependencies(RenderGraph::Frame::Dependencies a_more = {});
	Target At(const RenderGraph::Frame::Inputs& a_in);
	/** @brief The scene's format with the settings as they are now. Render owner. */
	rhi::Format CurrentFormat();
	/** @brief How the target encodes this frame's scene: 0 gamma, 1 linear BT.709, 2 linear BT.2020. Render owner. */
	float Encoding();

	/** @brief Setup. A raster program that draws into the target. */
	RenderGraph::Frame::DeclaredProgram<RasterProgram> DeclareRaster(std::string a_name, std::function<RasterProgram::Desc(rhi::Format)> a_desc);

	/** @brief The program and sampler of the compute copies. */
	class Copier
	{
	public:
		/** @brief Setup. */
		static Copier Create(std::string_view a_owner);

		/** @brief One dispatch per mip of a_target, each from the mip above it. Entries from a_gate on, one per mip. */
		void Add(RenderGraph::AnchorPasses::Builder& a_builder, std::string_view a_step, const FrameAnchors::Texture& a_source, const GraphResources::Texture2D& a_target,
			std::uint32_t a_mips, std::uint32_t a_gate) const;
		/** @brief The mips below the first one only. Entries from a_gate on. */
		void AddMips(RenderGraph::AnchorPasses::Builder& a_builder, std::string_view a_step, const GraphResources::Texture2D& a_target, std::uint32_t a_mips,
			std::uint32_t a_gate) const;

		std::uint32_t Sampler() const;

	private:
		void AddMip(RenderGraph::AnchorPasses::Builder& a_builder, std::string a_step, RenderGraph::AnchorPasses::Bind a_source, RenderGraph::AnchorPasses::Bind a_target,
			std::uint32_t a_gate) const;

		RenderGraph::Programs::Fixed<ComputeProgram> program;
		std::shared_ptr<org::OwnedDescriptorBinding> sampler;
	};

	/** @brief The groups of mip a_mip of a texture of a_size. */
	std::array<std::uint32_t, 2> CopyGroups(RenderGraph::Frame::Vars::Extent2D a_size, std::uint32_t a_mip);

	/** @brief Setup. A copy of the scene with a_mips mips, at display size. */
	RenderGraph::Frame::DeclaredTexture2D DeclareSceneCopy(std::string a_name, std::uint32_t a_mips);
}
