#pragma once

#include "RenderGraph/FrameAnchors.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace org
{
	class Resource;
}

namespace RenderGraph
{
	/**
	 * @brief CPU writes into persistent graph textures, copied by one pass of a frame anchor client.
	 *
	 * Any thread queues boxes of uncompressed texels. The client's commit stages them in order, up to a budget a run, and the pass copies
	 * them before anything after it in the frame reads the textures. A batch whose stage was dropped is staged again.
	 */
	class TextureUploads
	{
	public:
		/** @brief A box of one subresource of target a_target of Create's list. */
		struct Region
		{
			std::uint32_t target = 0, mip = 0, slice = 0;
			std::uint32_t x = 0, y = 0, width = 0, height = 0;
		};

		struct Batch;

		static constexpr std::uint64_t kBytesPerRun = 24ull << 20;

		static std::shared_ptr<TextureUploads> Create(std::string a_area, std::vector<std::shared_ptr<org::Resource>> a_targets);
		~TextureUploads();

		/** @brief Copies the texels in. Any thread. Returns the write's number for Done. */
		std::uint64_t Queue(const Region& a_region, const void* a_texels, std::uint32_t a_rowPitch, std::uint32_t a_texelBytes);
		/** @brief Whether write a_number was submitted. Any thread. */
		bool Done(std::uint64_t a_number) const;
		/** @brief Whether anything waits for a commit. Any thread. */
		bool Pending() const;

		/** @brief The copy pass. */
		FrameAnchors::PassDesc Pass(std::string a_name, FrameAnchors::Anchor a_anchor, std::int32_t a_order) const;
		/** @brief The client's commit. */
		void Commit();
		/** @brief The client's executed callback. */
		void Executed();

	private:
		struct Write
		{
			Region region;
			std::uint32_t rowBytes = 0;
			std::uint64_t number = 0;
			std::vector<std::byte> texels;
		};
		struct Slots;

		TextureUploads() = default;

		std::string area;
		std::vector<std::shared_ptr<org::Resource>> targets;
		std::shared_ptr<const Slots> slots;
		mutable std::mutex lock;
		std::vector<Write> pending;
		std::vector<Write> staged;  // committed and not yet submitted
		std::uint64_t queued = 0;
		std::uint64_t submitted = 0;
	};
}
