#pragma once

#include <array>
#include <span>

#include <rhi.h>

/**
* @brief The Reverse Z-Buffer feature's convention: near is depth 1, far is 0, in a floating point depth.
*
* The convention belongs to the depth target. While it is on, every D32_FLOAT_S8X24 target is reversed (the main depth, its copies and the
* reflection faces' depths) and every other depth is standard (shadow maps, occlusion maps, the terrain pages). What draws into a
* reversed target flips its depth test and bias, clears to 0, mirrors its viewport's depth range and projects with a reversed camera.
* Culling stays in standard depth: the depth pyramids store 1 - depth and the cull cameras are converted back.
*/
namespace RenderGraph::ReversedDepth
{
	/** @brief Fixes the convention for the session, before the first depth target is declared. */
	void Latch(bool a_active);

	/** @brief Whether this session's scene depth is reversed. */
	bool Active();

	/** @brief The engine depth targets the convention converts, by RENDER_TARGETS_DEPTHSTENCIL. */
	bool Converts(std::uint32_t a_depthTarget);

	/** @brief The depth-stencil view format of a scene view's own depth: the converted one, or the engine's D24S8. */
	DXGI_FORMAT SceneDepthFormat();

	/** @brief Whether a depth of this view or image format is reversed. */
	bool IsReversed(rhi::Format a_format);

	/** @brief The far plane's depth in the scene's targets. */
	float SceneClear();

	/** @brief The far plane's depth in a target of this format, the value it is cleared to. */
	float ClearValue(rhi::Format a_format);

	/** @brief Mirrors a depth test and a depth bias made for standard depth, when the target is reversed. */
	void Convert(rhi::Format a_dsvFormat, rhi::DepthStencilState& a_depth, rhi::RasterState& a_raster);

	/** @brief A scene viewport's depth range, mirrored while the scene depth is reversed. */
	std::array<float, 2> SceneRange(float a_min, float a_max);

	/** @brief Reverses a row-major row-vector projection and view-projection pair while the scene depth is reversed. */
	void ReverseCamera(std::array<float, 16>& a_proj, std::array<float, 16>& a_viewProj);

	/** @brief Converts the shader-order view-projection of a scene view back to standard depth, for culling. */
	void ToStandardClip(std::span<float, 16> a_viewProj);

	/** @brief ToStandardClip for the shader-order inverse: it then takes standard clip positions. */
	void ToStandardInverse(std::span<float, 16> a_inverse);
}
