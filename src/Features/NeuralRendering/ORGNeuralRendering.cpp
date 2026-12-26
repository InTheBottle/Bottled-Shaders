// Interop and runtime plumbing derived in part from YtzyFvra/skyrim-community-shaders
// (feature/dlssnr-vr), GPL-3.0-or-later. Model-resolution scaling follows xenmods/DLSSNR-Cost-Scaler
// (MIT, see Shaders/NeuralRendering/DLSSNR-Cost-Scaler.MIT.LICENSE). Model scales above one, the
// network choice and the per-category control mask follow theosw/theosrenderpipeline (TRP, GPL-3.0).

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "ORGNeuralRendering.h"

#include "ModelScale.h"
#include "ModelWorker.h"
#include "Runtime.h"

#include "Deferred.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "Features/FinishedScene.h"
#include "Features/ReverseZ.h"
#include "Features/Upscaling.h"
#include "Features/Upscaling/ORGUpscaling.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/ExternalWork.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/Frame/PostChain.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "Snapshot/Publication.h"

#include <Render/LatchBlock.h>
#include <Render/PassBuilders.h>
#include <Render/Runtime/OpenRenderGraphSettings.h>
#include <Render/RunReadback.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/VersionedTexture.h>
#include <rhi_helpers.h>

#include <d3d12.h>

#include <atomic>
#include <bit>
#include <mutex>

namespace
{
	namespace Vars = RenderGraph::Frame::Vars;
	namespace Targets = RenderGraph::Engine::Targets;
	namespace NGX = NeuralRenderingNGX;
	using RenderGraph::AnchorPasses::Bind;
	using RenderGraph::Frame::Inputs;
	using Placement = NeuralRendering::Placement;
	using Extent = Vars::Extent2D;

	constexpr const char* kUpscaleClientId = "cs.neural-rendering";
	constexpr const char* kFinishedClientId = "cs.neural-rendering.finished";

	// Upscaling's evaluate is at 99, with DLSS's masks before it at 90 and its sharpening from 200 on.
	constexpr std::int32_t kBeforeEvaluateOrder = 40;
	constexpr std::int32_t kAfterEvaluateOrder = 110;
	// Night Eye and Camera FX start at 0.
	constexpr std::int32_t kFinishedOrder = -50;

	constexpr std::array<float, 12> kNeutral{ 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };

	// Must match NeuralTransferParams in NeuralRendering/TransferParams.hlsli.
	struct alignas(16) TransferParams
	{
		float jitterOffset[2]{};
		float colorStrength = 1.0f;
		float transferStrength = 1.0f;
		std::uint32_t activeSize[2]{};
		std::uint32_t workSize[2]{};
		std::uint32_t guideSize[2]{};
		std::uint32_t depthAwareResolve = 0;
		std::uint32_t staleAnswer = 0;
		std::uint32_t hueGuardMask = 0;
		float guideJitterOffset[2]{};
		std::uint32_t colorDomain = 0;
		std::array<float, 12> categoryColorStrengths = kNeutral;
		std::array<float, 12> categoryTransferStrengths = kNeutral;
		std::array<float, 12> categoryBroadLuminosity = kNeutral;
		std::array<float, 12> categoryDetailLuminosity = kNeutral;
		float displayParam[4]{};
		float displayCinematic[4]{ 1.0f, 0.0f, 1.0f, 1.0f };
		float displayTint[4]{ 1.0f, 1.0f, 1.0f, 0.0f };
		float displayExposure[4]{ 0.0f, 0.18f, 0.0f, 1.0f };
		float broadLuminosity = 1.0f;
		std::uint32_t debugCategoryView = 0;
		float maxRatio = 2.0f;
		std::uint32_t rawModelOutput = 0;
		float highlightWhite = 0.0f;
		float wipePosition = -1.0f;
		std::uint32_t proxyCurve = 0;
		std::uint32_t debugFlags = 0;
		float bandParams[4]{ 1.0f, 8.0f, 0.0f, 0.0f };
		float previousGuideJitter[4]{};
		std::array<float, 12> categoryLocalTone = kNeutral;
		std::array<float, 12> categoryLocalStructure = kNeutral;
		float controlMaskParams[4]{ 1.0f, 1.0f, 1.0f, -1.0f };
	};
	static_assert(sizeof(TransferParams) == 496);
	static_assert(NeuralRendering::kMaterialCategoryCount <= 12);

	constexpr std::uint32_t kParamsOffset = 0;
	constexpr std::uint32_t kStampOffset = 512;
	constexpr std::uint32_t kLatchBytes = kStampOffset + static_cast<std::uint32_t>(sizeof(org::RunReadback::Stamp));

	// kNeuralDebug* in ColorTransfer.hlsli.
	constexpr std::uint32_t kDebugFlagGuardClamp = 1u << 0;
	constexpr std::uint32_t kDebugFlagBroadBand = 1u << 1;
	constexpr std::uint32_t kDebugFlagDetailBand = 1u << 2;
	constexpr std::uint32_t kDebugFlagStats = 1u << 4;

	// DebugStats in DecodeColorCS.hlsl.
	constexpr std::uint32_t kStatClampedSamples = 0;
	constexpr std::uint32_t kStatSamples = 1;
	constexpr std::uint32_t kStatPeakBits = 2;
	constexpr std::uint32_t kStatCount = 4;

	// Largest 2D texture extent D3D12 allocates, which bounds an enlarged model raster.
	constexpr std::uint32_t kMaximumModelExtent = 16384;
	// Feature 18 is not created below this per-axis extent.
	constexpr std::uint32_t kMinimumModelExtent = 64;
	// A rebuild of the model raster drains the GPU, so a slider being dragged waits this long.
	constexpr std::uint32_t kModelRasterDebounceFrames = 12;
	constexpr float kNeuralRatioGuardDisabledValue = 1.0e6f;

	constexpr DXGI_FORMAT kModelFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
	constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_R32_FLOAT;
	// DLSSNR.ControlMask: intensity, local tone and local structure, then one.
	constexpr DXGI_FORMAT kControlMaskFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;

	enum Entry : std::uint32_t
	{
		kClearEntry,
		kPresenceEntry,
		kHoldColourEntry,
		kHoldDepthEntry,
		kHoldCategoriesEntry,
		kEncodeEntry,
		kDepthEntry,
		kMotionCopyEntry,
		kMotionComposeEntry,
		kMotionClearEntry,
		kMaskEntry,
		kToneEntry,
		kDecodeEntry,
		kGuidesEntry,
		kExposureEntry,
		kResidualEntry,
		kApplyEntry,
		kWriteEntry,
		kGateEntries
	};

	/** @brief What decides which textures and passes exist. Everything else is a run's constants and gates. */
	struct Config
	{
		bool on = false;
		Placement placement = Placement::kFinishedImage;
		float scaleX = 1.0f, scaleY = 1.0f;
		bool bands = false;
		bool mask = false;
		bool alternate = false;
		bool hold = false;
		bool operator==(const Config&) const = default;
	};

	std::uint32_t ScaledExtent(std::uint32_t a_active, float a_scale)
	{
		const float scale = std::clamp(a_scale, NeuralRenderingModelScale::kMinimum, NeuralRenderingModelScale::kMaximum);
		if (std::abs(scale - 1.0f) < 0.005f)
			return a_active;
		const auto scaled = static_cast<std::uint32_t>(std::lround(static_cast<double>(a_active) * scale)) & ~1u;
		return std::clamp(scaled, kMinimumModelExtent, kMaximumModelExtent);
	}

	bool OnDisplayRaster(Placement a_placement)
	{
		return a_placement == Placement::kAfterUpscaling || a_placement == Placement::kFinishedImage;
	}

	/** @brief The colour raster the model edits, for a revision's values. */
	template <class Values>
	Extent ColourExtent(const Values& a_values, const Config& a_config)
	{
		return OnDisplayRaster(a_config.placement) ? a_values.Get(Vars::DisplaySize()) : a_values.Get(Vars::RenderSize());
	}

	template <class Values>
	Extent ModelExtent(const Values& a_values, const Config& a_config)
	{
		const auto colour = ColourExtent(a_values, a_config);
		return { ScaledExtent(colour.width, a_config.scaleX), ScaledExtent(colour.height, a_config.scaleY) };
	}

	std::array<std::uint32_t, 2> Groups(Extent a_size, std::uint32_t a_texels = 8)
	{
		return { (a_size.width + a_texels - 1) / a_texels, (a_size.height + a_texels - 1) / a_texels };
	}

	struct ClientKey
	{
		Config config;
		Extent colour, guide, model, display;
		FrameAnchors::Texture target;                // the scene the edit is read from and written back to
		std::shared_ptr<const RasterProgram> write;  // Finished Image only
		bool operator==(const ClientKey&) const = default;
	};

	/** @brief What the passes that record NGX commands report. Any thread. */
	struct ModelStatus
	{
		std::mutex mutex;  // around every NGX call
		std::atomic<bool> failed{ false }, answered{ false }, residualReady{ false };

		bool Fail(const char* a_operation, std::uint32_t a_error)
		{
			failed.store(true, std::memory_order_release);
			answered.store(false, std::memory_order_release);
			const auto& runtime = NGX::Runtime::Instance();
			logger::error("[NeuralRendering] {} failed hr/ngx=0x{:08X} status={} detail={}", a_operation, a_error, NGX::ToString(runtime.Status()), runtime.Detail());
			return false;
		}
	};

	/** @brief One run's NGX commands. The first image is the one they write. */
	struct ModelWork
	{
		std::function<void(ID3D12GraphicsCommandList*, std::span<ID3D12Resource* const>)> record;
	};

	struct ModelRuns
	{
		RenderGraph::RunSlots<ModelWork> runs;
	};

	constexpr std::size_t kMaxImages = 5;

	/** @brief Around NGX's commands: a_images from the common state to what they read and write, or back. */
	void Transition(ID3D12GraphicsCommandList* a_list, std::span<ID3D12Resource* const> a_images, bool a_back)
	{
		std::array<D3D12_RESOURCE_BARRIER, kMaxImages> barriers{};
		for (std::size_t i = 0; i < a_images.size(); ++i) {
			const auto state = i == 0 ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barriers[i].Transition = { a_images[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a_back ? state : D3D12_RESOURCE_STATE_COMMON,
				a_back ? D3D12_RESOURCE_STATE_COMMON : state };
		}
		a_list->ResourceBarrier(static_cast<UINT>(a_images.size()), barriers.data());
	}

	struct ModelBindings
	{
		std::array<org::ResourceBindingToken, kMaxImages> images;
		std::uint32_t count = 0;
	};

	struct ModelFrame
	{
		std::shared_ptr<const ModelRuns> runs;
	};

	/** @brief D3D12 renderer: NGX's commands on the pass's own list. The images are in the common state around them. */
	class ModelPass final : public org::TypedRenderGraphPass<ModelPass, ModelFrame, ModelBindings>
	{
	public:
		ModelPass(std::shared_ptr<const ModelRuns> a_runs, std::vector<FrameAnchors::Texture> a_images) :
			runs(std::move(a_runs)), images(std::move(a_images)) {}

		ModelBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			ModelBindings bindings{};
			for (const auto& image : images)
				bindings.images[bindings.count++] = a_builder.LegacyInteropUse(image).Resource();
			a_builder.InternalTransition(org::ResourceResolverAndRange(*images.front().Slot()),
				org::ResourceState{ rhi::ResourceAccessType::Common, rhi::ResourceLayout::Common, rhi::ResourceSyncState::All });
			return bindings;
		}

		// Recorded at execution from the run's work, so nothing here prevents reuse.
		void Revision(std::vector<std::uint64_t>&) const {}

		ModelFrame Prepare(const ModelBindings&, const org::PassPrepareContext&) const { return { runs }; }

		static bool SkipsAtExecution(const ModelBindings&, const ModelFrame& a_frame, const org::PassRecordContext& a_recording)
		{
			return !a_frame.runs || !a_frame.runs->runs.Holds(a_recording.Run());
		}

		static void Record(const ModelBindings& a_bindings, const ModelFrame& a_frame, org::PassRecordContext& a_recording)
		{
			const auto work = a_frame.runs ? a_frame.runs->runs.Take(a_recording.Run()) : nullptr;
			if (!work)
				return;
			std::array<rhi::Resource, kMaxImages> images;
			for (std::uint32_t i = 0; i < a_bindings.count; ++i)
				images[i] = a_recording.Resolve(a_bindings.images[i]);
			void* list = nullptr;
			std::vector<RenderGraph::Engine::Native::ExternalImageInfo> infos;
			std::shared_ptr<const void> views;
			std::string why;
			const bool described = RenderGraph::Engine::Native::DescribeForCommands(a_recording.Commands(), "NeuralRendering::Model",
				std::span(images).first(a_bindings.count), list, infos, views, why);
			if (views)
				a_recording.Retain(std::move(views));
			if (!described)
				RenderGraph::Fatal(ORGNeuralRendering::kName, fmt::format("the model cannot be recorded ({})", why));
			std::array<ID3D12Resource*, kMaxImages> resources{};
			for (std::size_t i = 0; i < infos.size(); ++i)
				resources[i] = static_cast<ID3D12Resource*>(infos[i].native);
			const auto used = std::span<ID3D12Resource* const>(resources).first(infos.size());
			auto* commands = static_cast<ID3D12GraphicsCommandList*>(list);
			Transition(commands, used, false);
			work->record(commands, used);
			Transition(commands, used, true);
			a_recording.RestoreDescriptorHeaps();
		}

	private:
		std::shared_ptr<const ModelRuns> runs;
		std::vector<FrameAnchors::Texture> images;
	};

	/** @brief One evaluation of the model. */
	struct Evaluation
	{
		Extent model, guide;
		NGX::Tuning tuning;
		bool mask = false;
		bool reset = false;
	};

	/** @brief Records Feature 18 on a_images: output, colour, depth, motion and, with a mask, the control mask. False, latched, on failure. */
	bool RecordModel(ModelStatus& a_status, const Evaluation& a_evaluation, ID3D12GraphicsCommandList* a_list, std::span<ID3D12Resource* const> a_images)
	{
		const std::scoped_lock lock(a_status.mutex);
		auto& runtime = NGX::Runtime::Instance();
		const auto& [model, guide, tuning, mask, reset] = a_evaluation;
		// The motion vectors are in UV, so their scale is the guide size at every model scale.
		if (!runtime.Execute(a_list, a_images[1], a_images[2], a_images[3], a_images[0], mask ? a_images[4] : nullptr, model.width, model.height, guide.width,
				guide.height, model.width, model.height, static_cast<float>(guide.width), static_cast<float>(guide.height), tuning, reset,
				globals::features::reverseZ.IsActive()))
			return a_status.Fail("Feature 18 execution", runtime.NgxResult());
		a_status.answered.store(true, std::memory_order_release);
		return true;
	}

	/** @brief A texture for both devices (Vulkan renderer). */
	struct SharedDesc
	{
		Extent size;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		const char* name = nullptr;
	};

	/** @brief One NGX evaluation's textures on both devices, in ModelWork's order (Vulkan renderer). */
	struct SharedSet
	{
		std::vector<std::shared_ptr<const NGX::SharedTexture>> images;
		Extent model, guide;

		std::vector<ID3D12Resource*> Native() const
		{
			std::vector<ID3D12Resource*> natives;
			for (const auto& image : images)
				natives.push_back(image->d3d12.get());
			return natives;
		}
	};

	/** @brief Null, logged, when a texture cannot be shared. */
	std::shared_ptr<SharedSet> MakeShared(const NGX::ModelWorker& a_worker, std::span<const SharedDesc> a_descs)
	{
		auto set = std::make_shared<SharedSet>();
		for (const auto& desc : a_descs) {
			auto image = a_worker.MakeTexture(desc.size.width, desc.size.height, desc.format, set->images.empty(), desc.name);
			if (!image)
				return nullptr;
			set->images.push_back(std::move(image));
		}
		return set;
	}

	/** @brief The model's textures, for MakeShared. */
	std::vector<SharedDesc> ModelDescs(const ClientKey& a_key)
	{
		std::vector<SharedDesc> descs{ { a_key.model, kModelFormat, "NeuralRendering::SharedOutput" }, { a_key.model, kModelFormat, "NeuralRendering::SharedColour" },
			{ a_key.guide, kDepthFormat, "NeuralRendering::SharedDepth" },
			{ a_key.guide, Targets::ViewFormat(Targets::Colour(RE::RENDER_TARGETS::kMOTION_VECTOR)), "NeuralRendering::SharedMotion" } };
		if (a_key.config.mask)
			descs.push_back({ a_key.model, kControlMaskFormat, "NeuralRendering::SharedMask" });
		return descs;
	}

	/** @brief A whole-texture copy between a graph image, already in its copy layout, and a shared one. */
	void CopyShared(rhi::CommandList& a_list, const NGX::SharedTexture& a_shared, rhi::Resource a_graph, bool a_toShared)
	{
		const auto shared = a_shared.graph->GetHandle();
		const auto graph = a_graph.GetHandle();
		rhi::TextureBarrier barrier{};
		barrier.texture = shared;
		barrier.beforeSync = rhi::ResourceSyncState::All;
		barrier.afterSync = rhi::ResourceSyncState::Copy;
		barrier.beforeAccess = rhi::ResourceAccessType::Common;
		barrier.afterAccess = a_toShared ? rhi::ResourceAccessType::CopyDest : rhi::ResourceAccessType::CopySource;
		barrier.beforeLayout = rhi::ResourceLayout::Common;
		barrier.afterLayout = a_toShared ? rhi::ResourceLayout::CopyDest : rhi::ResourceLayout::CopySource;
		barrier.externalOwnership = rhi::TextureBarrier::ExternalOwnership::Acquire;
		a_list.Barriers({ { &barrier, 1 }, {}, {} });
		a_list.CopyTextureRegion({ .texture = a_toShared ? shared : graph, .width = a_shared.width, .height = a_shared.height },
			{ .texture = a_toShared ? graph : shared, .width = a_shared.width, .height = a_shared.height });
		std::swap(barrier.beforeSync, barrier.afterSync);
		std::swap(barrier.beforeAccess, barrier.afterAccess);
		std::swap(barrier.beforeLayout, barrier.afterLayout);
		barrier.externalOwnership = rhi::TextureBarrier::ExternalOwnership::Release;
		a_list.Barriers({ { &barrier, 1 }, {}, {} });
	}

	/** @brief One request's trip to the model's device. */
	struct ModelTrip
	{
		std::shared_ptr<NGX::ModelWorker> worker;
		std::shared_ptr<const SharedSet> set;
		std::shared_ptr<ModelStatus> status;
		std::shared_ptr<const ModelWork> work;

		/** @brief On the submission thread, once the graphics queue has the request and before the compute queue gets the answer's copy. */
		static void Submitted(ModelTrip& a_trip, org::SubmissionContext)
		{
			const auto work = std::exchange(a_trip.work, nullptr);
			if (!work)
				return;
			const auto images = a_trip.set->Native();
			const bool ran = a_trip.worker->RunBetweenQueues(
				[&](ID3D12GraphicsCommandList* a_list) {
					Transition(a_list, images, false);
					work->record(a_list, images);
					Transition(a_list, images, true);
					return true;
				},
				a_trip.set);
			if (!ran)
				a_trip.status->Fail("submission", static_cast<std::uint32_t>(E_FAIL));
		}
	};

	struct RequestFrame
	{
		std::shared_ptr<const ModelRuns> runs;
		std::shared_ptr<ModelTrip> trip;
	};

	/** @brief Vulkan renderer: the inputs into the shared textures, then NGX on the model's device. The copy ends a submission, since AnswerPass runs on the compute queue. */
	class RequestPass final : public org::TypedRenderGraphPass<RequestPass, RequestFrame, ModelBindings>
	{
	public:
		RequestPass(std::shared_ptr<const ModelRuns> a_runs, std::vector<FrameAnchors::Texture> a_images, ModelTrip a_trip) :
			runs(std::move(a_runs)), images(std::move(a_images)), trip(std::move(a_trip)) {}

		ModelBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			// Declared as written only so that AnswerPass follows.
			a_builder.MayNotWrite();
			ModelBindings bindings{};
			bindings.images[bindings.count++] = a_builder.CopyDestination(images.front());
			for (const auto& image : std::span(images).subspan(1))
				bindings.images[bindings.count++] = a_builder.CopySource(image);
			return bindings;
		}

		void Revision(std::vector<std::uint64_t>& a_out) const { a_out.push_back(reinterpret_cast<std::uintptr_t>(trip.set.get())); }

		RequestFrame Prepare(const ModelBindings&, const org::PassPrepareContext& a_context) const
		{
			auto next = std::make_shared<ModelTrip>(trip);
			a_context.Reserve(next, &ModelTrip::Submitted);
			return { runs, std::move(next) };
		}

		static bool SkipsAtExecution(const ModelBindings&, const RequestFrame& a_frame, const org::PassRecordContext& a_recording) { return !a_frame.runs->runs.Holds(a_recording.Run()); }

		static void Record(const ModelBindings& a_bindings, const RequestFrame& a_frame, org::PassRecordContext& a_recording)
		{
			auto& trip = *a_frame.trip;
			trip.work = a_frame.runs->runs.Take(a_recording.Run());
			if (!trip.work)
				return;
			for (std::uint32_t i = 1; i < a_bindings.count; ++i)
				CopyShared(a_recording.Commands(), *trip.set->images[i], a_recording.Resolve(a_bindings.images[i]), true);
			a_recording.Retain(trip.set);
		}

	private:
		std::shared_ptr<const ModelRuns> runs;
		std::vector<FrameAnchors::Texture> images;
		ModelTrip trip;
	};

	struct AnswerFrame
	{
		std::shared_ptr<const SharedSet> set;
		bool operator==(const AnswerFrame&) const = default;
	};

	struct AnswerBindings
	{
		org::ResourceBindingToken output;
	};

	/** @brief Vulkan renderer: NGX's output into the graph's image, on the compute queue, which waits for the model's device. */
	class AnswerPass final : public org::TypedRenderGraphPass<AnswerPass, AnswerFrame, AnswerBindings>
	{
	public:
		AnswerPass(FrameAnchors::Texture a_output, std::shared_ptr<const SharedSet> a_set) :
			output(std::move(a_output)), set(std::move(a_set)) {}

		AnswerBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Compute);
			return { a_builder.CopyDestination(output) };
		}

		void Revision(std::vector<std::uint64_t>& a_out) const { a_out.push_back(reinterpret_cast<std::uintptr_t>(set.get())); }

		AnswerFrame Prepare(const AnswerBindings&, const org::PassPrepareContext&) const { return { set }; }

		static void Record(const AnswerBindings& a_bindings, const AnswerFrame& a_frame, org::PassRecordContext& a_recording)
		{
			CopyShared(a_recording.Commands(), *a_frame.set->images.front(), a_recording.Resolve(a_bindings.output), false);
			a_recording.Retain(a_frame.set);
		}

	private:
		FrameAnchors::Texture output;
		std::shared_ptr<const SharedSet> set;
	};

	bool Finite(const NeuralRendering::Options& a_options)
	{
		const auto finite = [](auto... a_values) { return (std::isfinite(a_values) && ...); };
		const auto& display = a_options.display;
		return finite(a_options.intensity, a_options.colorStrength, a_options.transferStrength, a_options.broadLuminosity, a_options.detailLuminosity,
				   a_options.bandRadius, a_options.maxRatio, a_options.highlightWhite, a_options.wipePosition, a_options.jitterOffsetX, a_options.jitterOffsetY,
				   a_options.guideJitterOffsetX, a_options.guideJitterOffsetY, a_options.resolutionScaleX, a_options.resolutionScaleY, a_options.localToneStrength,
				   a_options.localStructureStrength, a_options.skinStructureStrength, display.postProcessExposureScale, display.postProcessAdaptedLuminance) &&
		       std::ranges::all_of(display.param, finite) && std::ranges::all_of(display.cinematic, finite) && std::ranges::all_of(display.tint, finite) &&
		       std::ranges::all_of(display.postProcessAdaptationRange, finite) &&
		       std::ranges::all_of(a_options.categoryStrengths, [&](const NeuralRendering::CategoryStrengths& a_category) {
				   return finite(a_category.colorStrength, a_category.transferStrength, a_category.broadLuminosity, a_category.detailLuminosity, a_category.localTone,
					   a_category.localStructure);
			   });
	}

	/** @brief The constants a frame's options fix. The commit adds what the run decides: the stale answer, the bands and the statistics. */
	TransferParams MakeParams(const NeuralRendering::Options& a_options, const ClientKey& a_key)
	{
		TransferParams params;
		const auto jitter = [](float a_offset) { return std::abs(a_offset) <= 1.0f ? a_offset : 0.0f; };
		const auto strength = [](float a_value) { return std::clamp(a_value, 0.0f, 2.0f); };
		params.jitterOffset[0] = jitter(a_options.jitterOffsetX);
		params.jitterOffset[1] = jitter(a_options.jitterOffsetY);
		params.guideJitterOffset[0] = jitter(a_options.guideJitterOffsetX);
		params.guideJitterOffset[1] = jitter(a_options.guideJitterOffsetY);
		params.colorStrength = strength(a_options.colorStrength);
		params.transferStrength = strength(a_options.transferStrength);
		params.activeSize[0] = a_key.colour.width;
		params.activeSize[1] = a_key.colour.height;
		params.workSize[0] = a_key.model.width;
		params.workSize[1] = a_key.model.height;
		params.guideSize[0] = a_key.guide.width;
		params.guideSize[1] = a_key.guide.height;
		// Silhouette fading only addresses the bilinear upsample of a reduced-resolution edit.
		const bool modelBelowNative = a_key.model.width < a_key.colour.width || a_key.model.height < a_key.colour.height;
		params.depthAwareResolve = a_options.depthAwareResolve && modelBelowNative ? 1u : 0u;
		params.colorDomain = static_cast<std::uint32_t>(a_options.colorDomain);
		params.proxyCurve = static_cast<std::uint32_t>(a_options.proxyCurve);

		const auto& display = a_options.display;
		const auto adapted = RenderGraph::Engine::ImageSpace::AdaptedLuminanceTargets();
		params.displayParam[0] = display.vanillaGrading && adapted.twins[0] && adapted.twins[1] ? 1.0f : 0.0f;
		params.displayParam[1] = display.param[1];
		params.displayParam[2] = display.param[2];
		// This frame's tonemap has not run yet, so the other parity holds the last one's adaptation.
		params.displayParam[3] = static_cast<float>((RenderGraph::Frame::PostChain::LuminanceParity() & 1u) ^ 1u);
		std::ranges::copy(display.cinematic, params.displayCinematic);
		std::ranges::copy(display.tint, params.displayTint);
		params.displayExposure[0] = display.postProcessExposure ? 1.0f : 0.0f;
		params.displayExposure[1] = display.postProcessExposureScale;
		params.displayExposure[2] = display.postProcessAdaptationRange[0];
		params.displayExposure[3] = display.postProcessAdaptationRange[1];
		params.previousGuideJitter[2] = display.postProcessAdaptedLuminance;

		params.broadLuminosity = strength(a_options.broadLuminosity);
		params.bandParams[0] = strength(a_options.detailLuminosity);
		params.bandParams[1] = std::clamp(a_options.bandRadius, 2.0f, 32.0f);
		params.maxRatio = a_options.ratioGuardEnabled ? std::clamp(a_options.maxRatio, 1.0f, 8.0f) : kNeuralRatioGuardDisabledValue;
		for (std::size_t i = 0; i < a_options.categoryStrengths.size(); ++i) {
			const auto& category = a_options.categoryStrengths[i];
			params.categoryColorStrengths[i] = strength(category.colorStrength);
			params.categoryTransferStrengths[i] = strength(category.transferStrength);
			params.categoryBroadLuminosity[i] = strength(category.broadLuminosity);
			params.categoryDetailLuminosity[i] = strength(category.detailLuminosity);
			params.categoryLocalTone[i] = strength(category.localTone);
			params.categoryLocalStructure[i] = strength(category.localStructure);
			if (category.hueGuard)
				params.hueGuardMask |= 1u << i;
		}
		// Without the automatic skin mask the Skin category carries Skin Structure Strength (negative: automatic,
		// which the mask cannot reproduce, so Skin follows Local Structure Strength).
		params.controlMaskParams[0] = a_options.intensity;
		params.controlMaskParams[1] = strength(a_options.localToneStrength);
		params.controlMaskParams[2] = strength(a_options.localStructureStrength);
		params.controlMaskParams[3] = a_options.automaticMask && a_options.skinStructureStrength >= 0.0f ? std::min(a_options.skinStructureStrength, 2.0f) : -1.0f;
		params.debugCategoryView = a_options.debugCategoryView ? 1u : 0u;
		params.rawModelOutput = a_options.rawModelOutput ? 1u : 0u;
		if (a_options.debugGuardClamp)
			params.debugFlags |= kDebugFlagGuardClamp;
		if (a_options.colorDomain == NeuralRendering::ColorDomain::kDisplayGamma)
			params.highlightWhite = std::clamp(a_options.highlightWhite, 0.0f, 100.0f);
		params.wipePosition = a_options.wipePosition >= 0.0f ? std::min(a_options.wipePosition, 1.0f) : -1.0f;
		return params;
	}

	NGX::Tuning TuningOf(const NeuralRendering::Options& a_options, bool a_mask)
	{
		NGX::Tuning tuning;
		tuning.intensity = a_options.intensity;
		tuning.localToneStrength = a_options.localToneStrength;
		tuning.localStructureStrength = a_options.localStructureStrength;
		tuning.skinStructureStrength = a_options.skinStructureStrength;
		tuning.style = a_options.style;
		tuning.network = a_options.network;
		tuning.useAutoMask = a_options.automaticMask;
		tuning.uiCorrection = false;
		if (a_mask) {
			// The model multiplies the mask by these, and the mask already holds the absolute values.
			tuning.intensity = tuning.localToneStrength = tuning.localStructureStrength = 1.0f;
			tuning.useAutoMask = false;
		}
		return tuning;
	}

	struct Programs
	{
		using Compute = RenderGraph::Programs::Fixed<ComputeProgram>;
		Compute clear, presence, depth, encode, composeMotion, mask, prepareTone, filterToneX, filterToneY, decode, guides, encodeResidual, applyResidual;
	};
}

struct ORGNeuralRendering::Impl
{
	RenderGraph::Frame::Observed<Config> config{ "NeuralRendering.Config" };
	std::optional<Programs> programs;
	RenderGraph::Frame::DeclaredProgram<RasterProgram> writeProgram;
	FinishedScene::Copier copier;
	org::OwnedDescriptorBinding linearSampler;

	std::shared_ptr<org::LatchBlock> latch;
	std::shared_ptr<RenderGraph::RunGate> gate;
	std::shared_ptr<org::RunReadback> readback;
	std::unique_ptr<GraphResources::StructuredBuffer> presence, stats;

	RenderGraph::Frame::DeclaredTexture2D modelColour, modelOutput, depthGuide, motionGuide, mask, tone, toneScratch, temporalGuides;
	// The decode's output, in kMAIN's format at the render or the display size, or for Finished Image in 16-bit float.
	RenderGraph::Frame::DeclaredTexture2D edited, upscaledEdit, finishedEdit;
	RenderGraph::Frame::DeclaredTexture2D residual, residualUpscaled, residualExposure;
	RenderGraph::Frame::DeclaredTexture2D heldColour, heldDepth, heldCategories;
	RenderGraph::Frame::DeclaredClientOf<const ClientKey> upscaleClient, finishedClient;

	std::shared_ptr<ModelStatus> status = std::make_shared<ModelStatus>();
	std::shared_ptr<const ModelRuns> modelRuns = std::make_shared<const ModelRuns>(), residualRuns = std::make_shared<const ModelRuns>();

	// Vulkan renderer.
	std::shared_ptr<NGX::ModelWorker> worker;
	// Without an answer in the frame.
	std::shared_ptr<const SharedSet> shared;
	std::uint64_t lastModelValue = 0;
	struct Request
	{
		Evaluation evaluation;
		std::uint64_t frame = 0;
		std::uint32_t domain = 0, curve = 0;
		bool grading = false, held = false;
	};
	std::optional<Request> request;  // committed this frame, to be handed over
	bool requestSubmitted = false;
	struct Answer
	{
		Request request;
		std::shared_ptr<const SharedSet> set;
		std::uint64_t ready = 0;
	};
	std::optional<Answer> sent;      // handed over last frame
	std::optional<Request> arrived;  // its answer is in modelOutput

	FramePlan plan;
	bool inUse = false;
	bool runtimeReady = false;
	float wantedScaleX = 1.0f, wantedScaleY = 1.0f;
	std::uint32_t stableScaleFrames = 0;

	// What the model's feature was made for.
	Extent featureModel{};
	std::uint32_t featureNetwork = 0;
	struct ResidualFeature
	{
		Extent render, display;
		std::uint32_t quality = 0, preset = 0;
		bool operator==(const ResidualFeature&) const = default;
	};
	std::optional<ResidualFeature> residualFeature;
	bool residualReset = true;

	// The model's history, across runs.
	std::optional<ClientKey> lastKey;
	bool resetPending = true;
	bool runUnconfirmed = false;  // the last commit's run was not submitted yet
	std::uint64_t evaluations = 0, lastModelRun = 0, lastGuides = 0;
	std::uint64_t previousFrame = 0;
	std::uint32_t previousStyle = 0;
	bool toneValid = false;
	std::array<float, 2> guideJitter{};
	std::optional<std::array<float, 2>> heldJitter;

	std::uint32_t appliedFrames = 0;
	bool appliedThisFrame = false;

	struct Scan
	{
		std::uint32_t stamp = 0;
		bool presence = false, stats = false;
	};
	std::array<Scan, 16> scans{};
	std::uint32_t lastStamp = 0, presenceFrom = 0;
	std::optional<std::uint32_t> presentCodes;
	NeuralRendering::DebugReadback debug{};

	void QueuePrograms();
	bool ProgramsReady() const;
	bool EnsureRuntime();
	bool Idle(const char* a_why);
	void ReleaseModel();
	void PrepareFeatures();
	void ReceiveAnswer();

	bool Make(const ClientKey& a_key, const char* a_id, FrameAnchors::ClientDesc& a_client, const std::weak_ptr<Impl>& a_self);
	void Commit(const ClientKey& a_key);
	void CollectReadback(const org::RunRef& a_run);
	bool MakeSharedSet(const ClientKey& a_key);
};

void ORGNeuralRendering::Impl::QueuePrograms()
{
	const auto queue = [](const char* a_source, std::uint32_t a_words, std::vector<std::pair<std::wstring, std::wstring>> a_defines = {}) {
		return RenderGraph::Programs::Queue(kName, ComputeProgram::Desc{ .source = a_source, .constantWords = a_words, .defines = std::move(a_defines) });
	};
	programs.emplace(Programs{
		.clear = queue("NeuralRendering/ClearCountersCS.hlsl", 2),
		.presence = queue("NeuralRendering/CategoryPresenceCS.hlsl", 3),
		.depth = queue("NeuralRendering/CopyDepthGuideCS.hlsl", 2),
		.encode = queue("NeuralRendering/EncodeColorCS.hlsl", 6),
		.composeMotion = queue("NeuralRendering/ComposeMotionCS.hlsl", 6),
		.mask = queue("NeuralRendering/BuildControlMaskCS.hlsl", 3),
		.prepareTone = queue("NeuralRendering/PrepareToneDataCS.hlsl", 4),
		.filterToneX = queue("NeuralRendering/FilterToneDataCS.hlsl", 4),
		.filterToneY = queue("NeuralRendering/FilterToneDataCS.hlsl", 4, { { L"VERTICAL", L"1" } }),
		.decode = queue("NeuralRendering/DecodeColorCS.hlsl", 14),
		.guides = queue("NeuralRendering/CaptureTemporalGuidesCS.hlsl", 5),
		.encodeResidual = queue("NeuralRendering/EncodeResidualCS.hlsl", 3),
		.applyResidual = queue("NeuralRendering/ApplyResidualCS.hlsl", 3) });
}

bool ORGNeuralRendering::Impl::ProgramsReady() const
{
	if (!programs)
		return false;
	const auto& p = *programs;
	return std::ranges::all_of(std::array{ &p.clear, &p.presence, &p.depth, &p.encode, &p.composeMotion, &p.mask, &p.prepareTone, &p.filterToneX, &p.filterToneY, &p.decode,
								   &p.guides, &p.encodeResidual, &p.applyResidual },
		[](const auto* a_program) { return a_program->Ready(); });
}

bool ORGNeuralRendering::Impl::EnsureRuntime()
{
	if (runtimeReady)
		return true;
	ID3D12Device* device = nullptr;
	if (RenderGraph::Backend::IsD3D12()) {
		IUnknown *native = nullptr, *queue = nullptr;
		if (RenderGraph::Engine::Native::DescribeDeviceForD3D11On12(native, queue))
			device = static_cast<ID3D12Device*>(native);
	} else {
		if (!worker)
			worker = NGX::ModelWorker::Create();
		if (worker)
			device = worker->Device();
	}
	if (!device)
		return status->Fail("D3D12 device", static_cast<std::uint32_t>(E_FAIL));
	const std::scoped_lock lock(status->mutex);
	auto& runtime = NGX::Runtime::Instance();
	if (!runtime.Probe() || !runtime.Initialize(device))
		return status->Fail("runtime initialization", runtime.NgxResult());
	logger::info("[NeuralRendering] Runtime initialized version={} appId=0x{:08X} api=0x{:X}", runtime.Version(), runtime.ApplicationId(), runtime.ApiVersion());
	runtimeReady = true;
	return true;
}

bool ORGNeuralRendering::Impl::Idle(const char* a_why)
{
	RenderGraphRuntime::Get().DrainSubmissions(a_why, true);
	if (!RenderGraph::Backend::IsD3D12())
		return !worker || worker->WaitForIdle();
	IUnknown *device = nullptr, *queue = nullptr;
	winrt::com_ptr<ID3D12Fence> fence;
	if (!RenderGraph::Engine::Native::DescribeDeviceForD3D11On12(device, queue) ||
		FAILED(static_cast<ID3D12Device*>(device)->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put()))) ||
		FAILED(static_cast<ID3D12CommandQueue*>(queue)->Signal(fence.get(), 1)))
		return false;
	winrt::handle event(CreateEventW(nullptr, FALSE, FALSE, nullptr));
	return event && SUCCEEDED(fence->SetEventOnCompletion(1, event.get())) && WaitForSingleObject(event.get(), 2000) == WAIT_OBJECT_0;
}

void ORGNeuralRendering::Impl::ReleaseModel()
{
	if (runtimeReady && (featureModel.width || residualFeature) && Idle("Neural Rendering is released")) {
		const std::scoped_lock lock(status->mutex);
		NGX::Runtime::Instance().ResetFeature();
		NGX::Runtime::Instance().ResetSuperResolutionFeature();
	}
	featureModel = {};
	residualFeature.reset();
	shared.reset();
	sent.reset();
	arrived.reset();
	request.reset();
	lastKey.reset();
	resetPending = true;
	presentCodes.reset();
	debug = {};
	status->failed.store(false, std::memory_order_release);
	status->answered.store(false, std::memory_order_release);
	status->residualReady.store(false, std::memory_order_release);
	inUse = false;
}

void ORGNeuralRendering::Impl::PrepareFeatures()
{
	const auto* adopted = config.Adopted();
	if (!adopted || !adopted->on)
		return;
	const auto& revision = RenderGraph::Frame::Revision::Adopted();
	const auto model = ModelExtent(revision, *adopted);
	// NGX makes its feature for one output size and network, and lets it go only once no command list uses it.
	if (model != featureModel || plan.options.network != featureNetwork) {
		if (featureModel.width) {
			if (!Idle("Neural Rendering's model is rebuilt")) {
				status->Fail("model rebuild", static_cast<std::uint32_t>(E_FAIL));
				return;
			}
			const std::scoped_lock lock(status->mutex);
			NGX::Runtime::Instance().ResetFeature();
		}
		featureModel = model;
		featureNetwork = plan.options.network;
		resetPending = true;
	}
	if (adopted->placement != Placement::kSeparateUpscaling)
		return;
	const ResidualFeature wanted{ revision.Get(Vars::RenderSize()), revision.Get(Vars::DisplaySize()), plan.options.superResolutionQualityMode, plan.options.superResolutionPreset };
	if (residualFeature == wanted)
		return;
	if (residualFeature) {
		if (!Idle("Neural Rendering's DLSS is rebuilt")) {
			status->Fail("private DLSS SR settings rebuild", static_cast<std::uint32_t>(E_FAIL));
			return;
		}
		const std::scoped_lock lock(status->mutex);
		NGX::Runtime::Instance().ResetSuperResolutionFeature();
	}
	residualFeature = wanted;
	residualReset = true;
	status->residualReady.store(false, std::memory_order_release);
}

void ORGNeuralRendering::Impl::ReceiveAnswer()
{
	arrived.reset();
	const auto answer = std::exchange(sent, std::nullopt);
	if (!answer || !plan.evaluate || status->failed.load(std::memory_order_acquire))
		return;
	const auto* adopted = config.Adopted();
	if (!adopted || !adopted->on || ModelExtent(RenderGraph::Frame::Revision::Adopted(), *adopted) != answer->set->model)
		return;
	const auto target = modelOutput->Graph();
	const RenderGraph::ExternalWork::Access access = org::ExternalClient::Access::CopyDestination(*target);
	const auto wait = worker->At(answer->ready);
	if (RenderGraph::ExternalWork::SubmitInOrder(
			"Neural Rendering's answer", { &access, 1 }, [&](rhi::CommandList& a_list) { CopyShared(a_list, *answer->set->images.front(), target->GetAPIResource(), false); }, answer->set, {}, { &wait, 1 }))
		arrived = answer->request;
}

bool ORGNeuralRendering::Impl::MakeSharedSet(const ClientKey& a_key)
{
	const auto descs = ModelDescs(a_key);
	if (shared && shared->model == a_key.model && shared->guide == a_key.guide && shared->images.size() == descs.size())
		return true;
	if (shared && !Idle("Neural Rendering's shared textures are replaced"))
		return false;
	shared.reset();
	auto set = MakeShared(*worker, descs);
	if (!set)
		return false;
	set->model = a_key.model;
	set->guide = a_key.guide;
	shared = std::move(set);
	return true;
}

bool ORGNeuralRendering::Impl::Make(const ClientKey& a_key, const char* a_id, FrameAnchors::ClientDesc& a_client, const std::weak_ptr<Impl>& a_self)
{
	using namespace RenderGraph::AnchorPasses;
	const auto& p = *programs;
	const auto& c = a_key.config;
	const bool inFrame = AnswersInFrame();
	const bool finished = c.placement == Placement::kFinishedImage;
	const bool separate = c.placement == Placement::kSeparateUpscaling;
	const auto order = finished ? kFinishedOrder : c.placement == Placement::kBeforeUpscaling ? kBeforeEvaluateOrder :
	                                                                                            kAfterEvaluateOrder;

	const auto liveDepth = FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN));
	const auto liveCategories = FrameAnchors::EngineTexture(FrameAnchors::Colour(MASKS2));
	const auto motion = FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGETS::kMOTION_VECTOR));
	const auto colour = c.hold ? TextureOf(*heldColour) : a_key.target;
	const auto depth = c.hold ? TextureOf(*heldDepth) : liveDepth;
	const auto categories = c.hold ? TextureOf(*heldCategories) : liveCategories;
	const auto params = Bind::Constants(kParamsOffset);
	const auto linear = Bind::Handle(linearSampler.Index());
	const auto adapted = RenderGraph::Engine::ImageSpace::AdaptedLuminanceTargets();
	const auto adaptation = [&](std::size_t a_parity) { return adapted.twins[a_parity] ? Bind::Srv(*adapted.twins[a_parity]) : Bind::Unused(); };

	Builder builder(finished ? FrameAnchors::Anchor::EngineDraws : FrameAnchors::Anchor::Upscale, a_id, order, latch, gate);
	const auto dispatch = [&](const char* a_name, const Programs::Compute& a_program, std::vector<Bind> a_bindings, Entry a_entry) {
		builder.Add(Dispatch{ .name = a_name, .program = a_program.Get(), .bindings = std::move(a_bindings), .gate = a_entry, .mayNotWrite = true });
	};

	dispatch("clear", p.clear, { Bind::Uav(*presence), Bind::Uav(*stats) }, kClearEntry);
	dispatch("presence", p.presence, { params, Bind::Srv(liveCategories), Bind::Uav(*presence) }, kPresenceEntry);
	if (c.hold) {
		copier.Add(builder, "hold-colour", a_key.target, *heldColour, 1, kHoldColourEntry);
		dispatch("hold-depth", p.depth, { Bind::Srv(liveDepth), Bind::Uav(*heldDepth) }, kHoldDepthEntry);
		builder.Add(Copy{ .name = "hold-categories", .source = liveCategories, .target = TextureOf(*heldCategories), .gate = kHoldCategoriesEntry, .mayNotWrite = true });
	}

	const auto addInputs = [&] {
		dispatch("encode", p.encode, { params, Bind::Srv(colour), adaptation(0), adaptation(1), Bind::Uav(*modelColour), linear }, kEncodeEntry);
		dispatch("depth", p.depth, { Bind::Srv(depth), Bind::Uav(*depthGuide) }, kDepthEntry);
		if (c.hold)
			builder.Add(ClearOf("still-motion", *motionGuide, {}, kMotionClearEntry));
		else
			builder.Add(Copy{ .name = "motion", .source = motion, .target = TextureOf(*motionGuide), .gate = kMotionCopyEntry, .mayNotWrite = true });
		if (c.alternate)
			dispatch("compose-motion", p.composeMotion, { params, Bind::Srv(motion), Bind::Srv(*temporalGuides), Bind::Srv(depth), Bind::Srv(categories), Bind::Uav(*motionGuide) }, kMotionComposeEntry);
		if (c.mask)
			dispatch("control-mask", p.mask, { params, Bind::Srv(categories), Bind::Uav(*mask) }, kMaskEntry);
	};
	const auto addDecode = [&] {
		if (c.bands) {
			dispatch("tone", p.prepareTone, { params, Bind::Srv(*modelColour), Bind::Srv(*modelOutput), Bind::Uav(*tone) }, kToneEntry);
			dispatch("tone-x", p.filterToneX, { params, Bind::Srv(*tone), Bind::Uav(*toneScratch), linear }, kToneEntry);
			dispatch("tone-y", p.filterToneY, { params, Bind::Srv(*toneScratch), Bind::Uav(*tone), linear }, kToneEntry);
		}
		const bool temporal = c.alternate || !inFrame;
		dispatch("decode", p.decode,
			{ params, Bind::Srv(*modelOutput), Bind::Srv(colour), Bind::Srv(*modelColour), Bind::Srv(depth), Bind::Srv(categories), adaptation(0), adaptation(1), Bind::Srv(motion),
				c.bands ? Bind::Srv(*tone) : Bind::Unused(), temporal ? Bind::Srv(*temporalGuides) : Bind::Unused(), Bind::Uav(finished ? *finishedEdit : *edited), Bind::Uav(*stats), linear },
			kDecodeEntry);
		if (temporal)
			dispatch("temporal-guides", p.guides, { params, Bind::Srv(motion), Bind::Srv(depth), Bind::Srv(categories), Bind::Uav(*temporalGuides) }, kGuidesEntry);
	};
	// NGX's commands within the frame. a_images are in ModelWork's order, and a_descs are their counterparts on the model's own device.
	const auto addModel = [&](const std::string& a_name, const std::shared_ptr<const ModelRuns>& a_runs, std::vector<FrameAnchors::Texture> a_images, std::span<const SharedDesc> a_descs) {
		if (RenderGraph::Backend::IsD3D12()) {
			builder.Add(a_name, FrameAnchors::PassKind::Compute, [a_runs, a_images]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<ModelPass>(a_runs, a_images); }, true);
			return;
		}
		const std::shared_ptr<const SharedSet> set = worker ? MakeShared(*worker, a_descs) : nullptr;
		if (!set) {
			status->Fail("shared resource creation", static_cast<std::uint32_t>(E_FAIL));
			return;
		}
		const ModelTrip trip{ .worker = worker, .set = set, .status = status };
		builder.Add(a_name + "-request", FrameAnchors::PassKind::Copy,
			[a_runs, a_images, trip]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<RequestPass>(a_runs, a_images, trip); }, true);
		builder.Add(a_name + "-answer", FrameAnchors::PassKind::Copy,
			[output = a_images.front(), set]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<AnswerPass>(output, set); }, false, FrameAnchors::PassQueue::Compute);
	};
	if (inFrame) {
		addInputs();
		std::vector<FrameAnchors::Texture> images{ TextureOf(*modelOutput), TextureOf(*modelColour), TextureOf(*depthGuide), TextureOf(*motionGuide) };
		if (c.mask)
			images.push_back(TextureOf(*mask));
		addModel("model", modelRuns, std::move(images), ModelDescs(a_key));
		addDecode();
	} else {
		// The answer belongs to the proxy the last frame encoded, so it is applied before this frame's replaces that.
		addDecode();
		addInputs();
	}

	auto result = finished ? TextureOf(*finishedEdit) : TextureOf(*edited);
	if (separate) {
		dispatch("residual", p.encodeResidual, { Bind::Srv(FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGETS::kMAIN))), Bind::Srv(*edited), Bind::Uav(*residual) }, kResidualEntry);
		builder.Add(ClearOf("exposure", *residualExposure, { 1.0f, 1.0f, 1.0f, 1.0f }, kExposureEntry));
		const std::array descs{ SharedDesc{ a_key.display, kModelFormat, "NeuralRendering::SharedResidualUpscaled" }, SharedDesc{ a_key.guide, kModelFormat, "NeuralRendering::SharedResidual" },
			SharedDesc{ a_key.guide, kDepthFormat, "NeuralRendering::SharedResidualDepth" },
			SharedDesc{ a_key.guide, Targets::ViewFormat(Targets::Colour(RE::RENDER_TARGETS::kMOTION_VECTOR)), "NeuralRendering::SharedResidualMotion" },
			SharedDesc{ { 1, 1 }, DXGI_FORMAT_R32_FLOAT, "NeuralRendering::SharedResidualExposure" } };
		addModel("upscale-residual", residualRuns,
			{ TextureOf(*residualUpscaled), TextureOf(*residual), TextureOf(*depthGuide), ORGUpscaling::Get().DilatedMotion(), TextureOf(*residualExposure) }, descs);
		dispatch("apply-residual", p.applyResidual, { Bind::Srv(a_key.target), Bind::Srv(*residualUpscaled), Bind::Uav(*upscaledEdit) }, kApplyEntry);
		result = TextureOf(*upscaledEdit);
	}
	if (finished)
		builder.Add(Draw{ .name = "write", .program = a_key.write, .bindings = { Bind::Srv(result) }, .target = a_key.target, .gate = kWriteEntry, .mayNotWrite = true });
	else
		builder.Add(Copy{ .name = "write", .source = result, .target = a_key.target, .gate = kWriteEntry, .mayNotWrite = true });

	readback->Bind(latch, kStampOffset);
	for (std::uint32_t part = 0; part < 2; ++part) {
		std::string why;
		const auto& source = part == 0 ? *presence : *stats;
		if (auto pass = readback->BufferPass(part, source.Graph(), why))
			builder.Add(part == 0 ? "presence-readback" : "stats-readback", FrameAnchors::PassKind::Copy, std::move(pass));
		else
			builder.Fail(why);
	}

	a_client.id = a_id;
	a_client.passes = builder.TakeOrFatal(kName);
	a_client.gates = { gate };
	a_client.registerResources = [a_self](org::RenderGraph& a_graph) {
		const auto impl = a_self.lock();
		if (!impl)
			return;
		for (const auto* texture : { &impl->modelColour, &impl->modelOutput, &impl->depthGuide, &impl->motionGuide, &impl->mask, &impl->tone, &impl->toneScratch, &impl->temporalGuides,
				 &impl->edited, &impl->upscaledEdit, &impl->finishedEdit, &impl->residual, &impl->residualUpscaled, &impl->residualExposure, &impl->heldColour, &impl->heldDepth,
				 &impl->heldCategories })
			(*texture)->Register(a_graph);
		impl->presence->Register(a_graph);
		impl->stats->Register(a_graph);
	};
	a_client.active = [a_self, finished] {
		const auto impl = a_self.lock();
		if (!impl || (!impl->plan.evaluate && !impl->plan.scanCategories) || impl->status->failed.load(std::memory_order_acquire))
			return false;
		return finished ? FinishedScene::Running() && ORGUpscaling::Get().UpscaledThisFrame() : ORGUpscaling::Get().EvaluateQueued();
	};
	a_client.commit = [a_self, finished](const FrameAnchors::Point&) {
		const auto impl = a_self.lock();
		if (!impl)
			return;
		const auto held = finished ? impl->finishedClient.Held(FrameAnchors::Anchor::EngineDraws) : impl->upscaleClient.Held(FrameAnchors::Anchor::Upscale);
		if (held)
			impl->Commit(*held);
	};
	a_client.executed = [a_self](const FrameAnchors::Point&) {
		if (const auto impl = a_self.lock()) {
			impl->runUnconfirmed = false;
			impl->requestSubmitted = impl->request.has_value();
			impl->readback->Executed();
		}
	};
	return true;
}

void ORGNeuralRendering::Impl::CollectReadback(const org::RunRef& a_run)
{
	const org::RunReadback::Stamp stamp{ .value = readback->Commit(a_run) };
	latch->WriteValue(a_run, kStampOffset, stamp);
	lastStamp = stamp.value;
	const auto take = [&](std::uint32_t a_part, bool Scan::* a_wanted, auto& a_out) {
		std::uint32_t from = 0;
		const auto bytes = readback->Take(a_part, &from);
		const auto& scan = scans[from % scans.size()];
		if (bytes.size() < sizeof(a_out) || scan.stamp != from || !(scan.*a_wanted))
			return 0u;
		std::memcpy(&a_out, bytes.data(), sizeof(a_out));
		return from;
	};
	std::uint32_t codes = 0;
	if (const auto from = take(0, &Scan::presence, codes); from && from >= presenceFrom)
		presentCodes = codes;
	std::array<std::uint32_t, kStatCount> counts{};
	if (take(1, &Scan::stats, counts) && counts[kStatSamples])
		debug = { std::bit_cast<float>(counts[kStatPeakBits]), 100.0f * static_cast<float>(counts[kStatClampedSamples]) / static_cast<float>(counts[kStatSamples]), true };
}

void ORGNeuralRendering::Impl::Commit(const ClientKey& a_key)
{
	const auto run = RenderGraph::RunGate::Current();
	const auto& c = a_key.config;
	const bool inFrame = AnswersInFrame();
	CollectReadback(run);

	if (!lastKey || !(*lastKey == a_key)) {
		lastKey = a_key;
		resetPending = true;
		toneValid = false;
		lastGuides = 0;
		heldJitter.reset();
		arrived.reset();
	}
	if (std::exchange(runUnconfirmed, true))
		resetPending = true;
	request.reset();
	requestSubmitted = false;

	auto options = plan.options;
	globals::features::neuralRendering.PlaceOptions(options, c.placement);
	const bool stats = plan.evaluate && (options.measureModelPeak || options.debugGuardClamp);
	scans[lastStamp % scans.size()] = { lastStamp, plan.scanCategories, stats };
	if (!options.measureModelPeak && !options.debugGuardClamp)
		debug = {};
	auto params = MakeParams(options, a_key);

	gate->OpenDispatch(kClearEntry, 1);
	if (plan.scanCategories) {
		const auto groups = Groups(a_key.guide, 64);
		gate->OpenDispatch(kPresenceEntry, groups[0], groups[1]);
	} else {
		presentCodes.reset();
		presenceFrom = lastStamp + 1;
	}

	// The schedule can hold the last sizes while the new ones build, and NGX's features are already the new ones'.
	const bool fits = a_key.model == featureModel &&
	                  (c.placement != Placement::kSeparateUpscaling || (residualFeature && residualFeature->render == a_key.guide && residualFeature->display == a_key.display));
	if (!plan.evaluate || !fits || !Finite(options)) {
		resetPending = true;
		latch->WriteValue(run, kParamsOffset, params);
		return;
	}

	const auto open = [&](Entry a_entry, Extent a_size) {
		const auto groups = Groups(a_size);
		gate->OpenDispatch(a_entry, groups[0], groups[1]);
	};

	++evaluations;
	const auto frame = Snapshot::Render().frame;
	if (frame != previousFrame + 1)
		resetPending = true;
	previousFrame = frame;
	if (evaluations > 1 && options.style != previousStyle)
		resetPending = true;
	previousStyle = options.style;
	if (c.hold) {
		if (!heldJitter) {
			heldJitter = { options.guideJitterOffsetX, options.guideJitterOffsetY };
			resetPending = true;
			open(kHoldColourEntry, a_key.colour);
			open(kHoldDepthEntry, a_key.guide);
			gate->OpenDraw(kHoldCategoriesEntry);
		}
		params.guideJitterOffset[0] = std::abs((*heldJitter)[0]) <= 1.0f ? (*heldJitter)[0] : 0.0f;
		params.guideJitterOffset[1] = std::abs((*heldJitter)[1]) <= 1.0f ? (*heldJitter)[1] : 0.0f;
	}
	if (options.reset)
		resetPending = true;

	params.previousGuideJitter[0] = guideJitter[0];
	params.previousGuideJitter[1] = guideJitter[1];
	const bool guidesFollow = lastGuides && lastGuides + 1 == evaluations;

	bool runModel = true, decode = true, bridge = false;
	if (inFrame) {
		// Never skip twice, nor reuse an answer after a failed call or a missing guide capture.
		const bool skip = c.alternate && guidesFollow && !resetPending && status->answered.load(std::memory_order_acquire) && lastModelRun + 1 == evaluations;
		bridge = c.alternate && guidesFollow && !resetPending && lastModelRun && lastModelRun + 2 == evaluations;
		// Without a complete motion chain a temporal model cannot safely reuse its history.
		if (!skip && lastModelRun && evaluations - lastModelRun > 1 && !bridge)
			resetPending = true;
		runModel = !skip;
		params.staleAnswer = skip ? 1u : 0u;
	} else {
		const auto domain = static_cast<std::uint32_t>(options.colorDomain);
		const auto curve = static_cast<std::uint32_t>(options.proxyCurve);
		const bool grading = params.displayParam[0] > 0.5f;
		decode = arrived && !resetPending && guidesFollow && arrived->frame + 1 == frame && arrived->domain == domain && arrived->curve == curve && arrived->grading == grading;
		params.staleAnswer = c.hold ? 0u : 1u;
		request = Request{ .frame = frame, .domain = domain, .curve = curve, .grading = grading, .held = c.hold };
	}
	arrived.reset();

	const bool filterTone = c.bands && plan.bandsSeparated && decode && (inFrame ? runModel : true);
	if (!plan.bandsSeparated)
		toneValid = false;
	const bool toneReady = c.bands && plan.bandsSeparated && (filterTone || toneValid);
	if (filterTone)
		toneValid = true;
	params.bandParams[2] = toneReady ? 1.0f : 0.0f;
	if (toneReady && options.debugBroadBand)
		params.debugFlags |= kDebugFlagBroadBand;
	else if (toneReady && options.debugDetailBand)
		params.debugFlags |= kDebugFlagDetailBand;
	if (stats)
		params.debugFlags |= kDebugFlagStats;
	latch->WriteValue(run, kParamsOffset, params);

	const Evaluation evaluation{ a_key.model, a_key.guide, TuningOf(options, c.mask), c.mask, resetPending };
	if (runModel) {
		open(kEncodeEntry, a_key.model);
		if (c.hold)
			gate->OpenDispatch(kMotionClearEntry, 1);
		else if (bridge)
			open(kMotionComposeEntry, a_key.guide);
		else
			gate->OpenDraw(kMotionCopyEntry);
		if (c.mask)
			open(kMaskEntry, a_key.model);
		lastModelRun = evaluations;
		if (inFrame)
			modelRuns->runs.Store(run, std::make_shared<const ModelWork>(ModelWork{ [status = status, evaluation](ID3D12GraphicsCommandList* a_list, std::span<ID3D12Resource* const> a_images) {
				(void)RecordModel(*status, evaluation, a_list, a_images);
			} }));
		else
			request->evaluation = evaluation;
	}
	const bool separate = c.placement == Placement::kSeparateUpscaling;
	if (runModel || separate)
		open(kDepthEntry, a_key.guide);
	if (filterTone)
		open(kToneEntry, a_key.model);
	if (decode)
		open(kDecodeEntry, a_key.colour);
	if (c.alternate || !inFrame) {
		open(kGuidesEntry, a_key.guide);
		lastGuides = evaluations;
		guideJitter = { params.jitterOffset[0] * static_cast<float>(a_key.guide.width) / static_cast<float>(a_key.colour.width) + params.guideJitterOffset[0],
			params.jitterOffset[1] * static_cast<float>(a_key.guide.height) / static_cast<float>(a_key.colour.height) + params.guideJitterOffset[1] };
	}

	bool applied = decode;
	if (separate) {
		open(kResidualEntry, a_key.guide);
		gate->OpenDispatch(kExposureEntry, 1);
		// NGX makes the feature in one submission and evaluates it from the next on.
		applied = status->residualReady.load(std::memory_order_acquire);
		const bool reset = resetPending || residualReset;
		residualReset = !applied;
		residualRuns->runs.Store(run, std::make_shared<const ModelWork>(ModelWork{ [status = status, reset, render = a_key.guide, display = a_key.display, jitterX = options.jitterOffsetX,
																					   jitterY = options.jitterOffsetY, quality = options.superResolutionQualityMode, preset = options.superResolutionPreset,
																					   milliseconds = Snapshot::Render().delta * 1000.0f](ID3D12GraphicsCommandList* a_list, std::span<ID3D12Resource* const> a_images) {
			const std::scoped_lock lock(status->mutex);
			auto& runtime = NGX::Runtime::Instance();
			// Upscaling's dilated motion vectors are in UV, as DLSS takes them there.
			const auto result = runtime.ExecuteSuperResolution(a_list, a_images[1], a_images[2], a_images[3], a_images[4], a_images[0], render.width, render.height, display.width,
				display.height, jitterX, jitterY, 1.0f, 1.0f, milliseconds, quality, preset, reset, globals::features::reverseZ.IsActive());
			if (result == NGX::SuperResolutionResult::Failed)
				status->Fail("private DLSS SR execution", runtime.NgxResult());
			else
				status->residualReady.store(true, std::memory_order_release);
		} }));
		if (applied)
			open(kApplyEntry, a_key.display);
	}
	if (applied) {
		gate->OpenDraw(kWriteEntry);
		appliedThisFrame = true;
	}
	resetPending = false;
}

ORGNeuralRendering::ORGNeuralRendering() = default;
ORGNeuralRendering::~ORGNeuralRendering() = default;

bool ORGNeuralRendering::AnswersInFrame()
{
	// With Vulkan the frame waits for the model's device on the compute queue.
	return RenderGraph::Backend::IsD3D12() || org::runtime::GetOpenRenderGraphSettings().useAsyncCompute;
}

NeuralRendering::Placement ORGNeuralRendering::EffectivePlacement(Placement a_placement)
{
	return a_placement == Placement::kSeparateUpscaling && !AnswersInFrame() ? Placement::kBeforeUpscaling : a_placement;
}

void ORGNeuralRendering::Setup()
{
	using namespace RenderGraph::Frame;
	if (!BeginSetup())
		return;
	auto next = std::make_shared<Impl>();
	auto& i = *next;
	i.linearSampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
	i.copier = FinishedScene::Copier::Create(kName);
	i.latch = RenderGraph::MakeLatch("cs.neural-rendering.latch", kLatchBytes);
	i.gate = RenderGraph::RunGate::Create("cs.neural-rendering.gate", kGateEntries);
	i.readback = org::RunReadback::Create("NeuralRendering::Readback", { static_cast<std::uint32_t>(sizeof(std::uint32_t)), static_cast<std::uint32_t>(kStatCount * sizeof(std::uint32_t)) },
		RenderGraph::FatalHandler(kName));
	const auto counters = [](std::uint32_t a_count, const char* a_name) {
		const D3D11_BUFFER_DESC desc{ .ByteWidth = a_count * static_cast<UINT>(sizeof(std::uint32_t)),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
			.StructureByteStride = sizeof(std::uint32_t) };
		return std::make_unique<GraphResources::StructuredBuffer>(desc, a_count, a_name, GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent });
	};
	i.presence = counters(1, "NeuralRendering::CategoryPresence");
	i.stats = counters(kStatCount, "NeuralRendering::DebugStats");

	const std::weak_ptr<Impl> weak = next;
	const auto dependencies = DependsOn(i.config.Var(), Vars::UpscaleMethod(), Vars::RenderSize(), Vars::DisplaySize());
	const auto configOf = [weak](const Inputs& a_in) -> const Config* {
		const auto impl = weak.lock();
		const auto* config = impl ? impl->config.Get(a_in) : nullptr;
		return config && config->on && a_in.Get(Vars::UpscaleMethod()) == Vars::Upscaler::DLSS ? config : nullptr;
	};
	using SizeFn = Extent (*)(const Inputs&, const Config&);
	using ExistsFn = bool (*)(const Config&);
	const auto declare = [&](const char* a_name, DXGI_FORMAT a_format, SizeFn a_size, ExistsFn a_exists) {
		return DeclareTexture2D(
			a_name, dependencies,
			[configOf, a_format, a_size](const Inputs& a_in) {
				const auto* config = configOf(a_in);
				const auto size = config ? a_size(a_in, *config) : Extent{ 1, 1 };
				return D3D11_TEXTURE2D_DESC{ .Width = size.width,
					.Height = size.height,
					.MipLevels = 1,
					.ArraySize = 1,
					.Format = a_format,
					.SampleDesc = { .Count = 1 },
					.Usage = D3D11_USAGE_DEFAULT,
					.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
			},
			GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .birth = Birth::Zero() },
			ExistsWhen(dependencies, [configOf, a_exists](const Inputs& a_in) {
				const auto* config = configOf(a_in);
				return config && a_exists(*config);
			}));
	};
	constexpr SizeFn model = [](const Inputs& a_in, const Config& a_config) { return ModelExtent(a_in, a_config); };
	constexpr SizeFn colour = [](const Inputs& a_in, const Config& a_config) { return ColourExtent(a_in, a_config); };
	constexpr SizeFn render = [](const Inputs& a_in, const Config&) { return a_in.Get(Vars::RenderSize()); };
	constexpr SizeFn display = [](const Inputs& a_in, const Config&) { return a_in.Get(Vars::DisplaySize()); };
	constexpr ExistsFn always = [](const Config&) { return true; };
	constexpr ExistsFn bands = [](const Config& a_config) { return a_config.bands; };
	constexpr ExistsFn hold = [](const Config& a_config) { return a_config.hold; };
	constexpr ExistsFn separate = [](const Config& a_config) { return a_config.placement == Placement::kSeparateUpscaling; };
	constexpr ExistsFn finished = [](const Config& a_config) { return a_config.placement == Placement::kFinishedImage; };
	const auto sceneFormat = Targets::ViewFormat(Targets::Colour(RE::RENDER_TARGETS::kMAIN));
	i.modelColour = declare("NeuralRendering::ModelColour", kModelFormat, model, always);
	i.modelOutput = declare("NeuralRendering::ModelOutput", kModelFormat, model, always);
	i.depthGuide = declare("NeuralRendering::DepthGuide", kDepthFormat, render, always);
	i.motionGuide = declare("NeuralRendering::MotionGuide", Targets::ViewFormat(Targets::Colour(RE::RENDER_TARGETS::kMOTION_VECTOR)), render, always);
	i.mask = declare("NeuralRendering::ControlMask", kControlMaskFormat, model, [](const Config& a_config) { return a_config.mask; });
	i.tone = declare("NeuralRendering::ToneData", DXGI_FORMAT_R16G16_FLOAT, model, bands);
	i.toneScratch = declare("NeuralRendering::ToneScratch", DXGI_FORMAT_R16G16_FLOAT, model, bands);
	i.temporalGuides = declare("NeuralRendering::TemporalGuides", DXGI_FORMAT_R32G32B32A32_FLOAT, render, [](const Config& a_config) { return a_config.alternate || !AnswersInFrame(); });
	i.edited = declare("NeuralRendering::Edited", sceneFormat, colour, [](const Config& a_config) { return a_config.placement != Placement::kFinishedImage; });
	i.upscaledEdit = declare("NeuralRendering::UpscaledEdit", sceneFormat, display, separate);
	i.finishedEdit = declare("NeuralRendering::FinishedEdit", DXGI_FORMAT_R16G16B16A16_FLOAT, display, finished);
	i.residual = declare("NeuralRendering::Residual", DXGI_FORMAT_R16G16B16A16_FLOAT, render, separate);
	i.residualUpscaled = declare("NeuralRendering::ResidualUpscaled", DXGI_FORMAT_R16G16B16A16_FLOAT, display, separate);
	i.residualExposure = declare("NeuralRendering::ResidualExposure", DXGI_FORMAT_R32_FLOAT, [](const Inputs&, const Config&) { return Extent{ 1, 1 }; }, separate);
	i.heldColour = declare("NeuralRendering::HeldColour", DXGI_FORMAT_R16G16B16A16_FLOAT, display, hold);
	i.heldDepth = declare("NeuralRendering::HeldDepth", kDepthFormat, render, hold);
	i.heldCategories = declare("NeuralRendering::HeldCategories", Targets::ViewFormat(Targets::Colour(MASKS2)), render, hold);
	i.writeProgram = FinishedScene::DeclareRaster("NeuralRendering.Write",
		[](rhi::Format a_format) { return RasterProgram::Desc{ .pixelSource = "Upscaling/CopyHudlessPS.hlsl", .constantWords = 1, .targets = { { .format = a_format } } }; });

	const auto keyFor = [configOf](const Inputs& a_in, bool a_finished) -> std::optional<ClientKey> {
		const auto* config = configOf(a_in);
		if (!config || (config->placement == Placement::kFinishedImage) != a_finished)
			return std::nullopt;
		return ClientKey{ .config = *config,
			.colour = ColourExtent(a_in, *config),
			.guide = a_in.Get(Vars::RenderSize()),
			.model = ModelExtent(a_in, *config),
			.display = a_in.Get(Vars::DisplaySize()) };
	};
	const auto makeFor = [weak](const char* a_id) {
		return [weak, a_id](const ClientKey& a_key, FrameAnchors::ClientDesc& a_client) -> std::shared_ptr<const ClientKey> {
			const auto impl = weak.lock();
			return impl && impl->Make(a_key, a_id, a_client, weak) ? std::make_shared<const ClientKey>(a_key) : nullptr;
		};
	};
	auto upscaleDependencies = dependencies;
	upscaleDependencies.append_range(DependsOn(globals::features::upscaling.settings.sharpnessEnabledDLSS));
	i.upscaleClient = DeclareClient<ClientKey, const ClientKey>(
		kUpscaleClientId, upscaleDependencies,
		[keyFor](const Inputs& a_in) {
			auto key = keyFor(a_in, false);
			if (key)
				key->target = key->config.placement == Placement::kBeforeUpscaling ? FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGETS::kMAIN)) :
			                                                                         ORGUpscaling::Get().UpscaledColour(a_in);
			return key;
		},
		makeFor(kUpscaleClientId));
	i.finishedClient = DeclareClient<ClientKey, const ClientKey>(
		kFinishedClientId, FinishedScene::TargetDependencies(dependencies),
		[keyFor, weak](const Inputs& a_in) {
			auto key = keyFor(a_in, true);
			if (const auto impl = weak.lock(); key && impl) {
				key->target = FinishedScene::At(a_in).texture;
				key->write = impl->writeProgram.For(a_in);
			}
			return key;
		},
		makeFor(kFinishedClientId));
	impl = std::move(next);
}

void ORGNeuralRendering::BeginFrame(const FramePlan& a_plan)
{
	if (!impl)
		return;
	auto& i = *impl;
	i.plan = a_plan;
	i.request.reset();
	i.requestSubmitted = false;
	i.appliedFrames = std::exchange(i.appliedThisFrame, false) ? i.appliedFrames + 1 : 0;
	const auto standDown = [&] {
		i.plan.evaluate = i.plan.scanCategories = false;
		i.arrived.reset();
		i.sent.reset();
	};
	if (!a_plan.enabled) {
		standDown();
		i.config.Observe({});
		if (i.inUse)
			i.ReleaseModel();
		return;
	}
	i.inUse = true;
	if (!i.programs)
		i.QueuePrograms();
	if (i.status->failed.load(std::memory_order_acquire) || !i.ProgramsReady() || !i.EnsureRuntime()) {
		standDown();
		i.config.Observe({});
		return;
	}

	const auto& options = a_plan.options;
	if (options.resolutionScaleX != i.wantedScaleX || options.resolutionScaleY != i.wantedScaleY) {
		i.wantedScaleX = options.resolutionScaleX;
		i.wantedScaleY = options.resolutionScaleY;
		i.stableScaleFrames = 0;
	} else if (i.stableScaleFrames < kModelRasterDebounceFrames)
		++i.stableScaleFrames;
	const auto* latest = i.config.Latest();
	const bool settled = !latest || !latest->on || i.stableScaleFrames >= kModelRasterDebounceFrames;
	i.config.Observe({ .on = true,
		.placement = EffectivePlacement(a_plan.placement),
		.scaleX = settled ? i.wantedScaleX : latest->scaleX,
		.scaleY = settled ? i.wantedScaleY : latest->scaleY,
		.bands = a_plan.bandsSeparated,
		.mask = a_plan.controlMask,
		.alternate = options.alternateFrames && AnswersInFrame() && !a_plan.hold && !options.rawModelOutput,
		.hold = a_plan.hold });
	i.PrepareFeatures();
	if (!AnswersInFrame())
		i.ReceiveAnswer();
}

void ORGNeuralRendering::AfterStages()
{
	if (!impl || !impl->worker || !std::exchange(impl->requestSubmitted, false) || !impl->request || !impl->lastKey)
		return;
	auto& i = *impl;
	const auto request = *std::exchange(i.request, std::nullopt);
	if (i.status->failed.load(std::memory_order_acquire))
		return;
	if (!i.MakeSharedSet(*i.lastKey)) {
		i.status->Fail("shared resource creation", static_cast<std::uint32_t>(E_FAIL));
		return;
	}
	const auto set = i.shared;
	std::vector<std::shared_ptr<org::Resource>> inputs{ i.modelColour->Graph(), i.depthGuide->Graph(), i.motionGuide->Graph() };
	if (set->images.size() == kMaxImages)
		inputs.push_back(i.mask->Graph());
	std::vector<RenderGraph::ExternalWork::Access> accesses;
	for (const auto& input : inputs)
		accesses.push_back(org::ExternalClient::Access::CopySource(*input));
	const auto written = i.worker->NextValue(), ready = i.worker->NextValue();
	const auto signal = i.worker->At(written);
	std::vector<rhi::TimelinePoint> waits;
	// The model may still read the textures for an earlier frame.
	if (i.lastModelValue)
		waits.push_back(i.worker->At(i.lastModelValue));
	if (!RenderGraph::ExternalWork::SubmitInOrder(
			"Neural Rendering's request", accesses,
			[&](rhi::CommandList& a_list) {
				for (std::size_t input = 0; input < inputs.size(); ++input)
					CopyShared(a_list, *set->images[input + 1], inputs[input]->GetAPIResource(), true);
			},
			set, { &signal, 1 }, waits))
		return;
	const bool submitted = i.worker->Submit(written, ready, [&](ID3D12GraphicsCommandList* a_list) {
		const auto images = set->Native();
		Transition(a_list, images, false);
		const bool recorded = RecordModel(*i.status, request.evaluation, a_list, images);
		Transition(a_list, images, true);
		return recorded;
	});
	if (!submitted) {
		if (!i.status->failed.load(std::memory_order_acquire))
			i.status->Fail("submission", static_cast<std::uint32_t>(E_FAIL));
		return;
	}
	i.lastModelValue = ready;
	i.sent = Impl::Answer{ request, set, ready };
}

std::optional<std::uint32_t> ORGNeuralRendering::PresentCategories() const
{
	return impl ? impl->presentCodes : std::nullopt;
}

std::uint32_t ORGNeuralRendering::AppliedFrames() const
{
	return impl ? impl->appliedFrames : 0;
}

bool ORGNeuralRendering::HasAnswered() const
{
	return impl && impl->status->answered.load(std::memory_order_acquire);
}

bool ORGNeuralRendering::HasFailed() const
{
	return impl && impl->status->failed.load(std::memory_order_acquire);
}

NeuralRendering::DebugReadback ORGNeuralRendering::Readback() const
{
	return impl ? impl->debug : NeuralRendering::DebugReadback{};
}
