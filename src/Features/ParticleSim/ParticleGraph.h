#pragma once

#include <cstdint>
#include <memory>
#include <string_view>

/** @brief Particle Simulation's render graph client: the GPU simulation, the cloud and particle draws, and the blood dye. Render thread. */
class ParticleGraph
{
public:
	/** @brief The blood dye's published id, for the water shader. */
	static constexpr std::string_view kDyeId = "ParticleSim::Dye";
	static constexpr float kDyeSnap = 64.0f;

	/** @brief At SetupResources. */
	ParticleGraph();
	~ParticleGraph();

	/** @brief Before the frame's stages: what the client follows that is not a frame variable. */
	void Observe();

	/** @brief ParticleSim::GetWaterDyeWindow's value, from the last run that wrote the dye. */
	float4 WaterDyeWindow() const;

	std::uint64_t RenderedFrames() const;

private:
	struct Impl;
	std::unique_ptr<Impl> impl;
};
