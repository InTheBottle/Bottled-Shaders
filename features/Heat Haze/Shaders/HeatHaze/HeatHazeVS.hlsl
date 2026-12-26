#include "HeatHaze/Common.hlsli"

HeatHaze::Interpolants main(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	float4 plume = ORG_CB(Frame).Plumes[instanceID];
	uint index = vertexID < 3u ? vertexID : 6u - vertexID;
	float2 corner = float2(index & 1u, index >> 1u);

	float3 base = plume.xyz - FrameBuffer::CameraPosAdjust.xyz;
	float3 side = float3(base.y, -base.x, 0.0);
	side /= max(length(side), 1e-3);

	float3 positionWS = base + side * (corner.x * 2.0 - 1.0) * plume.w * HeatHaze::PlumeWidthScale;
	positionWS.z += corner.y * plume.w * HeatHaze::PlumeHeightScale;

	HeatHaze::Interpolants output;
	output.Position = mul(FrameBuffer::CameraViewProj, float4(positionWS, 1.0));
	output.PlumeCoord = float2(corner.x * 2.0 - 1.0, corner.y);
	output.Fade = ORG_CB(Frame).PlumeParams[instanceID].x;
	output.Seed = ORG_CB(Frame).PlumeParams[instanceID].y;
	output.ViewDepth = output.Position.w;
	return output;
}
