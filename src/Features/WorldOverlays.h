#pragma once

#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/RasterProgram.h"

/**
 * @brief What Bottled's sky and air effects share: the step after the water's composite where they draw into kMAIN, and the
 * Physical Sky, fog and medium tables they read (Common/OverlaySky.hlsli).
 */
namespace WorldOverlays
{
	using Bind = RenderGraph::AnchorPasses::Bind;

	/** @brief The effects' order inside the step, back to front. */
	enum Order : std::int32_t
	{
		kNightSky,
		kRainbows = 100,
		kLightning = 200,
		kParticles = 250,
		kHeatHaze = 300
	};

	/** @brief Render owner, in the main view after the water. Draws every overlay that has something to show. */
	void Run();

	/** @brief Whether Run taps the anchor now: an overlay client's active callback. */
	bool Running();

	/** @brief What the scene's fog leaves in front of a distance, for the overlays' GetFogFactor. Game thread, in a capture. */
	float4 CaptureFog();

	FrameAnchors::Texture MainColour();
	FrameAnchors::Texture TemporalMask();
	FrameAnchors::Texture MainDepth();
	rhi::Format MainFormat();
	rhi::Format TemporalMaskFormat();

	/** @brief Adds to the target's colour and leaves its alpha. */
	rhi::BlendAttachment AdditiveBlend();

	using RasterDescFn = std::function<RasterProgram::Desc()>;
	/** @brief Setup. A raster program whose target formats are known only once the engine's targets are. */
	RenderGraph::Frame::DeclaredProgram<RasterProgram> DeclareRaster(std::string a_name, RasterDescFn a_desc);

	/** @brief Which of the sky's tables have a producer. */
	struct SkyReads
	{
		bool medium = false;
		bool fog = false;
		bool sky = false;
		bool clouds = false;

		bool operator==(const SkyReads&) const = default;
	};

	/** @brief Setup, for the first overlay that reads the sky's tables. */
	void SetupSky();
	/** @brief Render side. The tables that have a producer now. */
	SkyReads SeeSky();
	/** @brief Prepass of each overlay that reads the sky's tables. */
	void ObserveSky();
	RenderGraph::Frame::Dependencies SkyDependencies();
	SkyReads SkyAt(const RenderGraph::Frame::Inputs& a_in);
	/** @brief The handle table, in the order of OVERLAY_SKY_TABLE. */
	std::vector<Bind> SkyTable(const SkyReads& a_reads);
	std::vector<std::pair<std::string, std::string>> SkyDefines();

	/** @brief The descriptor of a texture that reads zero. */
	std::uint32_t NullTexture();
}
