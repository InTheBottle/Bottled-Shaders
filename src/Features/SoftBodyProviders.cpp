#define CS_VERTEX_DEFORMATION_EXPORT
#include "SoftBodyProviders.h"
#undef CS_VERTEX_DEFORMATION_EXPORT

#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "EnginePorts/Tripwire/GuestDevice.h"
#include "Utils/D3D.h"

#include <intrin.h>

#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace
{
	using SoftBodyProviders::Publication;
	using SoftBodyProviders::Shape;
	using SoftBodyProviders::Surfaces;

	struct SurfaceEntry
	{
		uint32_t generation;
		std::shared_ptr<const Surfaces> surfaces;
	};

	using SurfaceCache = std::unordered_map<const void*, SurfaceEntry>;

	namespace Tripwire = RenderGraph::Engine::Tripwire;

	/** @brief A range of a provider's buffer on its way to the CPU, and what it fills there. */
	struct BufferRead
	{
		winrt::com_ptr<ID3D11Buffer> staging;
		std::shared_ptr<SoftBodyProviders::VertexRecords> vertices;
		std::shared_ptr<SoftBodyProviders::ContactRecords> contacts;  // when vertices is null
		bool done = false;
	};

	/** @brief A frame whose records are in the provider's buffers. It is published once they are here. */
	struct PendingPublication
	{
		std::shared_ptr<const Publication> publication;
		std::vector<BufferRead> reads;
		const void* caller = nullptr;  // the provider's code
	};

	constexpr size_t kMaxPending = 8;

	/** @brief Copies the ranges a frame names in its provider's name, so they run after the work it recorded (ForeignDraws::OrderedWork). */
	class BufferReads
	{
	public:
		explicit BufferReads(const void* a_caller) :
			caller(a_caller) {}

		bool Available() const { return Tripwire::ForeignDraws::NativeDevice(caller) && Tripwire::EngineContext(); }

		std::shared_ptr<const SoftBodyProviders::VertexRecords> Vertices(ID3D11Buffer* a_buffer, uint32_t a_first, uint32_t a_count)
		{
			const auto* read = Read(a_buffer, a_first, a_count, sizeof(CSVertexDeformationVertex));
			return read ? read->vertices : nullptr;
		}
		std::shared_ptr<const SoftBodyProviders::ContactRecords> Contacts(ID3D11Buffer* a_buffer, uint32_t a_first, uint32_t a_count)
		{
			const auto* read = Read(a_buffer, a_first, a_count, sizeof(uint32_t));
			return read ? read->contacts : nullptr;
		}

		std::vector<BufferRead> reads;

	private:
		const BufferRead* Read(ID3D11Buffer* a_buffer, uint32_t a_first, uint32_t a_count, uint32_t a_stride)
		{
			const auto [it, added] = ranges.try_emplace({ a_buffer, a_first, a_count, a_stride }, reads.size());
			if (!added)
				return &reads[it->second];
			auto* const device = Tripwire::ForeignDraws::NativeDevice(caller);
			auto* const context = Tripwire::EngineContext();
			winrt::com_ptr<ID3D11Device> owner;
			a_buffer->GetDevice(owner.put());
			D3D11_BUFFER_DESC desc{};
			a_buffer->GetDesc(&desc);
			if (!device || !context || owner.get() != device || !(desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) || desc.StructureByteStride != a_stride ||
				(static_cast<uint64_t>(a_first) + a_count) * a_stride > desc.ByteWidth) {
				ranges.erase(it);
				return nullptr;
			}

			const Tripwire::ForeignDraws::OuterCaller outer(caller);
			const D3D11_BUFFER_DESC staging{ .ByteWidth = a_count * a_stride, .Usage = D3D11_USAGE_STAGING, .CPUAccessFlags = D3D11_CPU_ACCESS_READ };
			BufferRead read;
			if (FAILED(device->CreateBuffer(&staging, nullptr, read.staging.put()))) {
				ranges.erase(it);
				return nullptr;
			}
			Util::SetResourceName(read.staging.get(), "SoftBody::ProviderReadback");
			const D3D11_BOX range{ a_first * a_stride, 0, 0, (a_first + a_count) * a_stride, 1, 1 };
			context->CopySubresourceRegion(read.staging.get(), 0, 0, 0, 0, a_buffer, 0, &range);
			if (a_stride == sizeof(CSVertexDeformationVertex))
				read.vertices = std::make_shared<SoftBodyProviders::VertexRecords>(a_count);
			else
				read.contacts = std::make_shared<SoftBodyProviders::ContactRecords>(a_count);
			return &reads.emplace_back(std::move(read));
		}

		const void* caller;
		std::map<std::tuple<ID3D11Buffer*, uint32_t, uint32_t, uint32_t>, size_t> ranges;
	};

	/** @brief Render thread. Whether every range of a_pending is here, without waiting. */
	bool Finish(PendingPublication& a_pending)
	{
		auto* const context = Tripwire::EngineContext();
		if (!context)
			return false;
		const Tripwire::ForeignDraws::OuterCaller outer(a_pending.caller);
		for (auto& read : a_pending.reads) {
			if (read.done)
				continue;
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(context->Map(read.staging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)))
				return false;
			if (read.vertices) {
				std::memcpy(read.vertices->data(), mapped.pData, read.vertices->size() * sizeof(CSVertexDeformationVertex));
			} else {
				const auto* words = static_cast<const uint32_t*>(mapped.pData);
				for (auto& contact : *read.contacts)
					std::memcpy(&contact, words++, sizeof(contact));
			}
			context->Unmap(read.staging.get(), 0);
			read.done = true;
		}
		return true;
	}

	template <class T>
	using RecordCopies = std::unordered_map<const T*, std::shared_ptr<const std::vector<T>>>;

	struct PublicationCopies
	{
		RecordCopies<CSVertexDeformationVertex> vertices;
		RecordCopies<CSVertexDeformationContact> contacts;
	};

	template <class T>
	std::shared_ptr<const std::vector<T>> CopyRecords(RecordCopies<T>& a_copies, const T* a_records, uint32_t a_count)
	{
		auto& copy = a_copies[a_records];
		if (!copy || copy->size() != a_count)
			copy = std::make_shared<const std::vector<T>>(a_records, a_records + a_count);
		return copy;
	}

	struct Provider
	{
		CSVertexDeformationRenderFrame callback = nullptr;
		void* userData = nullptr;
		std::shared_ptr<const Publication> publication;
		std::shared_ptr<const SurfaceCache> surfaces;
		std::deque<std::shared_ptr<PendingPublication>> pending;  // newer than publication, oldest first
		uint64_t published = 0;
		uint64_t sampled = 0;
		bool retiring = false;
		bool runningCallback = false;
	};

	struct Registry
	{
		std::mutex mutex;
		std::condition_variable callbackDone;
		std::map<CSVertexDeformationProvider, std::shared_ptr<Provider>> providers;
		std::optional<uint64_t> lastRenderFrame;
		CSVertexDeformationProvider nextProvider = 1;
		bool ready = false;
	};

	Registry& registry = *new Registry;  // never destroyed: it can hold D3D11 buffers at exit
	thread_local bool inProviderCallback = false;

	CSVertexDeformationResult CopyShape(const CSVertexDeformationShape& a_input, Shape& a_shape, PublicationCopies& a_copies, BufferReads& a_reads)
	{
		const bool rest = (a_input.flags & CS_VERTEX_DEFORMATION_SHAPE_REST) != 0;
		const uint32_t count = a_input.vertex_count;
		if (!count || count > UINT32_MAX / sizeof(CSVertexDeformationVertex) ||
			(!a_input.gpu_vertices && (a_input.gpu_contacts || a_input.first_vertex)) || (!a_input.gpu_contacts && a_input.first_contact) ||
			(a_input.gpu_vertices && (a_input.vertices || a_input.contacts)) ||
			(rest && (a_input.vertices || a_input.gpu_vertices || a_input.contacts)) || (!rest && !a_input.vertices && !a_input.gpu_vertices))
			return CS_VERTEX_DEFORMATION_INVALID_ARGUMENT;
		if (a_input.gpu_vertices && !a_reads.Available())
			return CS_VERTEX_DEFORMATION_NOT_READY;

		a_shape.geometry = a_input.geometry;
		a_shape.vertexBuffer = a_input.vertex_buffer;
		a_shape.generation = a_input.generation;
		a_shape.vertexCount = count;
		a_shape.rest = rest;

		if (a_input.vertices)
			a_shape.vertices = CopyRecords(a_copies.vertices, a_input.vertices, count);
		if (a_input.contacts)
			a_shape.contacts = CopyRecords(a_copies.contacts, a_input.contacts, count);
		if (a_input.gpu_vertices) {
			a_shape.vertices = a_reads.Vertices(a_input.gpu_vertices, a_input.first_vertex, count);
			if (a_input.gpu_contacts)
				a_shape.contacts = a_reads.Contacts(a_input.gpu_contacts, a_input.first_contact, count);
			if (!a_shape.vertices || (a_input.gpu_contacts && !a_shape.contacts))
				return CS_VERTEX_DEFORMATION_INVALID_ARGUMENT;
		}
		return CS_VERTEX_DEFORMATION_OK;
	}

	std::shared_ptr<const Surfaces> SurfacesOf(const CSVertexDeformationShape& a_input, const SurfaceCache* a_previous)
	{
		if (a_previous) {
			const auto found = a_previous->find(a_input.geometry);
			if (found != a_previous->end() && found->second.generation == a_input.generation && found->second.surfaces->records.size() == a_input.vertex_count)
				return found->second.surfaces;
		}
		auto surfaces = std::make_shared<Surfaces>();
		surfaces->records.assign(a_input.surfaces, a_input.surfaces + a_input.vertex_count);
		std::vector<uint8_t> curves(a_input.vertex_count);
		std::ranges::transform(surfaces->records, curves.begin(), &CSVertexDeformationSurface::curve);
		if (std::ranges::any_of(curves, [](uint8_t a_curve) { return a_curve != 0; }))
			surfaces->curves = std::make_shared<const std::vector<uint8_t>>(std::move(curves));
		return surfaces;
	}

	CSVertexDeformationResult CS_VERTEX_DEFORMATION_CALL RegisterProvider(const CSVertexDeformationProviderDesc* a_desc, CSVertexDeformationProvider* a_provider) noexcept
	try {
		if (!a_desc || a_desc->struct_size < sizeof(*a_desc) || a_desc->reserved || !a_provider)
			return CS_VERTEX_DEFORMATION_INVALID_ARGUMENT;

		auto provider = std::make_shared<Provider>();
		provider->callback = a_desc->render_frame;
		provider->userData = a_desc->user_data;
		std::lock_guard lock(registry.mutex);
		if (!registry.nextProvider)
			return CS_VERTEX_DEFORMATION_ERROR;
		const auto handle = registry.nextProvider;
		registry.providers.emplace(handle, std::move(provider));
		++registry.nextProvider;
		*a_provider = handle;
		return CS_VERTEX_DEFORMATION_OK;
	} catch (...) {
		return CS_VERTEX_DEFORMATION_ERROR;
	}

	CSVertexDeformationResult CS_VERTEX_DEFORMATION_CALL PublishFrame(CSVertexDeformationProvider a_provider, const CSVertexDeformationFrame* a_frame) noexcept
	try {
		if (!a_frame || a_frame->struct_size < sizeof(*a_frame) || !a_frame->serial || (a_frame->shape_count && !a_frame->shapes))
			return CS_VERTEX_DEFORMATION_INVALID_ARGUMENT;

		std::shared_ptr<Provider> provider;
		std::shared_ptr<const SurfaceCache> previousSurfaces;
		{
			std::lock_guard lock(registry.mutex);
			const auto it = registry.providers.find(a_provider);
			if (it == registry.providers.end() || it->second->retiring)
				return CS_VERTEX_DEFORMATION_UNKNOWN_PROVIDER;
			provider = it->second;
			if (a_frame->serial <= provider->published)
				return CS_VERTEX_DEFORMATION_STALE_SERIAL;
			previousSurfaces = provider->surfaces;
		}

		auto publication = std::make_shared<Publication>();
		publication->provider = a_provider;
		publication->serial = a_frame->serial;
		publication->shapes.reserve(a_frame->shape_count);
		PublicationCopies copies;
		BufferReads reads(_ReturnAddress());
		auto surfaces = std::make_shared<SurfaceCache>();
		std::unordered_set<const void*> seen;
		for (uint32_t i = 0; i < a_frame->shape_count; ++i) {
			const auto& input = a_frame->shapes[i];
			if (input.struct_size != sizeof(input) || !input.geometry || (input.flags & ~CS_VERTEX_DEFORMATION_SHAPE_REST))
				return CS_VERTEX_DEFORMATION_INVALID_ARGUMENT;
			if (!seen.insert(input.geometry).second)
				continue;
			auto& shape = publication->shapes.emplace_back();
			const auto result = CopyShape(input, shape, copies, reads);
			if (result != CS_VERTEX_DEFORMATION_OK)
				return result;
			if (input.surfaces) {
				shape.surfaces = SurfacesOf(input, previousSurfaces.get());
				surfaces->emplace(shape.geometry, SurfaceEntry{ shape.generation, shape.surfaces });
			}
		}

		std::lock_guard lock(registry.mutex);
		if (provider->retiring)
			return CS_VERTEX_DEFORMATION_UNKNOWN_PROVIDER;
		if (publication->serial <= provider->published)
			return CS_VERTEX_DEFORMATION_STALE_SERIAL;
		provider->published = publication->serial;
		provider->surfaces = std::move(surfaces);
		if (reads.reads.empty()) {
			provider->pending.clear();
			provider->publication = std::move(publication);
		} else {
			// The oldest stays, so frames keep arriving however slow the reads are.
			if (provider->pending.size() == kMaxPending)
				provider->pending.pop_back();
			provider->pending.push_back(std::make_shared<PendingPublication>(std::move(publication), std::move(reads.reads), _ReturnAddress()));
		}
		return CS_VERTEX_DEFORMATION_OK;
	} catch (...) {
		return CS_VERTEX_DEFORMATION_ERROR;
	}

	CSVertexDeformationResult CS_VERTEX_DEFORMATION_CALL GetStatus(CSVertexDeformationProvider a_provider, CSVertexDeformationStatus* a_status) noexcept
	try {
		if (!a_status || a_status->struct_size < sizeof(*a_status))
			return CS_VERTEX_DEFORMATION_INVALID_ARGUMENT;

		const bool gpu = BufferReads(_ReturnAddress()).Available();
		std::lock_guard lock(registry.mutex);
		const auto it = registry.providers.find(a_provider);
		if (it == registry.providers.end() || it->second->retiring)
			return CS_VERTEX_DEFORMATION_UNKNOWN_PROVIDER;
		*a_status = {
			sizeof(*a_status), registry.ready, registry.ready && gpu, 0,
			it->second->published, it->second->sampled
		};
		return CS_VERTEX_DEFORMATION_OK;
	} catch (...) {
		return CS_VERTEX_DEFORMATION_ERROR;
	}

	CSVertexDeformationResult CS_VERTEX_DEFORMATION_CALL UnregisterProvider(CSVertexDeformationProvider a_provider) noexcept
	try {
		if (inProviderCallback)
			return CS_VERTEX_DEFORMATION_IN_CALLBACK;

		std::unique_lock lock(registry.mutex);
		const auto it = registry.providers.find(a_provider);
		if (it == registry.providers.end())
			return CS_VERTEX_DEFORMATION_UNKNOWN_PROVIDER;
		const auto provider = it->second;
		provider->retiring = true;
		registry.callbackDone.wait(lock, [&provider] { return !provider->runningCallback; });
		registry.providers.erase(a_provider);
		return CS_VERTEX_DEFORMATION_OK;
	} catch (...) {
		return CS_VERTEX_DEFORMATION_ERROR;
	}

	constexpr CSVertexDeformationAPI api{
		sizeof(CSVertexDeformationAPI), CS_VERTEX_DEFORMATION_VERSION, RegisterProvider, PublishFrame, GetStatus, UnregisterProvider
	};
}

extern "C" const CSVertexDeformationAPI* CS_VERTEX_DEFORMATION_CALL CS_GetVertexDeformationAPI(uint32_t a_requestedVersion)
{
	return a_requestedVersion == api.version ? &api : nullptr;
}

void SoftBodyProviders::SetReady(bool a_ready)
{
	std::lock_guard lock(registry.mutex);
	registry.ready = a_ready;
}

void SoftBodyProviders::RunCallbacks(uint64_t a_renderFrame)
{
	std::vector<std::pair<CSVertexDeformationProvider, std::shared_ptr<Provider>>> callbacks;
	{
		std::lock_guard lock(registry.mutex);
		if (!registry.ready || registry.lastRenderFrame == a_renderFrame)
			return;
		registry.lastRenderFrame = a_renderFrame;
		for (const auto& [id, provider] : registry.providers) {
			if (provider->callback && !provider->retiring)
				callbacks.emplace_back(id, provider);
		}
	}

	for (const auto& [id, provider] : callbacks) {
		{
			std::lock_guard lock(registry.mutex);
			if (provider->retiring)
				continue;
			provider->runningCallback = true;
		}
		inProviderCallback = true;
		bool failed = false;
		try {
			const bool gpu = BufferReads(reinterpret_cast<const void*>(provider->callback)).Available();
			provider->callback(id, a_renderFrame, gpu ? Tripwire::EngineContext() : nullptr, provider->userData);
		} catch (...) {
			failed = true;
		}
		inProviderCallback = false;
		{
			std::lock_guard lock(registry.mutex);
			provider->runningCallback = false;
		}
		registry.callbackDone.notify_all();
		if (failed)
			SKSE::log::error("[Soft Body] Vertex deformation provider {} threw from its render callback", id);
	}
}

std::vector<std::shared_ptr<const Publication>> SoftBodyProviders::Snapshot()
{
	// Mapped without the lock: a provider may hold its context's lock while it publishes.
	std::vector<std::pair<std::shared_ptr<Provider>, std::shared_ptr<PendingPublication>>> finished;
	{
		std::unique_lock lock(registry.mutex);
		std::vector<std::pair<std::shared_ptr<Provider>, std::deque<std::shared_ptr<PendingPublication>>>> waiting;
		for (const auto& [id, provider] : registry.providers) {
			if (registry.ready && !provider->pending.empty() && !provider->retiring)
				waiting.emplace_back(provider, provider->pending);
		}
		lock.unlock();
		for (const auto& [provider, pending] : waiting) {
			const auto newest = std::ranges::find_if(pending.rbegin(), pending.rend(), [](const auto& a_pending) { return Finish(*a_pending); });
			if (newest != pending.rend())
				finished.emplace_back(provider, *newest);
		}
	}

	std::vector<std::shared_ptr<const Publication>> publications;
	std::lock_guard lock(registry.mutex);
	if (!registry.ready)
		return publications;
	for (const auto& [provider, pending] : finished) {
		if (const auto it = std::ranges::find(provider->pending, pending); it != provider->pending.end()) {
			provider->publication = pending->publication;
			provider->pending.erase(provider->pending.begin(), it + 1);
		}
	}
	publications.reserve(registry.providers.size());
	for (const auto& [id, provider] : registry.providers) {
		if (provider->publication && !provider->retiring) {
			publications.push_back(provider->publication);
			provider->sampled = provider->publication->serial;
		}
	}
	return publications;
}
