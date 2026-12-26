#include "ENBEffectPrePass.h"

#include "Features/Effects11.h"
#include "Snapshot/FrameCamera.h"

void ENBEffectPrePass::UpdateEffectVariables()
{
	float4 sunDirection{ 0.0f, 0.0f, 1.0f, 0.0f };
	float4 sunColor{};
	if (const auto& frame = Effects11::FrameBlock(); frame.hasSunLight) {
		const auto view = Snapshot::FrameCamera::Post().GetCameraView().Transpose();
		const auto direction = DirectX::SimpleMath::Vector4::Transform(
			DirectX::SimpleMath::Vector4(frame.sunDirection.x, frame.sunDirection.y, frame.sunDirection.z, 0.0f), view);
		sunDirection = float4{ direction.x, direction.y, direction.z, frame.sunVisibility };
		sunColor = float4{ frame.sunLightColor.x, frame.sunLightColor.y, frame.sunLightColor.z, frame.sunVisibility };
	}
	SetVectorVariable("SunDirection", &sunDirection, sizeof(sunDirection));
	SetVectorVariable("SunColor", &sunColor, sizeof(sunColor));
}
