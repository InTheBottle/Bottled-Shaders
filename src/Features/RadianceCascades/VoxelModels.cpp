#include "Features/RadianceCascades/VoxelModels.h"

#include "Features/RadianceCascades/VoxelScene.h"
#include "Globals.h"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace
{
	constexpr uint kPoolEntries = 4u << 20;
	constexpr size_t kUploadBudget = 256u << 10;
	constexpr int kMaxCells = 1023;

	struct Vec
	{
		float x = 0.0f, y = 0.0f, z = 0.0f;
		float& operator[](int i) { return i == 0 ? x : (i == 1 ? y : z); }
		float operator[](int i) const { return i == 0 ? x : (i == 1 ? y : z); }
	};

	Vec Sub(const Vec& a, const Vec& b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
	Vec Cross(const Vec& a, const Vec& b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
	float Dot(const Vec& a, const Vec& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

	// Mirrors SwizzleAxis / UnswizzleAxis in VoxelizeCS.hlsl: the dominant axis becomes the depth axis.
	Vec Swizzle(const Vec& v, int a_axis)
	{
		return a_axis == 0 ? Vec{ v.y, v.z, v.x } : (a_axis == 1 ? Vec{ v.z, v.x, v.y } : v);
	}

	std::array<int, 3> Unswizzle(int u, int v, int w, int a_axis)
	{
		return a_axis == 0 ? std::array<int, 3>{ w, u, v } : (a_axis == 1 ? std::array<int, 3>{ v, w, u } : std::array<int, 3>{ u, v, w });
	}

	// Mirrors FaceBits in VoxelWrite.hlsli.
	uint FaceBits(const Vec& n)
	{
		const float a[3] = { std::abs(n.x), std::abs(n.y), std::abs(n.z) };
		uint bits = 0;
		for (int k = 0; k < 3; ++k) {
			const bool dominant = a[k] >= std::max(a[(k + 1) % 3], a[(k + 2) % 3]);
			if (n[k] > 0.3f || (dominant && n[k] >= 0.0f))
				bits |= 1u << (2 * k);
			if (n[k] < -0.3f || (dominant && n[k] < 0.0f))
				bits |= 2u << (2 * k);
		}
		return bits;
	}

	// Conservative dominant-axis column raster, mirroring the loop in VoxelizeCS.hlsl; positions are in cells. Visits (x, y, z, column wholly inside the triangle, cells in the column).
	template <class F>
	void Raster(const Vec (&p)[3], const Vec& n, const int (&dims)[3], F&& a_visit)
	{
		const float an[3] = { std::abs(n.x), std::abs(n.y), std::abs(n.z) };
		const int axis = an[0] >= an[1] && an[0] >= an[2] ? 0 : (an[1] >= an[2] ? 1 : 2);
		const Vec q[3] = { Swizzle(p[0], axis), Swizzle(p[1], axis), Swizzle(p[2], axis) };
		const Vec sn = Swizzle(n, axis);
		const Vec size = Swizzle({ static_cast<float>(dims[0]), static_cast<float>(dims[1]), static_cast<float>(dims[2]) }, axis);

		const int cellMinX = std::max(static_cast<int>(std::floor(std::min({ q[0].x, q[1].x, q[2].x }))), 0);
		const int cellMinY = std::max(static_cast<int>(std::floor(std::min({ q[0].y, q[1].y, q[2].y }))), 0);
		const int cellMaxX = std::min(static_cast<int>(std::floor(std::max({ q[0].x, q[1].x, q[2].x }))), static_cast<int>(size.x) - 1);
		const int cellMaxY = std::min(static_cast<int>(std::floor(std::max({ q[0].y, q[1].y, q[2].y }))), static_cast<int>(size.y) - 1);
		const float depthLo = std::min({ q[0].z, q[1].z, q[2].z });
		const float depthHi = std::max({ q[0].z, q[1].z, q[2].z });
		const float winding = (q[1].x - q[0].x) * (q[2].y - q[0].y) - (q[1].y - q[0].y) * (q[2].x - q[0].x) >= 0.0f ? 1.0f : -1.0f;
		const float slopeX = -sn.x / sn.z;
		const float slopeY = -sn.y / sn.z;

		for (int v = cellMinY; v <= cellMaxY; ++v) {
			for (int u = cellMinX; u <= cellMaxX; ++u) {
				bool overlaps = true;
				bool inside = true;
				for (int e = 0; e < 3 && overlaps; ++e) {
					const Vec& a = q[e];
					const Vec& b = q[(e + 1) % 3];
					const float dx = b.x - a.x;
					const float dy = b.y - a.y;
					const float gx = winding * -dy;
					const float gy = winding * dx;
					const float cx = static_cast<float>(u) + (gx > 0.0f ? 1.0f : 0.0f);
					const float cy = static_cast<float>(v) + (gy > 0.0f ? 1.0f : 0.0f);
					overlaps = winding * (dx * (cy - a.y) - dy * (cx - a.x)) >= 0.0f;
					const float fx = static_cast<float>(u) + (gx > 0.0f ? 0.0f : 1.0f);
					const float fy = static_cast<float>(v) + (gy > 0.0f ? 0.0f : 1.0f);
					inside = inside && winding * (dx * (fy - a.y) - dy * (fx - a.x)) >= 0.0f;
				}
				if (!overlaps)
					continue;
				const float depth00 = q[0].z + slopeX * (static_cast<float>(u) - q[0].x) + slopeY * (static_cast<float>(v) - q[0].y);
				const float lo = std::clamp(depth00 + std::min(slopeX, 0.0f) + std::min(slopeY, 0.0f), depthLo, depthHi);
				const float hi = std::clamp(depth00 + std::max(slopeX, 0.0f) + std::max(slopeY, 0.0f), depthLo, depthHi);
				const int w0 = std::max(static_cast<int>(std::floor(lo)), 0);
				const int w1 = std::min(static_cast<int>(std::floor(hi)), static_cast<int>(size.z) - 1);
				for (int w = w0; w <= w1; ++w) {
					const auto cell = Unswizzle(u, v, w, axis);
					a_visit(cell[0], cell[1], cell[2], inside, w1 - w0 + 1);
				}
			}
		}
	}

	struct Accum
	{
		uint faces = 0;
		uint r = 0, g = 0, b = 0, count = 0;
		float area = 0.0f;
		float share = 0.0f;  // surface in the cell over its face area: a column the triangle wholly covers counts one per column, the rest of its projected area spreads over its edge cells
		uint uv = 0;
	};

	float HalfToFloat(uint16_t a_half)
	{
		const uint sign = (a_half & 0x8000u) << 16;
		const uint exponent = (a_half >> 10) & 0x1Fu;
		const uint mantissa = a_half & 0x3FFu;
		if (exponent == 0)
			return (sign ? -1.0f : 1.0f) * std::ldexp(static_cast<float>(mantissa), -24);
		if (exponent == 31)
			return std::bit_cast<float>(sign | 0x7F800000u | (mantissa << 13));
		return std::bit_cast<float>(sign | ((exponent + 112) << 23) | (mantissa << 13));
	}

	uint PackUV(float a_u, float a_v)
	{
		auto quantize = [](float a_value) {
			const float wrapped = std::isfinite(a_value) ? a_value - std::floor(a_value) : 0.0f;
			return std::min(static_cast<uint>(wrapped * 4096.0f), 4095u);
		};
		return quantize(a_u) | (quantize(a_v) << 12);
	}
}

// Read by VoxelStampCS as (step + 1) / 4; a gain of 2 makes a plane through the cell (share about 1, or 0.5 in each of two it straddles) opaque.
uint VoxelModels::OpacityStep(float a_share)
{
	constexpr float kCoverageGain = 2.0f;
	const float opacity = std::min(1.0f, kCoverageGain * a_share);
	return static_cast<uint>(std::clamp(static_cast<int>(std::ceil(opacity * 4.0f)) - 1, 0, 3)) << 6;
}

struct VoxelModels::Shared
{
	struct Job
	{
		uint64_t serial = 0;
		TriShapeRef data;
		uint vertexCount = 0;
		uint triangleCount = 0;
		uint firstLevel = 0;
		bool uv = false;
	};
	struct Done
	{
		Built built;
		TriShapeRef data;  ///< Released on the render thread in Integrate or Reset.
	};

	std::mutex mutex;
	std::condition_variable wake;
	std::deque<Job> queue;
	std::deque<Done> done;
};

namespace
{
	// Reads the CPU copy the renderer keeps of every static mesh: BSShaderResourceManager +0x10 (140e45d30) stores vertexCount * stride vertex bytes at +0x20 and triangleCount * 3 indices at +0x28, freed only at the last release (140e46810).
	void Build(const RE::BSGraphics::TriShape* a_data, uint a_vertexCount, uint a_triangleCount, uint a_firstLevel, bool a_uv, auto& o_built)
	{
		using RE::BSGraphics::Vertex;
		const auto* data = a_data;
		if (!data || !data->rawVertexData || !data->rawIndexData || a_vertexCount == 0 || a_triangleCount == 0)
			return;
		const auto desc = data->vertexDesc;
		const uint stride = static_cast<uint>((4 * std::bit_cast<uint64_t>(desc)) & 0x3C);
		if (stride < 12)
			return;
		const bool hasNormals = desc.HasFlag(Vertex::VF_NORMAL);
		const bool hasColors = desc.HasFlag(Vertex::VF_COLORS);
		const uint normalOffset = hasNormals ? desc.GetAttributeOffset(Vertex::VA_NORMAL) : 0;
		const uint colorOffset = hasColors ? desc.GetAttributeOffset(Vertex::VA_COLOR) : 0;
		const bool hasUVs = a_uv && desc.HasFlag(Vertex::VF_UV);
		const uint uvOffset = hasUVs ? desc.GetAttributeOffset(Vertex::VA_TEXCOORD0) : 0;
		const uint8_t* vertices = data->rawVertexData;
		const uint16_t* indices = data->rawIndexData;
		const uint vertexCount = a_vertexCount;

		auto position = [&](uint i) {
			Vec v;
			std::memcpy(&v, vertices + static_cast<size_t>(i) * stride, sizeof(v));
			return v;
		};
		Vec lo = position(0);
		Vec hi = lo;
		for (uint i = 1; i < vertexCount; ++i) {
			const Vec v = position(i);
			for (int k = 0; k < 3; ++k) {
				lo[k] = std::min(lo[k], v[k]);
				hi[k] = std::max(hi[k], v[k]);
			}
		}
		for (int k = 0; k < 3; ++k) {
			if (!std::isfinite(lo[k]) || !std::isfinite(hi[k]))
				return;
		}
		o_built.origin = { lo.x, lo.y, lo.z };

		std::unordered_map<uint, Accum> cells;
		struct Touch
		{
			uint key;
			bool inside;
			int column;
		};
		std::vector<Touch> touched;
		for (uint level = a_firstLevel; level < VoxelModels::kLevels; ++level) {
			const float size = VoxelScene::kVoxelSize0 * static_cast<float>(1u << level);
			int dims[3];
			for (int k = 0; k < 3; ++k) {
				dims[k] = static_cast<int>(std::floor((hi[k] - lo[k]) / size)) + 1;
				if (dims[k] > kMaxCells)
					return;
			}
			cells.clear();
			for (uint t = 0; t < a_triangleCount; ++t) {
				uint index[3];
				Vec p[3];
				bool valid = true;
				for (int k = 0; k < 3; ++k) {
					index[k] = indices[t * 3 + k];
					valid = valid && index[k] < vertexCount;
				}
				if (!valid)
					continue;
				for (int k = 0; k < 3; ++k) {
					const Vec v = position(index[k]);
					p[k] = { (v.x - lo.x) / size, (v.y - lo.y) / size, (v.z - lo.z) / size };
				}
				Vec n = Cross(Sub(p[1], p[0]), Sub(p[2], p[0]));
				const float area = std::sqrt(Dot(n, n));
				if (!(area > 1e-12f))
					continue;
				n = { n.x / area, n.y / area, n.z / area };

				uint faces;
				if (hasNormals) {
					Vec vertexNormal;
					for (int k = 0; k < 3; ++k) {
						const uint8_t* packed = vertices + static_cast<size_t>(index[k]) * stride + normalOffset;
						for (int c = 0; c < 3; ++c)
							vertexNormal[c] += packed[c] / 127.5f - 1.0f;
					}
					faces = FaceBits(Dot(n, vertexNormal) < 0.0f ? Vec{ -n.x, -n.y, -n.z } : n);
				} else {
					faces = FaceBits(n) | FaceBits({ -n.x, -n.y, -n.z });
				}
				uint colour[3] = { 255, 255, 255 };
				uint uv = 0;
				if (hasUVs) {
					float u = 0.0f, v = 0.0f;
					for (int k = 0; k < 3; ++k) {
						uint16_t packed[2];
						std::memcpy(packed, vertices + static_cast<size_t>(index[k]) * stride + uvOffset, sizeof(packed));
						u += HalfToFloat(packed[0]) / 3.0f;
						v += HalfToFloat(packed[1]) / 3.0f;
					}
					uv = PackUV(u, v);
				} else if (hasColors) {
					for (int c = 0; c < 3; ++c) {
						uint sum = 0;
						for (int k = 0; k < 3; ++k)
							sum += vertices[static_cast<size_t>(index[k]) * stride + colorOffset + c];
						colour[c] = sum / 3;
					}
				}
				touched.clear();
				Raster(p, n, dims, [&](int x, int y, int z, bool a_inside, int a_column) {
					const uint key = static_cast<uint>(x) | (static_cast<uint>(y) << 10) | (static_cast<uint>(z) << 20);
					touched.push_back({ key, a_inside, a_column });
					auto& cell = cells[key];
					cell.faces |= faces;
					cell.r += colour[0];
					cell.g += colour[1];
					cell.b += colour[2];
					++cell.count;
					if (area > cell.area) {
						cell.area = area;
						cell.uv = uv;
					}
				});
				const float projected = 0.5f * area * std::max({ std::abs(n.x), std::abs(n.y), std::abs(n.z) });
				float insideColumns = 0.0f;
				size_t edgeCells = 0;
				for (const auto& touch : touched) {
					if (touch.inside)
						insideColumns += 1.0f / static_cast<float>(touch.column);
					else
						++edgeCells;
				}
				const float edgeShare = edgeCells ? std::max(projected - insideColumns, 0.0f) / static_cast<float>(edgeCells) : 0.0f;
				for (const auto& touch : touched)
					cells[touch.key].share += touch.inside ? 1.0f / static_cast<float>(touch.column) : edgeShare;
			}
			auto& entries = o_built.entries[level];
			entries.reserve(cells.size());
			for (const auto& [key, cell] : cells) {
				const uint opacity = VoxelModels::OpacityStep(cell.share);
				if (a_uv) {
					entries.push_back({ key, cell.faces | opacity | (cell.uv << 8) });
					continue;
				}
				const uint r = cell.r / cell.count;
				const uint g = cell.g / cell.count;
				const uint b = cell.b / cell.count;
				entries.push_back({ key, cell.faces | opacity | (r << 8) | (g << 16) | (b << 24) });
			}
		}
		o_built.ok = true;
	}
}

void VoxelModels::SetupResources()
{
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = kPoolEntries * sizeof(Entry);
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
	desc.StructureByteStride = sizeof(Entry);
	pool = eastl::make_unique<Buffer>(desc, nullptr, "RadianceCascades::VoxelModelPool");
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = DXGI_FORMAT_UNKNOWN;
	srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	srvDesc.Buffer.NumElements = kPoolEntries;
	pool->CreateSRV(srvDesc);
	Reset();
}

void VoxelModels::Reset()
{
	if (shared) {
		std::deque<Shared::Job> queue;
		std::deque<Shared::Done> done;
		{
			std::scoped_lock lock(shared->mutex);
			queue.swap(shared->queue);
			done.swap(shared->done);
		}
	}
	models.clear();
	bySerial.clear();
	freeRanges.clear();
	freeRanges.emplace(0u, kPoolEntries);
	pending = 0;
	used = 0;
}

void VoxelModels::EnsureWorker()
{
	if (shared)
		return;
	shared = std::make_shared<Shared>();
	std::thread([state = shared] {
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
		for (;;) {
			Shared::Job job;
			{
				std::unique_lock lock(state->mutex);
				state->wake.wait(lock, [&] { return !state->queue.empty(); });
				job = std::move(state->queue.front());
				state->queue.pop_front();
			}
			Shared::Done done;
			done.built.serial = job.serial;
			Build(job.data.get(), job.vertexCount, job.triangleCount, job.firstLevel, job.uv, done.built);
			done.data = std::move(job.data);
			std::scoped_lock lock(state->mutex);
			state->done.push_back(std::move(done));
		}
	}).detach();
}

const VoxelModels::Model* VoxelModels::Request(RE::BSTriShape& a_shape, uint a_firstLevel, bool a_uv)
{
	const void* key = a_shape.GetGeometryRuntimeData().rendererData;
	if (!key || !pool)
		return nullptr;
	auto [it, inserted] = models.try_emplace(key);
	Record& record = it->second;
	record.used = true;
	if (inserted) {
		record.serial = nextSerial++;
		record.owner = RE::NiPointer<RE::BSTriShape>(&a_shape);
		record.data = TriShapeRef(a_shape.GetGeometryRuntimeData().rendererData);
		bySerial.emplace(record.serial, key);
		++pending;
		EnsureWorker();
		{
			std::scoped_lock lock(shared->mutex);
			const auto& counts = a_shape.GetTrishapeRuntimeData();
			shared->queue.push_back({ record.serial, record.data, counts.vertexCount, counts.triangleCount, a_firstLevel, a_uv });
		}
		shared->wake.notify_one();
	}
	return &record.model;
}

const VoxelModels::Model* VoxelModels::Submit(const void* a_key, const std::array<std::vector<Entry>, kLevels>& a_entries)
{
	if (!a_key || !pool)
		return nullptr;
	auto [it, inserted] = models.try_emplace(a_key);
	Record& record = it->second;
	if (!inserted) {
		for (auto& range : record.model.ranges)
			Free(range);
	}
	record.model = {};
	record.used = true;
	record.pinned = true;
	auto context = globals::d3d::context;
	for (uint level = 0; level < kLevels; ++level) {
		const auto& entries = a_entries[level];
		if (entries.empty())
			continue;
		auto& range = record.model.ranges[level];
		if (!Allocate(static_cast<uint>(entries.size()), range.offset)) {
			for (auto& allocated : record.model.ranges) {
				Free(allocated);
				allocated = {};
			}
			record.model.failed = true;
			return &record.model;
		}
		range.count = static_cast<uint>(entries.size());
		const D3D11_BOX box{ range.offset * static_cast<uint>(sizeof(Entry)), 0, 0, (range.offset + range.count) * static_cast<uint>(sizeof(Entry)), 1, 1 };
		context->UpdateSubresource(pool->resource.get(), 0, &box, entries.data(), 0, 0);
	}
	record.model.ready = true;
	return &record.model;
}

void VoxelModels::Remove(const void* a_key)
{
	const auto it = models.find(a_key);
	if (it == models.end())
		return;
	Release(it->second);
	models.erase(it);
}

void VoxelModels::Integrate(std::unordered_set<const void*>& o_changed)
{
	if (!shared)
		return;
	std::vector<Shared::Done> finished;
	{
		std::scoped_lock lock(shared->mutex);
		size_t budget = kUploadBudget;
		while (!shared->done.empty()) {
			size_t size = 0;
			for (const auto& entries : shared->done.front().built.entries)
				size += entries.size();
			if (!finished.empty() && size > budget)
				break;
			budget -= std::min(budget, size);
			finished.push_back(std::move(shared->done.front()));
			shared->done.pop_front();
		}
	}

	auto context = globals::d3d::context;
	for (auto& done : finished) {
		const auto known = bySerial.find(done.built.serial);
		if (known == bySerial.end())
			continue;
		const void* key = known->second;
		Record& record = models.at(key);
		Model& model = record.model;
		--pending;
		o_changed.insert(key);
		model.failed = !done.built.ok;
		for (uint level = 0; level < kLevels && !model.failed; ++level) {
			const auto& entries = done.built.entries[level];
			model.ranges[level].count = static_cast<uint>(entries.size());
			if (entries.empty())
				continue;
			if (!Allocate(model.ranges[level].count, model.ranges[level].offset)) {
				model.ranges[level].count = 0;
				model.failed = true;
				break;
			}
			const D3D11_BOX box{ model.ranges[level].offset * static_cast<uint>(sizeof(Entry)), 0, 0, (model.ranges[level].offset + model.ranges[level].count) * static_cast<uint>(sizeof(Entry)), 1, 1 };
			context->UpdateSubresource(pool->resource.get(), 0, &box, entries.data(), 0, 0);
		}
		if (model.failed) {
			for (auto& range : model.ranges) {
				Free(range);
				range = {};
			}
			continue;
		}
		model.origin = done.built.origin;
		model.ready = true;
	}
}

void VoxelModels::Prune()
{
	for (auto it = models.begin(); it != models.end();) {
		if (it->second.used || it->second.pinned) {
			it->second.used = false;
			++it;
			continue;
		}
		Release(it->second);
		it = models.erase(it);
	}
}

void VoxelModels::Release(Record& a_record)
{
	if (!a_record.model.ready && !a_record.model.failed)
		--pending;
	for (auto& range : a_record.model.ranges)
		Free(range);
	bySerial.erase(a_record.serial);
}

bool VoxelModels::Allocate(uint a_count, uint& o_offset)
{
	for (auto it = freeRanges.begin(); it != freeRanges.end(); ++it) {
		if (it->second < a_count)
			continue;
		o_offset = it->first;
		const uint remaining = it->second - a_count;
		freeRanges.erase(it);
		if (remaining)
			freeRanges.emplace(o_offset + a_count, remaining);
		used += a_count;
		return true;
	}
	return false;
}

void VoxelModels::Free(const Range& a_range)
{
	if (a_range.count == 0)
		return;
	used -= a_range.count;
	uint offset = a_range.offset;
	uint count = a_range.count;
	auto next = freeRanges.lower_bound(offset);
	if (next != freeRanges.end() && offset + count == next->first) {
		count += next->second;
		next = freeRanges.erase(next);
	}
	if (next != freeRanges.begin()) {
		auto previous = std::prev(next);
		if (previous->first + previous->second == offset) {
			previous->second += count;
			return;
		}
	}
	freeRanges.emplace(offset, count);
}
