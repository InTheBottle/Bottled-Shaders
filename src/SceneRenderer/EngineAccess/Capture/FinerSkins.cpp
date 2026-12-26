#include "SceneRenderer/EngineAccess/Capture/FinerSkins.h"

#include "RenderGraph/FrameAnchors.h"
#include "SceneRenderer/EngineAccess/Capture/LoadedCapture.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "SceneRenderer/EngineAccess/EngineReleases.h"
#include "SceneRenderer/EngineAccess/LiveReads.h"
#include "SceneRenderer/EngineAccess/SkinFiner.h"
#include "SceneRenderer/EngineAccess/SkinMesh.h"
#include "Snapshot/Holders.h"

#include <ankerl/unordered_dense.h>

#include <atomic>
#include <cmath>
#include <mutex>
#include <thread>
#include <utility>

namespace SceneRenderer::FinerSkins
{
	namespace
	{
		constexpr std::uint32_t kMaxPieces = 8;
		constexpr float kCoarserBelow = 0.4f;  // of the split a skin has, so one at the border does not switch back and forth
		constexpr std::uint32_t kMaxRuleVertices = 8192;

		using Weights = std::shared_ptr<const std::vector<std::uint8_t>>;

		struct Job
		{
			const void* set = nullptr;  // compared only
			std::shared_ptr<const SkinMesh> own;
			SkinFiner::Mesh mesh;
			Weights weights;
			std::uint32_t split = 1;
			std::shared_ptr<const SkinMesh> made;
		};

		/** @brief A skin asked for, by its own mesh. */
		struct Skin
		{
			std::weak_ptr<const SkinMesh> own;
			Weights weights;
			float edge = 0.0f;
			std::uint32_t split = 1;                      // of the mesh asked for last
			std::vector<const RE::BSGeometry*> captured;  // since the set's mesh changed. Compared only
		};

		// Main thread, apart from the wanted list. Lives as long as the process: at its end nothing may release engine objects.
		struct State
		{
			std::mutex lock;
			std::vector<Wanted> wanted;
			std::atomic<std::uint32_t> held{ 0 };
			ankerl::unordered_dense::map<const SkinMesh*, Skin> skins;
			std::vector<Job> jobs;  // the worker's while working
			std::atomic<bool> working{ false };
			std::jthread worker;
		};
		State& Get()
		{
			static auto* state = new State;
			return *state;
		}

		std::atomic<SpacingRule> spacingRule{ nullptr };

		void Release(std::vector<Wanted>&& a_wanted)
		{
			for (auto& item : a_wanted)
				for (auto& geometry : item.geometries)
					EngineReleases::Release(RE::NiPointer<RE::NiRefObject>(std::move(geometry)));
			a_wanted.clear();
		}

		std::vector<Wanted> Take()
		{
			auto& state = Get();
			const std::scoped_lock guard(state.lock);
			state.held.store(0, std::memory_order_relaxed);
			return std::exchange(state.wanted, {});
		}

		[[maybe_unused]] const bool holder = Snapshot::Holders::Register({ .name = "DCLF.FinerSkins.Wanted", .bound = Snapshot::Holders::Bound::World, .side = Snapshot::Holders::Side::Any, .count = [] { return Snapshot::Holders::Count{ .items = Get().held.load(std::memory_order_relaxed) }; }, .holds = "a skin the frame wants drawn with smaller triangles, until the next update", .end = [] { Release(Take()); }, .endSide = Snapshot::Holders::Side::Game });

		void Recapture(const RE::BSGeometry& a_geometry)
		{
			LoadedCapture::NoteWrite(&a_geometry);
			if (SceneCapture::InWorld(&a_geometry))
				Scene::PushGeometryUpdate(&a_geometry, SceneCapture::GeometryRecord::kSkin | SceneCapture::GeometryRecord::kRenderer);
		}

		/** @brief The split a skin whose edges want a_pieces takes, a power of two. */
		std::uint32_t SplitOf(float a_pieces, std::uint32_t a_now)
		{
			std::uint32_t split = 1;
			while (split < kMaxPieces && static_cast<float>(split) < a_pieces)
				split *= 2;
			return split < a_now && a_pieces > kCoarserBelow * static_cast<float>(a_now) ? a_now : split;
		}

		void Finish(State& a_state)
		{
			if (a_state.working.load(std::memory_order_acquire) || a_state.jobs.empty())
				return;
			a_state.worker.join();
			for (auto& job : a_state.jobs) {
				const auto skin = a_state.skins.find(job.own.get());
				if (skin == a_state.skins.end() || skin->second.split != job.split)
					continue;
				if (job.made && SkinMesh::Give(job.set, *job.own, std::move(job.made)))
					skin->second.captured.clear();
			}
			a_state.jobs.clear();
		}

		void CheckOne(State& a_state, const Wanted& a_wanted, std::vector<Job>& a_jobs, bool a_idle)
		{
			const auto* geometry = a_wanted.geometries.front().get();
			const auto* instance = geometry->GetGeometryRuntimeData().skinInstance.get();
			const auto* set = instance ? instance->skinPartition.get() : nullptr;
			if (!set)
				return;
			const auto own = SkinMesh::CaptureOwn(*geometry, *set);
			if (!own || own->Refusal() || !a_wanted.weights || a_wanted.weights->size() != own->VertexCount())
				return;
			auto& skin = a_state.skins[own.get()];
			if (skin.own.lock() != own || skin.weights != a_wanted.weights) {
				if (a_wanted.pieces <= 0.0f || !a_idle)
					return;
				const auto mesh = SkinMesh::CopyOf(*set, *own);
				skin = { .own = own, .weights = a_wanted.weights, .edge = mesh ? SkinFiner::Measure(*mesh, *a_wanted.weights).mean : 0.0f };
				if (SkinMesh::Give(set, *own, nullptr))
					skin.captured.clear();
			}

			const auto split = SplitOf(skin.edge * a_wanted.pieces, skin.split);
			if (split != skin.split) {
				if (split == 1) {
					skin.split = 1;
					if (SkinMesh::Give(set, *own, nullptr))
						skin.captured.clear();
				} else if (a_idle) {
					if (auto mesh = SkinMesh::CopyOf(*set, *own)) {
						skin.split = split;
						a_jobs.push_back({ .set = set, .own = own, .mesh = std::move(*mesh), .weights = a_wanted.weights, .split = split });
					}
				}
			}

			for (const auto& drawn : a_wanted.geometries) {
				if (std::ranges::find(skin.captured, drawn.get()) != skin.captured.end())
					continue;
				skin.captured.push_back(drawn.get());
				Recapture(*drawn);
			}
		}
	}

	void Want(std::vector<Wanted>&& a_wanted)
	{
		std::erase_if(a_wanted, [](const Wanted& a_item) { return a_item.geometries.empty(); });
		auto& state = Get();
		std::vector<Wanted> replaced;
		{
			const std::scoped_lock guard(state.lock);
			state.held.store(static_cast<std::uint32_t>(a_wanted.size()), std::memory_order_relaxed);
			replaced = std::exchange(state.wanted, std::move(a_wanted));
		}
		Release(std::move(replaced));
	}

	void Check()
	{
		if (!::FrameAnchors::IsMainThread())
			return;
		auto& state = Get();
		Finish(state);
		auto wanted = Take();
		if (wanted.empty())
			return;
		// The engine's skin writers and RaceMenu's stores run on this thread, so these reads are a write point's.
		const Engine::LiveReads::HookScope hook;
		std::erase_if(state.skins, [](const auto& a_item) { return a_item.second.own.expired(); });
		const bool idle = !state.working.load(std::memory_order_acquire) && state.jobs.empty();
		std::vector<Job> jobs;
		for (const auto& item : wanted)
			CheckOne(state, item, jobs, idle);
		Release(std::move(wanted));
		if (jobs.empty())
			return;
		state.jobs = std::move(jobs);
		state.working.store(true, std::memory_order_release);
		state.worker = std::jthread([&state] {
			for (auto& job : state.jobs)
				if (auto finer = SkinFiner::Split(job.mesh, *job.weights, job.split))
					job.made = SkinMesh::MakeFiner(*job.own, std::move(*finer));
			state.working.store(false, std::memory_order_release);
		});
	}

	void SetSpacingRule(SpacingRule a_rule) { spacingRule.store(a_rule, std::memory_order_release); }

	std::shared_ptr<const SkinMesh> AtCapture(const RE::BSGeometry& a_geometry, const RE::NiSkinPartition& a_partition, std::shared_ptr<const SkinMesh> a_mesh)
	{
		const auto rule = spacingRule.load(std::memory_order_acquire);
		const float spacing = rule && a_mesh && !a_mesh->Refusal() ? rule(a_geometry) : 0.0f;
		if (spacing <= 0.0f)
			return a_mesh;
		const auto own = SkinMesh::CaptureOwn(a_geometry, a_partition);
		if (a_mesh != own)
			return a_mesh;
		const auto mesh = SkinMesh::CopyOf(a_partition, *own);
		if (!mesh)
			return a_mesh;
		const float pieces = std::ceil(SkinFiner::Measure(*mesh, {}).longest * a_geometry.world.scale / spacing);
		if (!(pieces > 1.0f))
			return a_mesh;
		auto split = SkinFiner::Split(*mesh, {}, static_cast<std::uint32_t>(std::min(pieces, static_cast<float>(SkinFiner::kMaxSplit))), kMaxRuleVertices);
		auto finer = split ? SkinMesh::MakeFiner(*own, std::move(*split)) : nullptr;
		if (!finer)
			return a_mesh;
		(void)SkinMesh::Give(&a_partition, *own, finer);
		return finer;
	}
}
