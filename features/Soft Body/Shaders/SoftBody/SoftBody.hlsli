#ifndef __SOFT_BODY_HLSLI__
#define __SOFT_BODY_HLSLI__

#include "Common/BottledRegisters.hlsli"
#include "Common/Color.hlsli"

// Per-vertex deformation from a provider (include/CSVertexDeformationAPI.h). SOFT_BODY is defined for every skinned build while the
// Soft Body feature is loaded. An object whose shape no provider publishes names row 0, which leaves it as it is.
// DCLF's refraction draw is one build for every object, so it has no SKINNED.
#if (defined(SKINNED) || (defined(DCLF_PULLED) && defined(RENDER_NORMAL))) && defined(DCLF_BINDLESS)
#	define SOFT_BODY_SCENE
#	if defined(VSHADER)
#		define SOFT_BODY_VS
#	endif
// The two stages agree on the interpolator only here: a pixel build keeps SKINNED only with model space normals.
#	if defined(MODELSPACENORMALS)
#		define SOFT_BODY_CONTACT
#	endif

namespace SoftBody
{
#	if defined(VSHADER)
	// Mirrors Integrations/SoftBody/SoftBody.h's Row
	struct Row
	{
		uint4 A;
		uint4 B;
	};

	// The shapes, then every shape's vertex records (CSVertexDeformationVertex, one a row) and contacts (eight a row)
	StructuredBuffer<Row> Rows : register(SOFT_BODY_REGISTER);

	static uint VertexIndex;  // the vertex's index in its geometry, set by main

	// Shape flags
	static const uint HasVertices = 1 << 0;
	static const uint HasContacts = 1 << 1;
	// The same records were drawn in an earlier frame: nothing has moved, and the previous offsets are the offsets
	static const uint Settled = 1 << 2;
	// The shape came to rest this frame. Its vertex records are still those of the frame before, whose offsets
	// are the previous offsets.
	static const uint Settling = 1 << 3;

	struct Deformation
	{
		float3 Offset;
		float3 PreviousOffset;
		float3x3 Rotation;
		float3 Contact;  // pressure 0 .. 1, stretch -1 .. 1, 1 when the vertex has a record
	};

	Deformation Load(uint a_object)
	{
		Deformation result;
		result.Offset = 0.0;
		result.PreviousOffset = 0.0;
		result.Rotation = float3x3(1, 0, 0, 0, 1, 0, 0, 0, 1);
		result.Contact = 0.0;

		const uint shapeRow = DCLFShading[a_object].SoftBody;
		[branch] if (shapeRow != 0)
		{
			uint count, stride;
			Rows.GetDimensions(count, stride);
			const uint4 shape = shapeRow < count ? Rows[shapeRow].A : 0;  // vertices, flags, first vertex row, first contact row
			if (VertexIndex < shape.x) {
				const uint vertexRow = shape.z + VertexIndex;
				if ((shape.y & (HasVertices | Settling)) != 0 && vertexRow < count) {
					const Row vertex = Rows[vertexRow];
					const float3 offset = asfloat(vertex.A.xyz);
					if ((shape.y & HasVertices) != 0) {
						result.Offset = offset;
						result.PreviousOffset = (shape.y & Settled) != 0 ? offset : asfloat(uint3(vertex.A.w, vertex.B.xy));
						result.Contact.z = 1.0;

						const int2 rotation = asint(vertex.B.zw);
						float4 q = float4((rotation.x << 16) >> 16, rotation.x >> 16, (rotation.y << 16) >> 16, rotation.y >> 16);
						const float lengthSq = dot(q, q);
						if (lengthSq > 0.0) {
							q *= rsqrt(lengthSq);
							const float3 q2 = q.xyz + q.xyz;
							const float3 w = q.w * q2;
							const float3 x = q.x * q2;
							const float2 y = q.y * q2.yz;
							const float z = q.z * q2.z;
							result.Rotation = float3x3(
								1.0 - (y.x + z), x.y - w.z, x.z + w.y,
								x.y + w.z, 1.0 - (x.x + z), y.y - w.x,
								x.z - w.y, y.y + w.x, 1.0 - (x.x + y.x));
						}
					} else {
						result.PreviousOffset = offset;
					}
				}

				const uint contactRow = shape.w + (VertexIndex >> 3);
				if ((shape.y & HasContacts) != 0 && contactRow < count) {
					const Row contacts = Rows[contactRow];
					const uint contact = (VertexIndex & 4) != 0 ? contacts.B[VertexIndex & 3] : contacts.A[VertexIndex & 3];
					const int stretch = (int)(contact << 16) >> 24;
					result.Contact.xy = float2((contact & 0xFF) / 255.0, max(stretch / 127.0, -1.0));
				}
			}
		}
		return result;
	}
#	endif  // VSHADER

#	if defined(PSHADER)
	// Shades skin by what the plugin says presses on it. contact as in Deformation. skin: 0 .. 1, how much of the pixel is skin.
	// The debug views show every published shape.
	void ShadeContact(inout float3 baseColor, float3 contact, float skin)
	{
		if (contact.z < 0.5)
			return;

		const uint view = SharedData::softBodySettings.DebugView;
		if (view == 1)
			baseColor = float3(contact.x, 0.05, 0.05);
		else if (view == 2)
			baseColor = float3(max(contact.y, 0.0), 0.05, max(-contact.y, 0.0));
		if (view != 0)
			return;

		// Pressing pushes the blood out of skin: paler and less saturated
		const float pale = Color::RGBToLuminance(baseColor);
		baseColor = lerp(baseColor, lerp(baseColor, pale, 0.6) * 1.15, contact.x * skin * SharedData::softBodySettings.PressureBlanch);
	}
#	endif  // PSHADER
}
#endif  // DCLF_BINDLESS

#endif  // __SOFT_BODY_HLSLI__
