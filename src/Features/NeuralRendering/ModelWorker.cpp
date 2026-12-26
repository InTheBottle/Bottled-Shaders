// Derived in part from YtzyFvra/skyrim-community-shaders (feature/dlssnr-vr), GPL-3.0-or-later.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "ModelWorker.h"

#include "RenderGraph/Native/Native.h"

#include <rhi_helpers.h>

#include <dxgi1_4.h>

namespace NeuralRenderingNGX
{
	namespace
	{
		constexpr ULONGLONG kFenceTimeoutMs = 2000;

		void CloseShared(void* a_handle) noexcept
		{
			CloseHandle(a_handle);
		}

		rhi::ExternalHandle Shared(HANDLE a_handle, rhi::ExternalHandleType a_type)
		{
			return { a_handle, a_type, rhi::ExternalHandleImportOwnership::RetainedByCaller, &CloseShared };
		}
	}

	std::unique_ptr<ModelWorker> ModelWorker::Create()
	{
		std::unique_ptr<ModelWorker> worker(new ModelWorker());
		std::string why;
		if (worker->Make(why))
			return worker;
		logger::error("[NeuralRendering] The model's D3D12 device cannot work beside the render graph's ({})", why);
		return nullptr;
	}

	ModelWorker::~ModelWorker()
	{
		if (fence)
			WaitForIdle();
	}

	bool ModelWorker::Make(std::string& a_why)
	{
		const auto check = [&](HRESULT a_result, const char* a_step) {
			if (FAILED(a_result))
				a_why = fmt::format("{}: {:#010x}", a_step, static_cast<std::uint32_t>(a_result));
			return SUCCEEDED(a_result);
		};
		const auto graph = RenderGraph::Engine::Native::Device();
		if (!graph || !*graph) {
			a_why = "no render graph device";
			return false;
		}
		const auto interop = rhi::vulkan::query_win32_external_interop(graph->Get());
		if (!interop.memory || !interop.timeline || !interop.d3d12ResourceImages) {
			a_why = "the Vulkan driver does not share D3D12 textures and fences";
			return false;
		}

		winrt::com_ptr<IDXGIFactory4> factory;
		winrt::com_ptr<IDXGIAdapter> adapter;
		const auto packed = RenderGraph::Engine::Native::AdapterLuid();
		const LUID luid{ .LowPart = static_cast<DWORD>(packed), .HighPart = static_cast<LONG>(packed >> 32) };
		if (!check(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())), "CreateDXGIFactory1") ||
			!check(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(adapter.put())), "EnumAdapterByLuid") ||
			!check(D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.put())), "D3D12CreateDevice"))
			return false;
		const D3D12_COMMAND_QUEUE_DESC queueDesc{ .Type = D3D12_COMMAND_LIST_TYPE_DIRECT };
		if (!check(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.put())), "CreateCommandQueue"))
			return false;
		for (auto& context : commands) {
			if (!check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(context.allocator.put())), "CreateCommandAllocator") ||
				!check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, context.allocator.get(), nullptr, IID_PPV_ARGS(context.list.put())), "CreateCommandList") ||
				!check(context.list->Close(), "Close"))
				return false;
		}

		HANDLE sharedFence = nullptr;
		if (!check(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(fence.put())), "CreateFence") ||
			!check(device->CreateSharedHandle(fence.get(), nullptr, GENERIC_ALL, nullptr, &sharedFence), "CreateSharedHandle"))
			return false;
		const auto handle = Shared(sharedFence, rhi::ExternalHandleType::D3D12Fence);
		if (const auto result = rhi::vulkan::import_d3d12_timeline(graph->Get(), handle, 0, "NeuralRendering::Fence", timeline); result != rhi::Result::Ok) {
			a_why = fmt::format("the fence's import: {}", static_cast<int>(result));
			return false;
		}
		event.attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
		if (!event) {
			a_why = "CreateEvent";
			return false;
		}
		return true;
	}

	std::shared_ptr<const SharedTexture> ModelWorker::MakeTexture(std::uint32_t a_width, std::uint32_t a_height, DXGI_FORMAT a_format, bool a_written, const char* a_name) const
	{
		auto texture = std::make_shared<SharedTexture>();
		texture->width = a_width;
		texture->height = a_height;
		const D3D12_HEAP_PROPERTIES heap{ .Type = D3D12_HEAP_TYPE_DEFAULT };
		const D3D12_RESOURCE_DESC desc{ .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
			.Width = a_width,
			.Height = a_height,
			.DepthOrArraySize = 1,
			.MipLevels = 1,
			.Format = a_format,
			.SampleDesc = { .Count = 1 },
			.Flags = a_written ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE };
		HANDLE shared = nullptr;
		auto result = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(texture->d3d12.put()));
		if (SUCCEEDED(result))
			result = device->CreateSharedHandle(texture->d3d12.get(), nullptr, GENERIC_ALL, nullptr, &shared);
		if (FAILED(result)) {
			logger::error("[NeuralRendering] {} {}x{} could not be made: {:#010x}", a_name, a_width, a_height, static_cast<std::uint32_t>(result));
			return nullptr;
		}
		texture->d3d12->SetName(stl::utf8_to_utf16(a_name).value_or(L"NeuralRendering").c_str());

		rhi::ResourceDesc imported{};
		imported.contentLifetime = rhi::ContentLifetime::Transient;
		imported.type = rhi::ResourceType::Texture2D;
		imported.heapType = rhi::HeapType::DeviceLocal;
		imported.heapFlags = rhi::HeapFlags::Shared;
		imported.resourceFlags = a_written ? rhi::RF_AllowUnorderedAccess : rhi::RF_None;
		imported.debugName = a_name;
		imported.texture = {};
		imported.texture.format = rhi::helpers::ToRHI(a_format);
		imported.texture.width = a_width;
		imported.texture.height = a_height;
		imported.texture.depthOrLayers = imported.texture.mipLevels = 1;
		imported.texture.sampleCount = 1;
		imported.texture.initialLayout = rhi::ResourceLayout::Undefined;
		const auto handle = Shared(shared, rhi::ExternalHandleType::D3D12Resource);
		const auto graph = RenderGraph::Engine::Native::Device();
		if (const auto import = rhi::vulkan::import_d3d12_texture(graph->Get(), handle, imported, texture->graph); import != rhi::Result::Ok) {
			logger::error("[NeuralRendering] {} {}x{} could not be imported: {}", a_name, a_width, a_height, static_cast<int>(import));
			return nullptr;
		}
		return texture;
	}

	bool ModelWorker::RunBetweenQueues(const std::function<bool(ID3D12GraphicsCommandList*)>& a_record, std::shared_ptr<const void> a_keepAlive)
	{
		const auto graph = RenderGraph::Engine::Native::Device();
		const auto written = NextValue(), ready = NextValue();
		if (const auto result = graph->Get().GetQueue(rhi::QueueKind::Graphics).Signal(At(written)); result != rhi::Result::Ok) {
			logger::error("[NeuralRendering] The graphics queue could not signal the model's device: {}", static_cast<int>(result));
			return false;
		}
		if (!Submit(written, ready, a_record, std::move(a_keepAlive)))
			return false;
		if (const auto result = graph->Get().GetQueue(rhi::QueueKind::Compute).Wait(At(ready)); result != rhi::Result::Ok) {
			logger::error("[NeuralRendering] The compute queue could not wait for the model: {}", static_cast<int>(result));
			return false;
		}
		return true;
	}

	bool ModelWorker::Submit(std::uint64_t a_wait, std::uint64_t a_signal, const std::function<bool(ID3D12GraphicsCommandList*)>& a_record, std::shared_ptr<const void> a_keepAlive)
	{
		auto& context = commands[cursor];
		if (!WaitFor(context.value))
			return false;
		context.keepAlive = std::move(a_keepAlive);
		auto result = context.allocator->Reset();
		if (SUCCEEDED(result))
			result = context.list->Reset(context.allocator.get(), nullptr);
		if (FAILED(result)) {
			logger::error("[NeuralRendering] The model's command list could not be reset: {:#010x}", static_cast<std::uint32_t>(result));
			return false;
		}
		const bool recorded = a_record(context.list.get());
		result = context.list->Close();
		// The graph's queue may already wait for a_signal, so it is signalled whether or not the commands run.
		const auto waited = queue->Wait(fence.get(), a_wait);
		const bool runs = SUCCEEDED(result) && SUCCEEDED(waited);
		if (runs) {
			ID3D12CommandList* const lists[]{ context.list.get() };
			queue->ExecuteCommandLists(1, lists);
		}
		const auto signalled = queue->Signal(fence.get(), a_signal);
		if (FAILED(result) || FAILED(waited) || FAILED(signalled)) {
			const auto first = FAILED(result) ? result : FAILED(waited) ? waited :
			                                                              signalled;
			logger::error("[NeuralRendering] The model's submission failed: {:#010x}", static_cast<std::uint32_t>(first));
			return false;
		}
		context.value = submitted = a_signal;
		cursor = (cursor + 1) % commands.size();
		return recorded;
	}

	bool ModelWorker::WaitFor(std::uint64_t a_value)
	{
		if (!a_value || fence->GetCompletedValue() >= a_value)
			return true;
		if (FAILED(fence->SetEventOnCompletion(a_value, event.get())))
			return false;
		// An earlier wait that timed out can still signal the event, so the fence is read after each wake.
		const ULONGLONG deadline = GetTickCount64() + kFenceTimeoutMs;
		do {
			const ULONGLONG now = GetTickCount64();
			if (WaitForSingleObject(event.get(), now < deadline ? static_cast<DWORD>(deadline - now) : 0) != WAIT_OBJECT_0) {
				logger::error("[NeuralRendering] The model's device did not finish in {} ms", kFenceTimeoutMs);
				return false;
			}
		} while (fence->GetCompletedValue() < a_value);
		return true;
	}
}
