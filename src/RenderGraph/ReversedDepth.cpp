#include "RenderGraph/ReversedDepth.h"

#include <atomic>

namespace RenderGraph::ReversedDepth
{
	namespace
	{
		constexpr DXGI_FORMAT kReversedFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;

		std::atomic<bool> g_active{ false };

		rhi::CompareOp Mirrored(rhi::CompareOp a_op)
		{
			switch (a_op) {
			case rhi::CompareOp::Less:
				return rhi::CompareOp::Greater;
			case rhi::CompareOp::LessEqual:
				return rhi::CompareOp::GreaterEqual;
			case rhi::CompareOp::Greater:
				return rhi::CompareOp::Less;
			case rhi::CompareOp::GreaterEqual:
				return rhi::CompareOp::LessEqual;
			default:
				return a_op;
			}
		}
	}

	void Latch(bool a_active)
	{
		g_active.store(a_active, std::memory_order_release);
	}

	bool Active()
	{
		return g_active.load(std::memory_order_acquire);
	}

	bool Converts(std::uint32_t a_depthTarget)
	{
		using Target = RE::RENDER_TARGETS_DEPTHSTENCIL::RENDER_TARGET_DEPTHSTENCIL;
		if (!Active())
			return false;
		switch (static_cast<Target>(a_depthTarget)) {
		case Target::kMAIN:
		case Target::kMAIN_COPY:
		case Target::kPOST_ZPREPASS_COPY:
		case Target::kPOST_WATER_COPY:
		case Target::kCUBEMAP_REFLECTIONS:
			return true;
		default:
			return false;
		}
	}

	DXGI_FORMAT SceneDepthFormat()
	{
		return Active() ? kReversedFormat : DXGI_FORMAT_D24_UNORM_S8_UINT;
	}

	bool IsReversed(rhi::Format a_dsvFormat)
	{
		return Active() && (a_dsvFormat == rhi::Format::D32_Float_S8X24_UInt || a_dsvFormat == rhi::Format::R32G8X24_Typeless);
	}

	float SceneClear()
	{
		return Active() ? 0.0f : 1.0f;
	}

	float ClearValue(rhi::Format a_dsvFormat)
	{
		return IsReversed(a_dsvFormat) ? 0.0f : 1.0f;
	}

	void Convert(rhi::Format a_dsvFormat, rhi::DepthStencilState& a_depth, rhi::RasterState& a_raster)
	{
		if (!IsReversed(a_dsvFormat))
			return;
		a_depth.depthFunc = Mirrored(a_depth.depthFunc);
		a_raster.depthBias = -a_raster.depthBias;
		a_raster.depthBiasClamp = -a_raster.depthBiasClamp;
		a_raster.slopeScaledDepthBias = -a_raster.slopeScaledDepthBias;
	}

	std::array<float, 2> SceneRange(float a_min, float a_max)
	{
		if (!Active())
			return { a_min, a_max };
		return { 1.0f - a_max, 1.0f - a_min };
	}

	void ReverseCamera(std::array<float, 16>& a_proj, std::array<float, 16>& a_viewProj)
	{
		if (!Active())
			return;
		// Clip z becomes w - z. The projection's own two entries subtract without rounding and the view adds no translation, so the
		// view-projection is remade from them rather than from its rounded column.
		const float scale = a_proj[11] - a_proj[10];
		const float offset = a_proj[15] - a_proj[14];
		const bool perspective = a_proj[11] != 0.0f;
		a_proj[10] = scale;
		a_proj[14] = offset;
		for (std::size_t row = 0; row < 4; ++row) {
			float& z = a_viewProj[row * 4 + 2];
			const float w = a_viewProj[row * 4 + 3];
			z = perspective ? w * scale + (row == 3 ? offset : 0.0f) : w - z;
		}
	}

	void ToStandardClip(std::span<float, 16> a_viewProj)
	{
		if (!Active())
			return;
		for (std::size_t column = 0; column < 4; ++column)
			a_viewProj[8 + column] = a_viewProj[12 + column] - a_viewProj[8 + column];
	}

	void ToStandardInverse(std::span<float, 16> a_inverse)
	{
		if (!Active())
			return;
		for (std::size_t row = 0; row < 4; ++row) {
			a_inverse[row * 4 + 3] += a_inverse[row * 4 + 2];
			a_inverse[row * 4 + 2] = -a_inverse[row * 4 + 2];
		}
	}
}
