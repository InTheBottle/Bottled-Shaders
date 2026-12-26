#include "Fsr4Runtime.h"

#include "DxvkLoader.h"
#include "RenderGraph/Backend.h"

#include <cctype>
#include <initializer_list>
#include <string_view>

namespace
{
	constexpr uint32_t kAmdVendorId = 0x1002;
	bool g_bootValue = false;
	bool g_loadFailed = false;
}

bool Fsr4Runtime::SupportsAdapter(uint32_t a_vendor, const std::string& a_name)
{
	if (a_vendor != kAmdVendorId)
		return false;

	std::string name = a_name;
	std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
	const auto hasAny = [&](std::initializer_list<std::string_view> a_parts) {
		return std::any_of(a_parts.begin(), a_parts.end(), [&](std::string_view a_part) { return name.find(a_part) != std::string::npos; });
	};

	// GCN cards (Radeon HD 7970) carry numbers of the RX 7000 range.
	if (hasAny({ "RADEON HD", "PRO WX", "FIREPRO" }))
		return false;
	// Discrete dies only: a bare "RDNA3" also names integrated GPUs, which FSR 4 does not run on.
	if (hasAny({ "NAVI21", "NAVI 21", "NAVI22", "NAVI 22", "NAVI23", "NAVI 23", "NAVI24", "NAVI 24",
			"NAVI31", "NAVI 31", "NAVI32", "NAVI 32", "NAVI33", "NAVI 33", "RDNA4", "RDNA 4", "NAVI4", "NAVI 4" }))
		return true;

	for (size_t i = 0; i < name.size();) {
		size_t end = i;
		while (end < name.size() && std::isdigit(static_cast<unsigned char>(name[end])))
			++end;
		if (end - i == 4 && (name[i] == '6' || name[i] == '7' || name[i] == '9'))
			return true;
		i = end > i ? end : i + 1;
	}

	return hasAny({ "RX 60", "RX60", "RADEON 60", "RX 70", "RX70", "RADEON 70", "RX 90", "RX90", "RADEON 90" });
}

void Fsr4Runtime::Boot(bool a_enabled, uint32_t a_vendor, const std::string& a_name)
{
	g_bootValue = a_enabled;
	if (!a_enabled || !RenderGraph::Backend::IsD3D12() || !SupportsAdapter(a_vendor, a_name))
		return;

	const auto directory = DxvkLoader::GetRuntimeDir();
	for (const wchar_t* file : { L"amd_fidelityfx_upscaler_dx12.dll", L"amd_fidelityfx_loader_dx12.dll" }) {
		const auto path = directory / file;
		if (!::LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) {
			logger::warn("[Upscaling] FSR 4 is off: '{}' could not be loaded (error {})", path.string(), ::GetLastError());
			g_loadFailed = true;
			return;
		}
	}
	logger::info("[Upscaling] FSR 4: the runtime upscaler is loaded for '{}'", a_name);
}

bool Fsr4Runtime::BootValue()
{
	return g_bootValue;
}

Fsr4Runtime::State Fsr4Runtime::GetState()
{
	if (g_loadFailed)
		return State::kFailed;
	const HMODULE plugin = ::GetModuleHandleW(L"sl.fsr.dll");
	const auto read = plugin ? reinterpret_cast<int (*)()>(::GetProcAddress(plugin, "csFsrRuntimeState")) : nullptr;
	return read ? static_cast<State>(std::clamp(read(), 0, 2)) : State::kUnused;
}
