// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/BufferUploads.h"

#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/RunGate.h"

#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>

#include <cstring>
#include <utility>

namespace RenderGraph
{
	struct BufferUploads::Batch
	{
		Staging staging;
		std::vector<Copy> copies;
	};

	struct BufferUploads::Slots
	{
		RunSlots<Batch> runs;
	};

	namespace
	{
		using Runs = std::shared_ptr<const RunSlots<BufferUploads::Batch>>;

		struct Target
		{
			std::shared_ptr<org::Resource> plain;
			std::shared_ptr<org::VersionedBuffer> slot;
		};

		struct Bindings
		{
			std::vector<org::ResourceBindingToken> targets;
		};

		struct Frame
		{
			Runs runs;
		};

		class UploadPass final : public org::TypedRenderGraphPass<UploadPass, Frame, Bindings>
		{
		public:
			UploadPass(std::vector<Target> a_targets, Runs a_runs) :
				targets(std::move(a_targets)), runs(std::move(a_runs)) {}

			Bindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				Bindings bindings;
				for (const auto& target : targets)
					bindings.targets.push_back(target.slot ? a_builder.CopyDestination(org::ResourceResolverAndRange(*target.slot)) : a_builder.CopyDestination(target.plain));
				return bindings;
			}

			// The slot is read when the run records, so the recording depends on nothing else.
			void Revision(std::vector<std::uint64_t>&) const {}

			Frame Prepare(const Bindings&, const org::PassPrepareContext&) const { return { runs }; }

			static constexpr bool kRecordOnWorker = true;

			static bool SkipsAtExecution(const Bindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				return !a_frame.runs || !a_frame.runs->Holds(a_recording.Run());
			}

			static void Record(const Bindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto batch = a_frame.runs ? a_frame.runs->Take(a_recording.Run()) : nullptr;
				if (!batch)
					return;
				a_recording.Retain(batch);
				const auto source = batch->staging->buffer->GetAPIResource().GetHandle();
				for (const auto& copy : batch->copies)
					a_recording.Commands().CopyBufferRegion(a_recording.Resolve(a_bindings.targets[copy.target]).GetHandle(), copy.to, source, batch->staging->offset + copy.from, copy.bytes);
			}

		private:
			std::vector<Target> targets;
			Runs runs;
		};
	}

	std::shared_ptr<BufferUploads> BufferUploads::Create(std::string a_area, std::vector<const GraphResources::Resource*> a_targets)
	{
		std::shared_ptr<BufferUploads> uploads(new BufferUploads);
		uploads->area = std::move(a_area);
		uploads->targets = std::move(a_targets);
		uploads->slots = std::make_shared<const Slots>();
		return uploads;
	}

	BufferUploads::~BufferUploads() = default;

	std::byte* BufferUploads::Append(std::uint32_t a_target, std::uint64_t a_offset, std::uint64_t a_bytes)
	{
		const std::uint64_t from = data.size();
		if (!copies.empty() && copies.back().target == a_target && copies.back().to + copies.back().bytes == a_offset)
			copies.back().bytes += a_bytes;
		else
			copies.push_back({ a_target, a_offset, from, a_bytes });
		data.resize(from + a_bytes);
		return data.data() + from;
	}

	void BufferUploads::Write(std::uint32_t a_target, std::uint64_t a_offset, const void* a_data, std::uint64_t a_bytes)
	{
		if (a_bytes)
			std::memcpy(Append(a_target, a_offset, a_bytes), a_data, a_bytes);
	}

	void BufferUploads::Zero(std::uint32_t a_target, std::uint64_t a_offset, std::uint64_t a_bytes)
	{
		if (a_bytes)
			Append(a_target, a_offset, a_bytes);
	}

	FrameAnchors::PassDesc BufferUploads::Pass(std::string a_name, FrameAnchors::Anchor a_anchor, std::int32_t a_order) const
	{
		std::vector<Target> list;
		for (const auto* target : targets)
			list.push_back({ target->BufferVersions() ? nullptr : target->Graph(), target->BufferVersions() });
		const Runs runs(slots, &slots->runs);
		return { .name = std::move(a_name),
			.anchor = a_anchor,
			.order = a_order,
			.kind = FrameAnchors::PassKind::Copy,
			.make = [list = std::move(list), runs]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<UploadPass>(list, runs); },
			.atExecution = true };
	}

	void BufferUploads::Forget()
	{
		copies.clear();
		data.clear();
		waiting = false;
	}

	void BufferUploads::Commit()
	{
		if (copies.empty())
			return;
		auto batch = std::make_shared<Batch>();
		batch->staging = AcquireStaging(area, data.size());
		std::memcpy(batch->staging->mapped, data.data(), data.size());
		batch->copies = std::exchange(copies, {});
		data.clear();
		slots->runs.Store(RunGate::Current(), std::move(batch));
		waiting = true;
	}
}
