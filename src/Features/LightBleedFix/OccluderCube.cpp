#include "OccluderCube.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace OccluderCube
{
	namespace
	{
		using InteriorVoxel::Vector;

		constexpr float kTexel = 2.0f / kSize;
		constexpr float kEmbedded = 16.0f;    // a light this far behind a one-sided surface still shines out of it
		constexpr float kSlopeReach = 0.02f;  // most a slanted surface is moved back, of the radius

		float Dot(const Vector& a_a, const Vector& a_b) { return a_a[0] * a_b[0] + a_a[1] * a_b[1] + a_a[2] * a_b[2]; }
		Vector Cross(const Vector& a_a, const Vector& a_b) { return { a_a[1] * a_b[2] - a_a[2] * a_b[1], a_a[2] * a_b[0] - a_a[0] * a_b[2], a_a[0] * a_b[1] - a_a[1] * a_b[0] }; }

		/// A triangle clipped by a face's four sides, at most a corner more for each.
		struct Polygon
		{
			std::array<Vector, 8> corners{};
			std::size_t count = 0;
		};

		Polygon Clip(const Polygon& a_polygon, int a_axis, float a_sign)
		{
			const auto side = [&](const Vector& a_corner) { return a_corner[2] - a_sign * a_corner[a_axis]; };
			Polygon out;
			for (std::size_t i = 0; i < a_polygon.count; ++i) {
				const auto& from = a_polygon.corners[i];
				const auto& to = a_polygon.corners[(i + 1) % a_polygon.count];
				const float a = side(from);
				const float b = side(to);
				if (a >= 0.0f && out.count < out.corners.size())
					out.corners[out.count++] = from;
				if ((a >= 0.0f) != (b >= 0.0f) && out.count < out.corners.size()) {
					const float t = a / (a - b);
					out.corners[out.count++] = { std::lerp(from[0], to[0], t), std::lerp(from[1], to[1], t), std::lerp(from[2], to[2], t) };
				}
			}
			return out;
		}

		/// Draws the triangle into a face whose axis is the corners' third component, by its edges' planes through the light.
		void DrawFace(const std::array<Vector, 3>& a_corners, float a_radius, std::uint16_t* a_texels)
		{
			Polygon polygon{ { a_corners[0], a_corners[1], a_corners[2] }, 3 };
			for (int i = 0; i < 4 && polygon.count; ++i)
				polygon = Clip(polygon, i >> 1, i & 1 ? -1.0f : 1.0f);
			if (polygon.count < 3)
				return;
			float lo[2] = { 1.0f, 1.0f };
			float hi[2] = { -1.0f, -1.0f };
			for (std::size_t i = 0; i < polygon.count; ++i) {
				const auto& corner = polygon.corners[i];
				for (int a = 0; a < 2; ++a) {
					const float at = corner[a] / std::max(corner[2], 1e-6f);
					lo[a] = std::min(lo[a], std::max(at, -1.0f));
					hi[a] = std::max(hi[a], std::min(at, 1.0f));
				}
			}
			int first[2], last[2];
			for (int a = 0; a < 2; ++a) {
				first[a] = std::clamp(static_cast<int>(std::floor((lo[a] + 1.0f) / kTexel - 0.5f)), 0, static_cast<int>(kSize) - 1);
				last[a] = std::clamp(static_cast<int>(std::ceil((hi[a] + 1.0f) / kTexel - 0.5f)), 0, static_cast<int>(kSize) - 1);
			}

			std::array<Vector, 3> planes{ Cross(a_corners[1], a_corners[2]), Cross(a_corners[2], a_corners[0]), Cross(a_corners[0], a_corners[1]) };
			const float volume = std::abs(Dot(a_corners[0], planes[0]));
			const float sign = Dot(a_corners[0], planes[0]) < 0.0f ? -1.0f : 1.0f;
			Vector normal{};
			std::array<float, 3> reach{};  // half a texel, so neighbouring pieces leave no gap
			for (std::size_t i = 0; i < 3; ++i) {
				for (int a = 0; a < 3; ++a) {
					planes[i][a] *= sign;
					normal[a] += planes[i][a];
				}
				reach[i] = 0.5f * kTexel * (std::abs(planes[i][0]) + std::abs(planes[i][1]));
			}
			const float slope = 0.5f * kTexel * (std::abs(normal[0]) + std::abs(normal[1]));
			for (int y = first[1]; y <= last[1]; ++y) {
				const float v = (static_cast<float>(y) + 0.5f) * kTexel - 1.0f;
				for (int x = first[0]; x <= last[0]; ++x) {
					const Vector ray{ (static_cast<float>(x) + 0.5f) * kTexel - 1.0f, v, 1.0f };
					if (Dot(planes[0], ray) < -reach[0] || Dot(planes[1], ray) < -reach[1] || Dot(planes[2], ray) < -reach[2])
						continue;
					const float facing = Dot(normal, ray);
					if (!(facing > 0.0f))
						continue;
					const float length = std::sqrt(Dot(ray, ray)) * volume;
					const float distance = length / facing / a_radius;
					if (!(distance < 1.0f))
						continue;
					const float back = std::min(length / std::max(facing - slope, 1e-12f) / a_radius, distance + kSlopeReach);
					auto& texel = a_texels[static_cast<std::size_t>(y) * kSize + static_cast<std::size_t>(x)];
					texel = std::min(texel, static_cast<std::uint16_t>(std::min(back, 1.0f) * 65535.0f));
				}
			}
		}
	}

	std::vector<std::uint16_t> Draw(const std::vector<InteriorVoxel::Instance>& a_instances, const Vector& a_light, float a_radius)
	{
		constexpr std::size_t kFaceTexels = static_cast<std::size_t>(kSize) * kSize;
		std::vector<std::uint16_t> texels(kFaceTexels * kFaces, 0xFFFF);
		std::vector<Vector> corners;
		for (const auto& instance : a_instances) {
			const auto& mesh = *instance.mesh;
			corners.resize(mesh.positions.size());
			for (std::size_t i = 0; i < corners.size(); ++i) {
				for (int r = 0; r < 3; ++r)
					corners[i][r] = Dot({ instance.rows[r][0], instance.rows[r][1], instance.rows[r][2] }, mesh.positions[i]) + instance.rows[r][3] - a_light[r];
			}
			for (std::size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
				const std::array<std::uint32_t, 3> index{ mesh.indices[t], mesh.indices[t + 1], mesh.indices[t + 2] };
				if (std::ranges::max(index) >= corners.size())
					continue;
				const std::array<Vector, 3> q{ corners[index[0]], corners[index[1]], corners[index[2]] };
				bool reached = true;
				for (int a = 0; a < 3; ++a)
					reached &= std::min({ q[0][a], q[1][a], q[2][a] }) < a_radius && std::max({ q[0][a], q[1][a], q[2][a] }) > -a_radius;
				if (!reached)
					continue;
				const Vector normal = Cross({ q[1][0] - q[0][0], q[1][1] - q[0][1], q[1][2] - q[0][2] }, { q[2][0] - q[0][0], q[2][1] - q[0][1], q[2][2] - q[0][2] });
				const float area = std::sqrt(Dot(normal, normal));
				const float behind = area > 1e-6f ? Dot(normal, q[0]) / area : 0.0f;
				if (std::abs(behind) < 1e-2f || (!instance.twoSided && behind > 0.0f && behind < kEmbedded))
					continue;
				for (std::uint32_t face = 0; face < kFaces; ++face) {
					const auto axis = static_cast<int>(face >> 1);
					const float sign = face & 1 ? -1.0f : 1.0f;
					std::array<Vector, 3> turned;
					for (int i = 0; i < 3; ++i)
						turned[i] = { q[i][(axis + 1) % 3], q[i][(axis + 2) % 3], sign * q[i][axis] };
					if (std::max({ turned[0][2], turned[1][2], turned[2][2] }) > 0.0f)
						DrawFace(turned, a_radius, texels.data() + kFaceTexels * face);
				}
			}
		}
		return texels;
	}
}
