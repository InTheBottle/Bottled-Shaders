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

	// The shapes, then every shape's vertex records (CSVertexDeformationVertex, one a row), contacts and surfaces (eight a row)
	StructuredBuffer<Row> Rows : register(SOFT_BODY_REGISTER);

	static uint VertexIndex;     // the vertex's index in its geometry, set by SetVertex
	static DCLFStream Vertices;  // the geometry's vertex buffer

	// Shape flags
	static const uint HasVertices = 1 << 0;
	static const uint HasContacts = 1 << 1;
	// The same records were drawn in an earlier frame: nothing has moved, and the previous offsets are the offsets
	static const uint Settled = 1 << 2;
	// The shape came to rest this frame. Its vertex records are still those of the frame before, whose offsets
	// are the previous offsets.
	static const uint Settling = 1 << 3;
	static const uint HasSurfaces = 1 << 4;

	struct Deformation
	{
		float3 Offset;
		float3 PreviousOffset;
		float3x3 Rotation;
		float4 Contact;  // pressure 0 .. 1, stretch -1 .. 1, curve weight 0 .. 1, 1 on a shape the plugin publishes
	};

	// What the plugin published for one of the geometry's own vertices
	struct Corner
	{
		float3 Offset;
		float3 PreviousOffset;
		float4 Rotation;  // unit quaternion
		float4 Contact;
		float3 Normal;  // at rest, in the geometry's space
	};

	// Before the streams are moved to the vertex
	void SetVertex(uint a_index, DCLFStream a_vertices)
	{
		VertexIndex = a_index;
		Vertices = a_vertices;
	}

	uint LoadWord(uint a_first, uint a_index, uint a_count)
	{
		const uint row = a_first + (a_index >> 3);
		if (row >= a_count)
			return 0;
		const Row words = Rows[row];
		return (a_index & 4) != 0 ? words.B[a_index & 3] : words.A[a_index & 3];
	}

	Corner LoadCorner(Row a_shape, uint a_index, uint a_count)
	{
		Corner corner;
		corner.Offset = 0.0;
		corner.PreviousOffset = 0.0;
		corner.Rotation = float4(0.0, 0.0, 0.0, 1.0);
		corner.Contact = float4(0.0, 0.0, 0.0, 1.0);
		corner.Normal = 0.0;

		const uint flags = a_shape.A.y;
		const uint vertexRow = a_shape.A.z + a_index;
		if ((flags & (HasVertices | Settling)) != 0 && vertexRow < a_count) {
			const Row vertex = Rows[vertexRow];
			const float3 offset = asfloat(vertex.A.xyz);
			if ((flags & HasVertices) != 0) {
				corner.Offset = offset;
				corner.PreviousOffset = (flags & Settled) != 0 ? offset : asfloat(uint3(vertex.A.w, vertex.B.xy));
				const int2 rotation = asint(vertex.B.zw);
				const float4 q = float4((rotation.x << 16) >> 16, rotation.x >> 16, (rotation.y << 16) >> 16, rotation.y >> 16);
				precise float lengthSq = dot(q, q);
				if (lengthSq > 0.0)
					corner.Rotation = q * rsqrt(lengthSq);
			} else {
				corner.PreviousOffset = offset;
			}
		}
		if ((flags & HasContacts) != 0) {
			const uint contact = LoadWord(a_shape.A.w, a_index, a_count);
			const int stretch = (int)(contact << 16) >> 24;
			corner.Contact.xy = float2((contact & 0xFF) / 255.0, max(stretch / 127.0, -1.0));
		}
		if ((flags & HasSurfaces) != 0) {
			const uint surface = LoadWord(a_shape.B.x, a_index, a_count);
			corner.Contact.z = (surface >> 24) / 255.0;
			corner.Normal = (int3(surface << 24, surface << 16, surface << 8) >> 24) / 127.0;
		}
		return corner;
	}

	float3 Rotate(float4 q, float3 v)
	{
		precise float3 t = 2.0 * cross(q.xyz, v);
		precise float3 rotated = v + q.w * t + cross(q.xyz, t);
		return rotated;
	}

	float3x3 MatrixOf(float4 q)
	{
		const float3 q2 = q.xyz + q.xyz;
		const float3 w = q.w * q2;
		const float3 x = q.x * q2;
		const float2 y = q.y * q2.yz;
		const float z = q.z * q2.z;
		return float3x3(
			1.0 - (y.x + z), x.y - w.z, x.z + w.y,
			x.y + w.z, 1.0 - (x.x + z), y.y - w.x,
			x.z - w.y, y.y + w.x, 1.0 - (x.x + y.x));
	}

	float3 CornerPosition(uint a_index)
	{
		return asfloat(DCLFStreamLoad(uint3, DeviceRefAdd(Vertices.address, a_index * Vertices.stride)));
	}

	// Phong tessellation: the point on the flat triangle is pulled toward its projections onto the corners' tangent planes. The corners'
	// positions share an origin.
	float3 GetBulge(float3 a_positions[3], float3 a_normals[3], float3 a_share, float a_strength)
	{
		precise float3 onTriangle = a_share.x * a_positions[0] + a_share.y * a_positions[1] + a_share.z * a_positions[2];
		precise float3 along = -a_strength * a_share * float3(dot(onTriangle - a_positions[0], a_normals[0]), dot(onTriangle - a_positions[1], a_normals[1]), dot(onTriangle - a_positions[2], a_normals[2]));
		precise float3 bulge = along.x * a_normals[0] + along.y * a_normals[1] + along.z * a_normals[2];
		return bulge;
	}

	// A vertex of a finer mesh, past the geometry's own (SceneRenderer::SkinFiner): it lies on the triangle between three of them, and its
	// record ends with which and where. a_bones turns the vertex's skin at rest to the world; the corners are taken to turn with it.
	Deformation LoadBetween(Row a_shape, uint a_count, float3x3 a_bones)
	{
		Deformation result;
		result.Offset = 0.0;
		result.PreviousOffset = 0.0;
		result.Rotation = float3x3(1, 0, 0, 0, 1, 0, 0, 0, 1);
		result.Contact = 0.0;

		const uint2 words = DCLFStreamLoad(uint2, DeviceRefAdd(Vertices.address, (VertexIndex + 1) * Vertices.stride - 8));
		const uint3 parents = uint3(words.x & 0xFFFF, words.x >> 16, words.y & 0xFFFF);
		const uint3 parts = uint3((words.y >> 16) & 31, (words.y >> 21) & 31, (words.y >> 26) & 31);
		if (any(parents >= a_shape.A.x) || parts.x + parts.y > parts.z || parts.z == 0)
			return result;
		precise float3 share = float3(parts.x, parts.y, parts.z - parts.x - parts.y) / parts.z;

		float3 positions[3];
		float3 previousPositions[3];
		float3 normals[3];
		float4 rotation = 0.0;
		float4 reference = 0.0;
		const float3 origin = CornerPosition(parents.x);
		[unroll] for (uint i = 0; i < 3; ++i)
		{
			const Corner corner = LoadCorner(a_shape, parents[i], a_count);
			precise float3 turned = mul(a_bones, CornerPosition(parents[i]) - origin);
			precise float3 position = turned + corner.Offset;
			precise float3 previousPosition = turned + corner.PreviousOffset;
			positions[i] = position;
			previousPositions[i] = previousPosition;
			precise float3 normal = Rotate(corner.Rotation, mul(a_bones, corner.Normal));
			precise float lengthSq = dot(normal, normal);
			normals[i] = lengthSq > 0.0 ? normal * rsqrt(lengthSq) : 0.0;
			if (i == 0)
				reference = corner.Rotation;
			result.Offset += share[i] * corner.Offset;
			result.PreviousOffset += share[i] * corner.PreviousOffset;
			result.Contact += share[i] * (lengthSq > 0.0 ? corner.Contact : float4(corner.Contact.xy, 0.0, corner.Contact.w));
			rotation += share[i] * (dot(corner.Rotation, reference) < 0.0 ? -corner.Rotation : corner.Rotation);
		}
		result.Rotation = MatrixOf(normalize(rotation));
		precise float strength = asfloat(a_shape.B.y) * result.Contact.z;
		result.Offset += GetBulge(positions, normals, share, strength);
		// The corners' normals of the frame before are not known, so this frame's stand in for them
		result.PreviousOffset += GetBulge(previousPositions, normals, share, strength);
		return result;
	}

	Deformation Load(uint a_object, float3x3 a_bones)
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
			Row shape = (Row)0;  // A: vertices, flags, first vertex row, first contact row. B: first surface row, curve strength
			if (shapeRow < count)
				shape = Rows[shapeRow];
			[branch] if (VertexIndex < shape.A.x)
			{
				const Corner corner = LoadCorner(shape, VertexIndex, count);
				result.Offset = corner.Offset;
				result.PreviousOffset = corner.PreviousOffset;
				result.Rotation = MatrixOf(corner.Rotation);
				result.Contact = corner.Contact;
			}
			else if (shape.A.x != 0)
			{
				result = LoadBetween(shape, count, a_bones);
			}
		}
		return result;
	}
#	endif  // VSHADER

#	if defined(PSHADER)
	// Shades skin by what the plugin says presses on it. contact as in Deformation. skin: 0 .. 1, how much of the pixel is skin.
	// The debug views show every published shape.
	void ShadeContact(inout float3 baseColor, float4 contact, float skin)
	{
		if (contact.w < 0.5)
			return;

		const uint view = SharedData::softBodySettings.DebugView;
		if (view == 1)
			baseColor = float3(contact.x, 0.05, 0.05);
		else if (view == 2)
			baseColor = float3(max(contact.y, 0.0), 0.05, max(-contact.y, 0.0));
		else if (view == 3)
			baseColor = contact.z;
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
