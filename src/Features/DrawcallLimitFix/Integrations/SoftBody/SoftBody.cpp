#include "Features/DrawcallLimitFix/Integrations/SoftBody/SoftBody.h"

#include "Features/SoftBody.h"
#include "Features/SoftBodyProviders.h"
#include "Globals.h"
#include "SceneRenderer/EngineAccess/Capture/FinerSkins.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "SceneRenderer/Extensions/ShadingFields.h"
#include "SceneRenderer/Extensions/VertexOffsets.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "Snapshot/FrameCamera.h"
#include "Utils/BufferRangeAllocator.h"
#include "Utils/Game.h"
#include "Utils/Zones.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

namespace DCLF::Integrations::SoftBody
{
	namespace
	{
		using FrameShape = ::SoftBody::FrameShape;

		constexpr std::uint32_t kShapeRows = 1024;    // row 0 deforms nothing
		constexpr std::uint32_t kMaxRows = 1u << 22;  // 128 MB of records
		constexpr std::uint32_t kWordsPerRow = 8;     // contacts or surfaces, one word each

		// SoftBody.hlsli's shape flags.
		constexpr std::uint32_t kHasVertices = 1 << 0;
		constexpr std::uint32_t kHasContacts = 1 << 1;
		constexpr std::uint32_t kSettled = 1 << 2;
		constexpr std::uint32_t kSettling = 1 << 3;
		constexpr std::uint32_t kHasSurfaces = 1 << 4;

		static_assert(sizeof(CSVertexDeformationVertex) == sizeof(Row));

		/** @brief A published geometry's row, held while it is published. */
		struct Owner
		{
			std::uint32_t row = 0;
			std::uint64_t capture = 0;
			std::uint64_t serial = 0;
			const void* skeleton = nullptr;
		};

		/** @brief A drawn skinned object. The pointers are only compared, apart from the geometry, which the newest publication holds. */
		struct SkinnedSlot
		{
			const void* vertexBuffer = nullptr;
			const void* skeleton = nullptr;
			std::uint32_t row = 0;
			std::uint64_t serial = 0;
		};

		struct RowInput
		{
			struct Shape
			{
				std::uint32_t row = 0;
				FrameShape shape;
			};
			std::vector<Shape> shapes;
			float curveStrength = 0.0f;
		};

		// Render thread.
		struct CaptureState
		{
			std::uint64_t captures = 0;
			bool tracking = false;
			Api::FreeRows freeRows;
			std::uint32_t nextRow = 1;
			ankerl::unordered_dense::map<const void*, Owner> owners;
			ankerl::unordered_dense::map<std::uint32_t, SkinnedSlot> slots;
			std::shared_ptr<const RowInput> input = std::make_shared<const RowInput>();
		};
		CaptureState& State()
		{
			static CaptureState state;
			return state;
		}

		Api::FrameRowSetId rowSet;  // install
		std::atomic<std::uint32_t> rowCount{ 1 };

		void Put(const Api::ShadingFieldCapture& a_capture, std::uint32_t a_slot, std::uint32_t a_row)
		{
			const float value = std::bit_cast<float>(a_row);
			a_capture.Put(a_slot, { &value, 1 });
		}

		void ReadSkin(const RE::BSGeometry& a_geometry, SkinnedSlot& a_slot)
		{
			const auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get();
			const auto* partition = skin ? skin->skinPartition.get() : nullptr;
			a_slot.skeleton = skin ? skin->rootParent : nullptr;
			a_slot.vertexBuffer = partition && partition->numPartitions && partition->partitions[0].buffData ? partition->partitions[0].buffData->vertexBuffer : nullptr;
		}

		void Track(CaptureState& a_state, const Api::ShadingFieldCapture& a_capture, std::uint32_t a_slot)
		{
			const auto* geometry = a_slot < a_capture.objectGeometry.size() ? a_capture.objectGeometry[a_slot] : nullptr;
			const auto known = a_state.slots.find(a_slot);
			const std::uint32_t previous = known != a_state.slots.end() ? known->second.row : 0;
			if (previous)
				Put(a_capture, a_slot, 0);
			if (!geometry || !geometry->GetGeometryRuntimeData().skinInstance) {
				if (known != a_state.slots.end())
					a_state.slots.erase(known);
				return;
			}
			SkinnedSlot slot;
			ReadSkin(*geometry, slot);
			a_state.slots.insert_or_assign(a_slot, slot);
		}

		/** @brief Gives every published geometry a row, and lets go of the rows of those no longer published. */
		void AssignRows(CaptureState& a_state, const std::vector<FrameShape>& a_shapes)
		{
			auto input = std::make_shared<RowInput>();
			input->shapes.reserve(a_shapes.size());
			input->curveStrength = globals::features::softBody.CurveStrength();
			for (const auto& shape : a_shapes) {
				auto& owner = a_state.owners[shape.shape->geometry];
				if (!owner.row) {
					if (const auto row = a_state.freeRows.Take())
						owner.row = *row;
					else if (a_state.nextRow < kShapeRows)
						owner.row = a_state.nextRow++;
				}
				owner.capture = a_state.captures;
				owner.serial = shape.publication->serial;
				owner.skeleton = nullptr;
				if (owner.row)
					input->shapes.push_back({ owner.row, shape });
			}
			a_state.input = std::move(input);
		}

		void ReleaseRows(CaptureState& a_state)
		{
			for (auto it = a_state.owners.begin(); it != a_state.owners.end();) {
				if (it->second.capture == a_state.captures) {
					++it;
					continue;
				}
				if (it->second.row)
					a_state.freeRows.Release(it->second.row);
				it = a_state.owners.erase(it);
			}
		}

		/** @brief Asks for smaller triangles for the drawn shapes with a curve, and for their layers. */
		void WantCurves(const CaptureState& a_state, const Api::ShadingFieldCapture& a_capture, const std::vector<FrameShape>& a_shapes)
		{
			namespace Finer = ::SceneRenderer::FinerSkins;
			const auto& feature = globals::features::softBody;
			const auto eye = Snapshot::FrameCamera::DrawnEye();
			const Matrix projection = Snapshot::FrameCamera::Main().GetCameraProj().Transpose();
			const float pixels = std::abs(projection(1, 1)) * 0.5f * Util::RenderSize().y / feature.CurvePixels();
			std::vector<Finer::Wanted> wanted;
			for (const auto& frame : a_shapes) {
				const auto& surfaces = frame.shape->surfaces;
				const auto& owner = a_state.owners.find(frame.shape->geometry)->second;
				if (!surfaces || !surfaces->curves || !owner.row || !owner.skeleton)
					continue;
				Finer::Wanted item{ .weights = surfaces->curves };
				for (const auto& [slot, skinned] : a_state.slots) {
					if (skinned.row != owner.row)
						continue;
					RE::NiPointer<RE::BSGeometry> geometry(const_cast<RE::BSGeometry*>(a_capture.objectGeometry[slot]));
					if (geometry.get() == frame.shape->geometry)
						item.geometries.insert(item.geometries.begin(), std::move(geometry));
					else
						item.geometries.push_back(std::move(geometry));
				}
				if (item.geometries.empty() || item.geometries.front().get() != frame.shape->geometry)
					continue;
				const auto& bound = item.geometries.front()->worldBound;
				const float distance = std::max(bound.center.GetDistance(eye) - bound.radius, 1.0f);
				if (feature.CurveStrength() > 0.0f && std::isfinite(distance))
					item.pieces = pixels * item.geometries.front()->world.scale / distance;
				wanted.push_back(std::move(item));
			}
			if (!wanted.empty())
				Finer::Want(std::move(wanted));
		}

		void Capture(Api::ShadingFieldCapture& a_capture)
		{
			DCLF_ZONE("CS.DCLF.SoftBody");
			auto& state = State();
			auto& feature = globals::features::softBody;
			state.freeRows.Begin(a_capture);
			++state.captures;
			const auto shapes = feature.SampleFrame();
			if (shapes.empty() && state.owners.empty()) {
				state.tracking = false;
				state.slots.clear();
				return;
			}

			AssignRows(state, shapes);
			if (!std::exchange(state.tracking, true)) {
				for (std::uint32_t slot = 0; slot < a_capture.objectGeometry.size(); ++slot)
					Track(state, a_capture, slot);
			} else {
				for (const auto slot : a_capture.changedObjects)
					Track(state, a_capture, slot);
				for (const auto slot : a_capture.freedObjects)
					Track(state, a_capture, slot);
			}

			struct Source
			{
				const void* vertexBuffer;
				const void* skeleton;
				std::uint32_t row;
				std::uint64_t serial;
			};
			std::vector<Source> sources;
			const auto ownerOf = [&](std::uint32_t a_slot) -> Owner* {
				const auto it = a_slot < a_capture.objectGeometry.size() ? state.owners.find(a_capture.objectGeometry[a_slot]) : state.owners.end();
				return it != state.owners.end() && it->second.capture == state.captures ? &it->second : nullptr;
			};
			for (auto& [slot, skinned] : state.slots) {
				auto* owner = ownerOf(slot);
				if (!owner)
					continue;
				ReadSkin(*a_capture.objectGeometry[slot], skinned);
				owner->skeleton = skinned.skeleton;
			}
			for (const auto& shape : shapes) {
				const auto& owner = state.owners.find(shape.shape->geometry)->second;
				if (owner.row && owner.skeleton && shape.shape->vertexBuffer)
					sources.push_back({ shape.shape->vertexBuffer, owner.skeleton, owner.row, owner.serial });
			}

			std::uint32_t layers = 0;
			for (auto& [slot, skinned] : state.slots) {
				std::uint32_t row = 0;
				std::uint64_t serial = 0;
				if (const auto* owner = ownerOf(slot)) {
					row = owner->row;
					serial = owner->serial;
				} else if (skinned.vertexBuffer) {
					const auto source = std::ranges::find_if(sources, [&](const Source& a_source) { return a_source.vertexBuffer == skinned.vertexBuffer && a_source.skeleton == skinned.skeleton; });
					if (source != sources.end()) {
						row = source->row;
						serial = source->serial;
						++layers;
					}
				}
				if (row != skinned.row)
					Put(a_capture, slot, row);
				skinned.row = row;
				skinned.serial = serial;
			}
			const auto drawn = std::ranges::count_if(state.owners, [](const auto& a_item) { return a_item.second.skeleton != nullptr; });
			feature.NoteDrawn(static_cast<std::uint32_t>(drawn), layers);
			WantCurves(state, a_capture, shapes);
			ReleaseRows(state);
		}

		Api::FrameValueInput Kick(const Api::FrameRowSetKick&)
		{
			return { State().input };
		}

		struct Range
		{
			std::uint32_t first = 0;
			std::uint32_t count = 0;  // 0 for none
		};

		/** @brief What a shape's row holds, and the records it names. */
		struct ShapeState
		{
			std::uint64_t provider = 0;
			std::uint64_t serial = 0;
			const void* geometry = nullptr;
			std::uint32_t generation = 0;
			std::uint32_t vertexCount = 0;
			std::uint64_t seen = 0;
			Range vertices, contacts, surfaces;
			std::shared_ptr<const SoftBodyProviders::Surfaces> written;  // what surfaces holds
			bool settling = false;
		};

		// The producers run one at a time in frame order.
		struct ProducerState
		{
			KeptWholeArray<Row> rows;
			Util::BufferRangeAllocator records;  // offsets from kShapeRows
			std::vector<ShapeState> shapes = std::vector<ShapeState>(kShapeRows);
			std::vector<std::uint32_t> live;
			std::uint64_t samples = 0;
		};
		ProducerState produced;

		void Free(ProducerState& a_state, Range& a_range)
		{
			if (a_range.count)
				a_state.records.Free(a_range.first - kShapeRows, a_range.count);
			a_range = {};
		}

		bool Allocate(ProducerState& a_state, Range& a_range, std::uint32_t a_count)
		{
			if (a_range.count == a_count)
				return true;
			Free(a_state, a_range);
			auto offset = a_state.records.Allocate(a_count);
			if (offset == UINT32_MAX) {
				const std::uint64_t capacity = a_state.records.Capacity();
				const std::uint64_t grown = std::max<std::uint64_t>(capacity + capacity / 2, capacity + a_count);
				if (grown > kMaxRows)
					return false;
				a_state.rows.Mutable().resize(kShapeRows + static_cast<std::size_t>(grown));
				a_state.records.Grow(static_cast<std::uint32_t>(grown));
				offset = a_state.records.Allocate(a_count);
			}
			a_range = { offset + kShapeRows, a_count };
			return true;
		}

		void WriteVertices(ProducerState& a_state, const Range& a_range, const SoftBodyProviders::VertexRecords& a_records)
		{
			std::memcpy(a_state.rows.Mutable().data() + a_range.first, a_records.data(), a_records.size() * sizeof(Row));
			a_state.rows.MarkRange(a_range.first, a_range.count);
		}

		void WriteContacts(ProducerState& a_state, const Range& a_range, const SoftBodyProviders::ContactRecords& a_records)
		{
			auto* rows = a_state.rows.Mutable().data() + a_range.first;
			for (std::size_t i = 0; i < a_records.size(); ++i) {
				std::uint32_t word = 0;
				std::memcpy(&word, &a_records[i], sizeof(a_records[i]));
				rows[i / kWordsPerRow].words[i % kWordsPerRow] = word;
			}
			a_state.rows.MarkRange(a_range.first, a_range.count);
		}

		void WriteSurfaces(ProducerState& a_state, ShapeState& a_shape, const std::shared_ptr<const SoftBodyProviders::Surfaces>& a_surfaces)
		{
			if (a_shape.written == a_surfaces)
				return;
			a_shape.written = nullptr;
			if (!a_surfaces || !Allocate(a_state, a_shape.surfaces, (a_shape.vertexCount + kWordsPerRow - 1) / kWordsPerRow)) {
				Free(a_state, a_shape.surfaces);
				return;
			}
			std::memcpy(a_state.rows.Mutable().data() + a_shape.surfaces.first, a_surfaces->records.data(), a_surfaces->records.size() * sizeof(CSVertexDeformationSurface));
			a_state.rows.MarkRange(a_shape.surfaces.first, a_shape.surfaces.count);
			a_shape.written = a_surfaces;
		}

		void Clear(ProducerState& a_state, ShapeState& a_shape)
		{
			Free(a_state, a_shape.vertices);
			Free(a_state, a_shape.contacts);
			Free(a_state, a_shape.surfaces);
			a_shape = {};
		}

		void WriteShape(ProducerState& a_state, std::uint32_t a_row, const FrameShape& a_frame, float a_curveStrength)
		{
			const auto& shape = *a_frame.shape;
			auto& state = a_state.shapes[a_row];
			const bool same = state.geometry == shape.geometry && state.provider == a_frame.publication->provider && state.generation == shape.generation && state.vertexCount == shape.vertexCount;
			if (!same) {
				Clear(a_state, state);
				state.geometry = shape.geometry;
				state.provider = a_frame.publication->provider;
				state.generation = shape.generation;
				state.vertexCount = shape.vertexCount;
			}
			state.seen = a_state.samples;

			const std::uint64_t serial = a_frame.publication->serial;
			const bool repeated = serial == state.serial;
			bool settled = repeated || !same;
			if (!repeated) {
				state.serial = serial;
				if (std::exchange(state.settling, false))
					Free(a_state, state.vertices);
				if (shape.vertices) {
					settled = settled || !state.vertices.count;
					if (Allocate(a_state, state.vertices, shape.vertexCount))
						WriteVertices(a_state, state.vertices, *shape.vertices);
				} else {
					state.settling = state.vertices.count != 0;
				}
				if (shape.contacts && Allocate(a_state, state.contacts, (shape.vertexCount + kWordsPerRow - 1) / kWordsPerRow))
					WriteContacts(a_state, state.contacts, *shape.contacts);
				else
					Free(a_state, state.contacts);
			} else if (std::exchange(state.settling, false)) {
				Free(a_state, state.vertices);
			}

			WriteSurfaces(a_state, state, shape.surfaces);

			std::uint32_t flags = (state.contacts.count ? kHasContacts : 0u) | (state.surfaces.count ? kHasSurfaces : 0u);
			if (state.settling)
				flags |= kSettling;
			else if (state.vertices.count)
				flags |= kHasVertices | (settled ? kSettled : 0u);
			(void)a_state.rows.Set(a_row, Row{ { shape.vertexCount, flags, state.vertices.first, state.contacts.first, state.surfaces.first, std::bit_cast<std::uint32_t>(a_curveStrength) } });
		}

		void Sample(Api::FrameRowSetProducer& a_producer)
		{
			auto& state = produced;
			a_producer.BeginBuild(state.rows);
			const auto* input = a_producer.Input<RowInput>();
			if (!input)
				return;
			const std::size_t wanted = input->shapes.empty() ? 1 : kShapeRows;
			if (const std::size_t first = state.rows.Size(); first < wanted) {
				state.rows.Mutable().resize(wanted);
				state.rows.MarkRange(first, wanted - first);
			}
			++state.samples;
			for (const auto& item : input->shapes)
				WriteShape(state, item.row, item.shape, input->curveStrength);
			std::erase_if(state.live, [&](std::uint32_t a_row) {
				if (state.shapes[a_row].seen == state.samples)
					return false;
				Clear(state, state.shapes[a_row]);
				(void)state.rows.Set(a_row, Row{});
				return true;
			});
			for (const auto& item : input->shapes)
				if (std::ranges::find(state.live, item.row) == state.live.end())
					state.live.push_back(item.row);
			rowCount.store(static_cast<std::uint32_t>(state.rows.Size()), std::memory_order_release);
		}

		void Send(Api::FrameRowSetProducer& a_producer)
		{
			a_producer.Send(produced.rows);
		}

		void Select(Api::FrameBindingSelect& a_select)
		{
			if (a_select.renderThread)
				a_select.index = FrameValues::Get().RowSetIndex(rowSet);
		}

		Extensions::VertexOffsets Offsets(std::uint32_t a_slot)
		{
			const auto& state = State();
			const auto slot = state.slots.find(a_slot);
			if (slot == state.slots.end() || !slot->second.row)
				return {};
			return { FrameValues::Get().RowSetIndex(rowSet), (slot->second.serial * kShapeRows + slot->second.row) ^ std::uint64_t(std::bit_cast<std::uint32_t>(state.input->curveStrength)) << 32 };
		}

		void Install(Api::InstallContext& a_context)
		{
			Extensions::SetVertexOffsetSource(&Offsets);
			rowSet = a_context.RegisterFrameRowSet({ .name = "soft body", .stride = sizeof(Row), .kick = &Kick, .sample = &Sample, .send = &Send, .require = [](const Api::FrameRowSetRequirements& a_requirements) -> std::uint64_t { return a_requirements.posted; }, .postRows = [] { return rowCount.load(std::memory_order_acquire); } });
			a_context.RegisterFrameBinding({ .name = "soft body SRV", .textureRegister = kRowsRegister, .select = &Select, .vertex = true });
			a_context.RegisterShadingField({ .name = "soft body", .field = Api::ShadingRowField::SoftBody, .capture = &Capture, .rowsOf = rowSet });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "soft body", .install = &Install, .status = [] { return FeatureStatus(globals::features::softBody); } };
	}
}
