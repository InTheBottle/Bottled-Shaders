// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "InteriorVoxels.h"

#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/RunGate.h"

struct InteriorVoxels::Impl
{
	std::unique_ptr<GraphResources::Texture3D> brickMap;
	std::array<std::unique_ptr<GraphResources::StructuredBuffer>, 3> cells;
};

InteriorVoxels::InteriorVoxels() = default;
InteriorVoxels::~InteriorVoxels() = default;

void InteriorVoxels::SetupResources()
{
	using GraphResources::Lifetime;
	impl = std::make_unique<Impl>();
	const D3D11_TEXTURE3D_DESC map{ .Width = 1, .Height = 1, .Depth = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R16_UINT, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
	impl->brickMap = std::make_unique<GraphResources::Texture3D>(map, "RadianceCascades::BrickMap", GraphResources::Options{ .lifetime = Lifetime::Persistent });
	const D3D11_BUFFER_DESC words{ .ByteWidth = sizeof(uint), .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, .MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, .StructureByteStride = sizeof(uint) };
	constexpr std::array<const char*, 3> names{ "RadianceCascades::CellInfo", "RadianceCascades::CellRadiance", "RadianceCascades::CellBounce" };
	for (std::size_t i = 0; i < names.size(); ++i)
		impl->cells[i] = std::make_unique<GraphResources::StructuredBuffer>(words, 1u, names[i], GraphResources::Options{ .lifetime = Lifetime::Persistent });
}

void InteriorVoxels::AddPasses(RenderGraph::AnchorPasses::Builder&, std::uint32_t, std::uint32_t) const {}

void InteriorVoxels::Register(org::RenderGraph& a_graph) const
{
	impl->brickMap->Register(a_graph);
	for (const auto& buffer : impl->cells)
		buffer->Register(a_graph);
}

bool InteriorVoxels::Commit(org::LatchBlock&, RenderGraph::RunGate&, std::uint32_t, std::uint32_t, const Frame&) { return false; }

void InteriorVoxels::Executed() {}

std::array<RenderGraph::AnchorPasses::Bind, 4> InteriorVoxels::CellBinds() const
{
	using RenderGraph::AnchorPasses::Bind;
	return { Bind::Srv(*impl->brickMap), Bind::Srv(*impl->cells[0]), Bind::Srv(*impl->cells[1]), Bind::Srv(*impl->cells[2]) };
}
