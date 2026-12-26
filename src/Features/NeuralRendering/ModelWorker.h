#pragma once

#include <rhi.h>

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <Windows.h>
#include <d3d12.h>
#include <winrt/base.h>

/**
 * @brief The model's own D3D12 device beside a Vulkan render graph, since Feature 18 has only a D3D12 entry point.
 *
 * The textures are made on this device and imported into the graph's, and one shared fence orders both queues. One thread at a time.
 */
namespace NeuralRenderingNGX
{
	/** @brief A texture both devices see. Between submissions it rests in the common layout. */
	struct SharedTexture
	{
		winrt::com_ptr<ID3D12Resource> d3d12;
		rhi::ResourcePtr graph;
		std::uint32_t width = 0, height = 0;
	};

	class ModelWorker
	{
	public:
		/** @brief Null, logged with the cause, when the device or the graph's import refuses. */
		static std::unique_ptr<ModelWorker> Create();
		~ModelWorker();
		ModelWorker(const ModelWorker&) = delete;
		ModelWorker& operator=(const ModelWorker&) = delete;

		ID3D12Device* Device() const { return device.get(); }

		/** @brief Null, logged, when a side refuses. a_written: the model writes it. */
		std::shared_ptr<const SharedTexture> MakeTexture(std::uint32_t a_width, std::uint32_t a_height, DXGI_FORMAT a_format, bool a_written, const char* a_name) const;

		/** @brief The shared fence's next value. */
		std::uint64_t NextValue() { return ++lastValue; }
		rhi::TimelinePoint At(std::uint64_t a_value) const { return { timeline->GetHandle(), a_value }; }

		/** @brief Runs a_record's commands once the fence reaches a_wait, then signals a_signal. False, logged, on failure. a_keepAlive is held until they are done. */
		bool Submit(std::uint64_t a_wait, std::uint64_t a_signal, const std::function<bool(ID3D12GraphicsCommandList*)>& a_record, std::shared_ptr<const void> a_keepAlive = {});

		/**
		 * @brief Runs a_record's commands after everything submitted to the graph's graphics queue so far, and before the next submission
		 * to its compute queue. For the thread that submits to both. False, logged, on failure: the compute queue then waits for nothing.
		 */
		bool RunBetweenQueues(const std::function<bool(ID3D12GraphicsCommandList*)>& a_record, std::shared_ptr<const void> a_keepAlive);

		/** @brief Waits for every submission. False after two seconds. */
		bool WaitForIdle() { return WaitFor(submitted); }

	private:
		ModelWorker() = default;
		bool Make(std::string& a_why);
		bool WaitFor(std::uint64_t a_value);

		struct Commands
		{
			winrt::com_ptr<ID3D12CommandAllocator> allocator;
			winrt::com_ptr<ID3D12GraphicsCommandList> list;
			std::uint64_t value = 0;
			std::shared_ptr<const void> keepAlive;
		};

		winrt::com_ptr<ID3D12Device> device;
		winrt::com_ptr<ID3D12CommandQueue> queue;
		winrt::com_ptr<ID3D12Fence> fence;
		rhi::TimelinePtr timeline;
		winrt::handle event;
		std::array<Commands, 3> commands;
		std::size_t cursor = 0;
		std::uint64_t lastValue = 0, submitted = 0;
	};
}
