#pragma once

#include <string>

/** @brief AMD's signed runtime upscaler (FSR 4), which sl.fsr uses on native Direct3D 12 once its DLLs are loaded. */
namespace Fsr4Runtime
{
	enum class State
	{
		kUnused,
		kRunning,
		kFailed,
	};

	/** @brief Whether the adapter is a Radeon RX 6000, 7000 or 9000 card, by its DXGI vendor and name. */
	[[nodiscard]] bool SupportsAdapter(uint32_t a_vendor, const std::string& a_name);

	/** @brief Loads the DLLs for sl.fsr when the setting asks for them. Call once, before the first evaluate. */
	void Boot(bool a_enabled, uint32_t a_vendor, const std::string& a_name);

	/** @brief The setting's value the session started with. */
	[[nodiscard]] bool BootValue();

	/** @brief What sl.fsr made of the runtime. */
	[[nodiscard]] State GetState();
}
