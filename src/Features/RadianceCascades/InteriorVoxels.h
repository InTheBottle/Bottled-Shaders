#pragma once

#include <array>
#include <memory>
#include <vector>

namespace org
{
	class LatchBlock;
	class RenderGraph;
}

namespace RenderGraph
{
	class RunGate;
	namespace AnchorPasses
	{
		class Builder;
		struct Bind;
	}
}

/// An interior cell's static meshes as sparse voxel bricks, lit and gathered every frame. Sizes mirror Voxels.hlsli.
class InteriorVoxels
{
public:
	InteriorVoxels();
	~InteriorVoxels();

	static constexpr std::uint32_t kLatchBytes = 512;
	static constexpr std::uint32_t kGateEntries = 13;

	void SetupResources();

	/// How much of a pixel's light the grid carries: saturate(centre - distance * fade). It grows once a grid is built, and ends where a grid smaller than the cell does.
	struct Cover
	{
		float centre = 0.0f;
		float fade = 0.0f;
	};

	struct Input
	{
		bool halfRate = true;
		bool sunOn = false;
		float multiBounce = 0.0f;
	};

	/** @brief Once a frame, ahead of the commits: takes the scene's voxels, places the grid round the camera and sizes its buffers. */
	void Update(bool a_active);
	/** @brief Its passes, ahead of the cascades; the constants sit at a_latch, its gate entries from a_gate. */
	void AddPasses(RenderGraph::AnchorPasses::Builder& a_builder, std::shared_ptr<const org::LatchBlock> a_latchBlock, std::uint32_t a_latch, std::uint32_t a_gate) const;
	void Register(org::RenderGraph& a_graph) const;
	/** @brief Writes the frame's constants and opens its passes; false while there is no grid. */
	bool Commit(org::LatchBlock& a_latchBlock, RenderGraph::RunGate& a_gateBlock, std::uint32_t a_latch, std::uint32_t a_gate, const Input& a_input);
	void Executed();

	/** @brief Whether this cell cannot have a grid. */
	bool Failed() const { return failed; }
	Cover GetCover() const { return cover; }
	/** @brief The brick map, the cells, their light per face and what each side gathered, as CascadeCS reads them. */
	std::array<RenderGraph::AnchorPasses::Bind, 4> CellBinds() const;

	struct LightStat
	{
		uint slot = 0;
		float radius = 0.0f;
		float fade = 0.0f;
		float distance = 0.0f;
		float height = 0.0f;
		bool shadow = false;
		bool spot = false;
		uint reach = 0;
		uint visible = 0;
		uint lit = 0;
	};

	struct Stats
	{
		uint grid[3] = { 0, 0, 0 };
		float origin[3] = { 0.0f, 0.0f, 0.0f };
		uint cell[3] = { 0, 0, 0 };
		float reach = 0.0f;  // of the grid round the camera, 0 where it holds the whole cell
		uint bricks = 0;
		uint brickCap = 0;
		uint surfaceCells = 0;
		uint defaultAlbedo = 0;
		uint unlitCells = 0;
		uint claimFails = 0;
		uint meshes = 0;
		uint triangles = 0;
		uint pendingTextures = 0;
		uint taken = 0;
		uint outside = 0;
		uint dropped = 0;
		std::vector<LightStat> lights;
	};

	/** @brief Has the next relight count its cells and lights; the debug section asks every frame it is open. */
	void RequestStats() { statsWanted = true; }
	const Stats& GetStats() const { return stats; }

private:
	struct Impl;
	std::unique_ptr<Impl> impl;
	Cover cover{};
	Stats stats{};
	bool failed = false;
	bool statsWanted = false;
};
