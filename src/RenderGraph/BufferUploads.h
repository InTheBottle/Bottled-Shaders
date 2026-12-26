#pragma once

#include "RenderGraph/FrameAnchors.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace GraphResources
{
	class Resource;
}

namespace RenderGraph
{
	/**
	 * @brief CPU writes into graph buffers, copied by one pass of a frame anchor client.
	 *
	 * The client writes ranges in its commit, then commits them. The pass copies them before anything after it in the frame reads the
	 * buffers. Nothing is kept: when a stage was dropped (Dropped), the owner writes what it still needs again. Render thread.
	 */
	class BufferUploads
	{
	public:
		struct Batch;

		/** @brief a_targets stay alive as long as this does. A versioned one is written through its slot. */
		static std::shared_ptr<BufferUploads> Create(std::string a_area, std::vector<const GraphResources::Resource*> a_targets);
		~BufferUploads();

		/** @brief Copies a_bytes in, for a_offset of target a_target of Create's list. Both are multiples of 4. */
		void Write(std::uint32_t a_target, std::uint64_t a_offset, const void* a_data, std::uint64_t a_bytes);
		/** @brief Zeros in place of data. */
		void Zero(std::uint32_t a_target, std::uint64_t a_offset, std::uint64_t a_bytes);
		/** @brief The bytes written since the last commit. */
		std::uint64_t Bytes() const { return data.size(); }

		/** @brief The copy pass. */
		FrameAnchors::PassDesc Pass(std::string a_name, FrameAnchors::Anchor a_anchor, std::int32_t a_order) const;
		/** @brief At the end of the client's commit. */
		void Commit();
		/** @brief The client's executed callback. */
		void Executed() { waiting = false; }
		/** @brief Drops what was written, and Dropped with it. */
		void Forget();
		/** @brief Whether the last batch committed was never submitted. */
		bool Dropped() const { return waiting; }

	private:
		struct Copy
		{
			std::uint32_t target = 0;
			std::uint64_t to = 0;
			std::uint64_t from = 0;
			std::uint64_t bytes = 0;
		};
		struct Slots;

		BufferUploads() = default;
		std::byte* Append(std::uint32_t a_target, std::uint64_t a_offset, std::uint64_t a_bytes);

		std::string area;
		std::vector<const GraphResources::Resource*> targets;
		std::shared_ptr<const Slots> slots;
		std::vector<Copy> copies;
		std::vector<std::byte> data;
		bool waiting = false;
	};
}
