// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/TextureUploads.h"

#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/RunGate.h"

#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <utility>

namespace RenderGraph
{
	struct TextureUploads::Batch
	{
		struct Copy
		{
			Region region;
			std::uint32_t rowPitch = 0;
			std::uint64_t offset = 0;
		};
		Staging staging;
		std::vector<Copy> copies;
	};

	struct TextureUploads::Slots
	{
		RunSlots<Batch> runs;
	};

	namespace
	{
		constexpr std::uint64_t kRowAlign = 256;
		constexpr std::uint64_t kOffsetAlign = 512;

		constexpr std::uint64_t Align(std::uint64_t a_value, std::uint64_t a_alignment) { return (a_value + a_alignment - 1) / a_alignment * a_alignment; }

		struct Bindings
		{
			std::vector<org::ResourceBindingToken> targets;
		};

		struct Frame
		{
			std::shared_ptr<const RunSlots<TextureUploads::Batch>> runs;
		};

		class UploadPass final : public org::TypedRenderGraphPass<UploadPass, Frame, Bindings>
		{
		public:
			UploadPass(std::vector<std::shared_ptr<org::Resource>> a_targets, std::shared_ptr<const RunSlots<TextureUploads::Batch>> a_runs) :
				targets(std::move(a_targets)), runs(std::move(a_runs)) {}

			Bindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				Bindings bindings;
				for (const auto& target : targets)
					bindings.targets.push_back(a_builder.CopyDestination(target));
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
				auto& commands = a_recording.Commands();
				for (const auto& copy : batch->copies) {
					rhi::BufferTextureCopyFootprint footprint{};
					footprint.texture = a_recording.Resolve(a_bindings.targets[copy.region.target]).GetHandle();
					footprint.buffer = batch->staging->buffer->GetAPIResource().GetHandle();
					footprint.mip = copy.region.mip;
					footprint.arraySlice = copy.region.slice;
					footprint.x = copy.region.x;
					footprint.y = copy.region.y;
					footprint.footprint = { batch->staging->offset + copy.offset, copy.rowPitch, copy.region.width, copy.region.height, 1 };
					commands.CopyBufferToTexture(footprint);
				}
			}

		private:
			std::vector<std::shared_ptr<org::Resource>> targets;
			std::shared_ptr<const RunSlots<TextureUploads::Batch>> runs;
		};
	}

	std::shared_ptr<TextureUploads> TextureUploads::Create(std::string a_area, std::vector<std::shared_ptr<org::Resource>> a_targets)
	{
		std::shared_ptr<TextureUploads> uploads(new TextureUploads);
		uploads->area = std::move(a_area);
		uploads->targets = std::move(a_targets);
		uploads->slots = std::make_shared<const Slots>();
		return uploads;
	}

	TextureUploads::~TextureUploads() = default;

	std::uint64_t TextureUploads::Queue(const Region& a_region, const void* a_texels, std::uint32_t a_rowPitch, std::uint32_t a_texelBytes)
	{
		Write write{ .region = a_region, .rowBytes = a_region.width * a_texelBytes };
		write.texels.resize(static_cast<std::size_t>(write.rowBytes) * a_region.height);
		for (std::uint32_t y = 0; y < a_region.height; ++y)
			std::memcpy(write.texels.data() + static_cast<std::size_t>(write.rowBytes) * y, static_cast<const std::byte*>(a_texels) + static_cast<std::size_t>(a_rowPitch) * y, write.rowBytes);
		const std::scoped_lock guard(lock);
		write.number = ++queued;
		pending.push_back(std::move(write));
		return queued;
	}

	bool TextureUploads::Done(std::uint64_t a_number) const
	{
		const std::scoped_lock guard(lock);
		return submitted >= a_number;
	}

	bool TextureUploads::Pending() const
	{
		const std::scoped_lock guard(lock);
		return !pending.empty() || !staged.empty();
	}

	FrameAnchors::PassDesc TextureUploads::Pass(std::string a_name, FrameAnchors::Anchor a_anchor, std::int32_t a_order) const
	{
		const std::shared_ptr<const RunSlots<Batch>> runs(slots, &slots->runs);
		return { .name = std::move(a_name),
			.anchor = a_anchor,
			.order = a_order,
			.kind = FrameAnchors::PassKind::Copy,
			.make = [copied = targets, runs]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<UploadPass>(copied, runs); },
			.atExecution = true };
	}

	void TextureUploads::Commit()
	{
		const std::scoped_lock guard(lock);
		if (!staged.empty()) {
			staged.insert(staged.end(), std::make_move_iterator(pending.begin()), std::make_move_iterator(pending.end()));
			pending = std::exchange(staged, {});
		}
		if (pending.empty())
			return;
		auto batch = std::make_shared<Batch>();
		std::uint64_t total = 0;
		std::size_t count = 0;
		for (const auto& write : pending) {
			const auto rowPitch = Align(write.rowBytes, kRowAlign);
			const auto offset = Align(total, kOffsetAlign);
			const auto end = offset + rowPitch * write.region.height;
			if (count && end > kBytesPerRun)
				break;
			batch->copies.push_back({ write.region, static_cast<std::uint32_t>(rowPitch), offset });
			total = end;
			++count;
		}
		batch->staging = AcquireStaging(area, total);
		for (std::size_t i = 0; i < count; ++i) {
			const auto& write = pending[i];
			const auto& copy = batch->copies[i];
			for (std::uint32_t y = 0; y < write.region.height; ++y)
				std::memcpy(batch->staging->mapped + copy.offset + static_cast<std::size_t>(copy.rowPitch) * y, write.texels.data() + static_cast<std::size_t>(write.rowBytes) * y, write.rowBytes);
		}
		const auto last = pending.begin() + static_cast<std::ptrdiff_t>(count);
		staged.assign(std::make_move_iterator(pending.begin()), std::make_move_iterator(last));
		pending.erase(pending.begin(), last);
		slots->runs.Store(RunGate::Current(), std::move(batch));
	}

	void TextureUploads::Executed()
	{
		const std::scoped_lock guard(lock);
		if (!staged.empty())
			submitted = staged.back().number;
		staged.clear();
	}
}
