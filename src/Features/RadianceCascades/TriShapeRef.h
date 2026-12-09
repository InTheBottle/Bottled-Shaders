#pragma once

/// Shared reference on a renderer TriShape, so its D3D buffers and CPU copies stay alive while the voxel scene reads them even after the shape drops or swaps its geometry.
/// BSShaderResourceManager's vtable slot 4 is `lock inc [TriShape+0x18]` (140e46800) and slot 5 releases it, freeing buffers, CPU copies and the TriShape at zero (140e46810); both reload `this` themselves.
class TriShapeRef
{
public:
	TriShapeRef() = default;
	explicit TriShapeRef(RE::BSGraphics::TriShape* a_data) :
		data(a_data)
	{
		Acquire();
	}
	TriShapeRef(const TriShapeRef& a_other) :
		data(a_other.data)
	{
		Acquire();
	}
	TriShapeRef(TriShapeRef&& a_other) noexcept :
		data(std::exchange(a_other.data, nullptr)) {}
	TriShapeRef& operator=(TriShapeRef a_other) noexcept
	{
		std::swap(data, a_other.data);
		return *this;
	}
	~TriShapeRef() { Drop(); }

	RE::BSGraphics::TriShape* get() const { return data; }
	explicit operator bool() const { return data != nullptr; }

private:
	void Acquire()
	{
		if (data)
			_InterlockedIncrement(reinterpret_cast<volatile long*>(&data->refCount));
	}
	void Drop()
	{
		if (!data)
			return;
		using Release = void (*)(void*, RE::BSGraphics::TriShape*);
		static REL::Relocation<std::uintptr_t*> vtable{ RE::VTABLE_BSShaderResourceManager[0] };
		reinterpret_cast<Release>(vtable.get()[5])(nullptr, data);
		data = nullptr;
	}

	RE::BSGraphics::TriShape* data = nullptr;
};
