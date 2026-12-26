#ifndef __SHELL_CULL_HLSLI__
#define __SHELL_CULL_HLSLI__

// Mirrors SceneRenderer/Extensions/ShellLayers.h.
namespace ShellCull
{
	static const uint kDrawn = 1u << 15;

	// A shell's word in its sequence's pad. Shell 0 is the outermost.
	uint Pack(uint row, uint shell)
	{
		return (row << 16) | kDrawn | shell;
	}

	// Shells in bits 0-5, fade start and end over 16 units in bits 6-14 and 15-23, length in eighths of a unit in bits 24-31.
	uint Shells(uint cull, float distance, float pixelScale)
	{
		const float shells = float(cull & 63u);
		const float fadeStart = float((cull >> 6) & 511u) * 16.0;
		const float fadeEnd = float((cull >> 15) & 511u) * 16.0;
		const float length = float(cull >> 24) / 8.0;
		const float fade = saturate((fadeEnd - distance) / max(fadeEnd - fadeStart, 1.0));
		const float pixels = pixelScale > 0.0 ? ceil(length * pixelScale / max(distance, 1.0)) + 1.0 : shells;
		return fade > 0.0 ? uint(clamp(min(ceil(shells * fade), pixels), 1.0, shells)) : 0u;
	}
}

#endif  // __SHELL_CULL_HLSLI__
