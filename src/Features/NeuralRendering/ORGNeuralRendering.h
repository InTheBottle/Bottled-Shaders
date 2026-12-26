#pragma once

#include "Features/NeuralRendering.h"
#include "RenderGraph/Port.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

/**
 * @brief Neural Rendering on the render graph.
 *
 * With the D3D12 renderer the model is a pass of the frame it edits. Feature 18 has no Vulkan entry point, so with Vulkan the model
 * runs on its own D3D12 device beside the graph, between a pass on the graphics queue and one on the compute queue. Without a compute
 * queue each frame hands over its proxy and guides at the end, and the next frame applies the answer along its motion vectors.
 * Render thread throughout. Free of ORG and Vulkan includes.
 */
class ORGNeuralRendering : public RenderGraph::Port<ORGNeuralRendering>
{
public:
	static constexpr std::string_view kName = "Neural Rendering";

	/** @brief Whether the model answers within the frame, which Alternate Frames and Separate Upscaling need. */
	static bool AnswersInFrame();

	/** @brief The placement a frame runs for the chosen one: without an answer in the frame, Separate Upscaling runs Before Upscaling. */
	static NeuralRendering::Placement EffectivePlacement(NeuralRendering::Placement a_placement);

	/** @brief SetupResources. Declares the textures and clients, which exist only while a frame plan turns them on. */
	void Setup();

	struct FramePlan
	{
		NeuralRendering::Options options;
		NeuralRendering::Placement placement = NeuralRendering::Placement::kFinishedImage;
		bool enabled = false;         ///< Off releases the model, its textures and the failure latch.
		bool evaluate = false;        ///< The model runs and its answer is applied.
		bool scanCategories = false;  ///< Find which category codes cover the frame.
		bool hold = false;            ///< Keep evaluating the frame captured when this turned on.
		bool bandsSeparated = false;
		bool controlMask = false;
	};

	/** @brief Before the post chain of a world frame, with no graph stage open. */
	void BeginFrame(const FramePlan& a_plan);

	/** @brief After the frame's last stage was submitted, before the present. Hands the frame to the model's own device, when it has one. */
	void AfterStages();

	/** @brief The category codes the latest scan saw, a few frames old. Empty until one arrives after scanning started. */
	std::optional<std::uint32_t> PresentCategories() const;

	/** @brief Consecutive world frames whose image has the model's edit. */
	std::uint32_t AppliedFrames() const;

	/** @brief Whether the model has answered at least once since it was turned on. Any thread. */
	bool HasAnswered() const;

	/** @brief Whether an evaluation failed. Stays set until Neural Rendering is turned off. Any thread. */
	bool HasFailed() const;

	NeuralRendering::DebugReadback Readback() const;

	~ORGNeuralRendering();
	struct Impl;

private:
	friend class RenderGraph::Port<ORGNeuralRendering>;
	ORGNeuralRendering();

	std::shared_ptr<Impl> impl;
};
