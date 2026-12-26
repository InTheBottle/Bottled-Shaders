#pragma once

// The shader resource registers a scene draw can read, shared by the pipelines, the frame record and the registrations.

#include <array>
#include <cstdint>

namespace SceneRenderer
{
	/** @brief D3D11's registers t0-t127. Core counts its own down from the top of these. */
	inline constexpr std::uint32_t kCoreTextureRegisters = 128;
	/** @brief Every register a scene draw maps. t128 and up have no D3D11 counterpart, so only a DXC build may declare them. */
	inline constexpr std::uint32_t kTextureRegisters = 192;
	/** @brief One bit per register, 64 a word. */
	using TextureRegisterMask = std::array<std::uint64_t, kTextureRegisters / 64>;
	static_assert(kTextureRegisters % 64 == 0);
}
