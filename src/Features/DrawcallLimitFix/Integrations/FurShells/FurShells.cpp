#include "Features/DrawcallLimitFix/Integrations/FurShells/FurShells.h"

#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/FurShells.h"
#include "Globals.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Runtime/KeptState.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace DCLF::Integrations::FurShells
{
	namespace
	{
		constexpr std::uint64_t kReuseKicks = 64;  // no frame in flight names a row or a descriptor let go this long ago
		constexpr std::size_t kMaxRows = 1u << 16;  // PackShell's field

		struct TextureBinding
		{
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			GpuTextures::Binding binding;
			bool asked = false;
			bool failed = false;
			std::uint64_t used = 0;
		};

		struct RowEntry
		{
			Api::FurMaterial material;
			std::uint32_t users = 0;
			std::uint64_t freedAt = 0;
			ShellRow sent;
		};

		// Any thread, under the lock.
		struct RowTable
		{
			std::mutex lock;
			std::vector<RowEntry> rows = std::vector<RowEntry>(1);  // row 0 has no shells
			std::vector<std::uint32_t> free;
			std::uint64_t kicks = 0;
		};
		RowTable table;

		// Render thread, apart from the replies.
		struct TextureState
		{
			GpuTextures::Replies replies;
			std::uint64_t cookie = 1;
			std::uint32_t generation = ~0u;
			std::unordered_map<ID3D11ShaderResourceView*, TextureBinding> views;
			std::deque<std::pair<std::uint64_t, std::shared_ptr<const void>>> retired;
		};
		TextureState& Textures()
		{
			static TextureState state;
			return state;
		}

		void DrainReplies(TextureState& a_state)
		{
			a_state.replies.Drain([&](GpuTextures::Reply&& a_reply) {
				const auto it = a_reply.cookie == a_state.cookie ? a_state.views.find(a_reply.view) : a_state.views.end();
				if (it == a_state.views.end())
					return;
				it->second.asked = false;
				if (!a_reply.binding.owner) {
					it->second.failed = true;
					logger::error("[Fur Shells] A texture could not be imported, so the fur that uses it isn't drawn");
				} else if (!GpuTextures::Superseded(a_reply.binding.owner.get())) {
					if (it->second.binding.owner)
						a_state.retired.emplace_back(table.kicks, std::move(it->second.binding.owner));
					it->second.binding = std::move(a_reply.binding);
				}
			});
		}

		/** @brief The view's heap index, or kInvalid until it is imported. */
		std::uint32_t IndexOf(TextureState& a_state, const winrt::com_ptr<ID3D11ShaderResourceView>& a_view)
		{
			auto& entry = a_state.views[a_view.get()];
			if (!entry.view)
				entry.view = a_view;
			entry.used = table.kicks;
			const bool bound = static_cast<bool>(entry.binding);
			if (!entry.asked && !entry.failed && (!bound || GpuTextures::Superseded(entry.binding.owner.get()))) {
				entry.asked = true;
				GpuTextures::Get().Request(a_view.get(), GpuTextures::Tag(GpuTextures::Source::Feature), a_state.replies, a_state.cookie);
			}
			return entry.binding.index;
		}

		ShellRow RowOf(TextureState& a_state, const Api::FurMaterial& a_material)
		{
			ShellRow row{ .length = a_material.length, .droop = a_material.droop, .rootThreshold = a_material.rootThreshold, .tipThreshold = a_material.tipThreshold, .rootDarkening = a_material.rootDarkening, .shellColor = a_material.shellColor, .shellEncoding = a_material.shellEncoding, .fadeStart = a_material.fadeStart, .fadeEnd = a_material.fadeEnd, .flags = a_material.flags };
			const std::uint32_t shells = IndexOf(a_state, a_material.shells);
			const std::uint32_t normals = a_material.normals ? IndexOf(a_state, a_material.normals) : 0u;
			if (shells != GpuTextures::kInvalid && normals != GpuTextures::kInvalid) {
				row.shellCount = a_material.shellCount;
				row.shellTexture = shells;
				row.normalTexture = normals;
			}
			return row;
		}

		Api::FrameRowSetId rowSet;  // install

		struct RowInput
		{
			std::vector<std::pair<std::uint32_t, ShellRow>> rows;
			std::uint32_t count = 0;
		};
		std::atomic<std::uint32_t> rowCount{ 0 };
		// The producers run one at a time in frame order.
		KeptWholeArray<ShellRow> producedRows;

		Api::FrameValueInput Kick(const Api::FrameRowSetKick&)
		{
			auto& textures = Textures();
			auto input = std::make_shared<RowInput>();
			{
				const std::scoped_lock hold(table.lock);
				++table.kicks;
				if (const auto generation = GpuTextures::Get().Generation(); std::exchange(textures.generation, generation) != generation) {
					++textures.cookie;
					textures.views.clear();
					textures.retired.clear();
				}
				DrainReplies(textures);
				for (std::uint32_t r = 1; r < table.rows.size(); ++r) {
					auto& entry = table.rows[r];
					if (!entry.users) {
						if (entry.freedAt && table.kicks - entry.freedAt > kReuseKicks) {
							entry.freedAt = 0;
							entry.material = {};
							table.free.push_back(r);
						}
						continue;
					}
					if (const auto row = RowOf(textures, entry.material); std::memcmp(&row, &entry.sent, sizeof(row)) != 0) {
						entry.sent = row;
						input->rows.emplace_back(r, row);
					}
				}
				std::erase_if(textures.views, [&](auto& a_item) {
					if (a_item.second.asked || table.kicks - a_item.second.used <= kReuseKicks)
						return false;
					return true;
				});
				while (!textures.retired.empty() && table.kicks - textures.retired.front().first > kReuseKicks)
					textures.retired.pop_front();
				input->count = static_cast<std::uint32_t>(table.rows.size());
			}
			rowCount.store(input->count, std::memory_order_release);
			return { std::shared_ptr<const RowInput>(std::move(input)) };
		}

		void Sample(Api::FrameRowSetProducer& a_producer)
		{
			a_producer.BeginBuild(producedRows);
			auto& rows = producedRows.Mutable();
			const auto* input = a_producer.Input<RowInput>();
			if (!input)
				return;
			if (const std::size_t first = rows.size(); first < input->count) {
				rows.resize(input->count);
				producedRows.MarkRange(first, input->count - first);
			}
			for (const auto& [at, row] : input->rows) {
				if (at >= rows.size())
					continue;
				rows[at] = row;
				producedRows.Mark(at);
			}
		}

		void Send(Api::FrameRowSetProducer& a_producer)
		{
			a_producer.Send(producedRows);
		}

		void Select(Api::FrameBindingSelect& a_select)
		{
			if (a_select.renderThread)
				a_select.index = FrameValues::Get().RowSetIndex(rowSet);
		}

		void Install(Api::InstallContext& a_context)
		{
			rowSet = a_context.RegisterFrameRowSet({ .name = "fur shells", .stride = sizeof(ShellRow), .kick = &Kick, .sample = &Sample, .send = &Send, .require = [](const Api::FrameRowSetRequirements& a_requirements) -> std::uint64_t { return a_requirements.posted; }, .postRows = [] { return rowCount.load(std::memory_order_acquire); } });
			a_context.RegisterFrameBinding({ .name = "fur shells SRV", .textureRegister = kRowsRegister, .select = &Select, .vertex = true });
		}
	}

	std::uint32_t AcquireRow(const Api::FurMaterial& a_material)
	{
		const std::scoped_lock hold(table.lock);
		for (std::uint32_t r = 1; r < table.rows.size(); ++r)
			if (table.rows[r].users && table.rows[r].material == a_material) {
				++table.rows[r].users;
				return r;
			}
		std::uint32_t row = 0;
		if (!table.free.empty()) {
			row = table.free.back();
			table.free.pop_back();
		} else if (table.rows.size() < kMaxRows) {
			row = static_cast<std::uint32_t>(table.rows.size());
			table.rows.emplace_back();
		} else {
			return 0;
		}
		table.rows[row].material = a_material;
		table.rows[row].users = 1;
		return row;
	}

	void ReleaseRow(std::uint32_t a_row)
	{
		const std::scoped_lock hold(table.lock);
		if (a_row && a_row < table.rows.size() && table.rows[a_row].users && --table.rows[a_row].users == 0)
			table.rows[a_row].freedAt = table.kicks + 1;
	}

	Api::Feature Integration()
	{
		return { .name = "fur shells", .install = &Install, .status = [] { return FeatureStatus(globals::features::furShells); } };
	}
}
