// The depth pyramid of a reversed scene depth (RenderGraph/ReversedDepth.h): ORGModuleServices/Hzb.hlsl storing 1 - depth, so its maximum
// still keeps the farthest surface and the occlusion tests read standard depth. The depth fetch is the module's only Load, and the splat
// that follows it there applies to the 1.

#define Load(a_at) Load(a_at) * -1.0f + float(1.0f)
#include "ORGModuleServices/Hzb.hlsl"
