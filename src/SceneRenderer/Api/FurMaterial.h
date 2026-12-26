#pragma once

#include <cstdint>

#include <winrt/base.h>

struct ID3D11ShaderResourceView;

namespace SceneRenderer::Api
{
	/** @brief What a geometry's fur shells are drawn with. */
	struct FurMaterial
	{
		static constexpr std::uint32_t kSingleChannel = 1u << 0;  // the shell texture's strands are in its red channel
		static constexpr std::uint32_t kRootTest = 1u << 1;       // hides strands whose roots something covers
		static constexpr std::uint32_t kOverlay = 1u << 2;        // drawn over another geometry's fur
		winrt::com_ptr<ID3D11ShaderResourceView> shells;
		winrt::com_ptr<ID3D11ShaderResourceView> normals;  // the model space normals, null for a geometry with vertex normals
		std::uint32_t shellCount = 0;
		std::uint32_t flags = 0;
		float length = 0.0f, droop = 0.0f, rootThreshold = 0.0f, tipThreshold = 0.0f, rootDarkening = 0.0f;
		float shellColor = 0.0f, shellEncoding = 0.0f;
		float fadeStart = 0.0f, fadeEnd = 0.0f;
		bool operator==(const FurMaterial&) const = default;
	};
}
