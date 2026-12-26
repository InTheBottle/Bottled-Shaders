#include "Features/DrawcallLimitFix/Integrations/SnowCover/SnowCover.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/SnowCover.h"
#include "Globals.h"
#include "Snapshot/Publication.h"
#include "Utils/Game.h"

#include <algorithm>
#include <array>
#include <ranges>
#include <span>
#include <string_view>
#include <vector>

namespace DCLF::Integrations::SnowCover
{
	namespace
	{
		using Block = ::SnowCover::Block;

		Api::ReferenceFactId movableFact;
		Api::ReferenceFactId animatedFact;
		Api::ReferenceFactId harvestableFact;
		Api::ReferenceFactId buildingFact;
		Api::ReferenceFactId staticFact;

		const Block* Current()
		{
			const auto* block = globals::features::snowCover.loaded ? Snapshot::CurrentBlock<Block>() : nullptr;
			return block && block->active ? block : nullptr;
		}

		template <std::size_t Texture>
		void* MaterialView()
		{
			const auto* block = Current();
			return block ? block->textureViews[Texture] : nullptr;
		}

		// The shipped default stands in for a texture the worldspace's config names and the game does not have.
		template <std::size_t Texture>
		std::string_view MaterialId()
		{
			return MaterialView<Texture>() ? std::string_view{} : ::SnowCover::DEFAULT_TEXTURE_IDS[Texture % ::SnowCover::DEFAULT_TEXTURE_IDS.size()];
		}

		void* NoView() { return nullptr; }

		std::string_view MapId()
		{
			const auto* block = Current();
			return ::SnowCover::MapIds()[block ? block->map : 0];
		}

		std::string_view PlacedWaterId() { return IceCover::PLACED_WATER_ID; }
		std::string_view LandVerticesId() { return IceCover::LAND_VERTICES_ID; }
		std::string_view BreakMapId() { return IceCover::BREAK_MAP_ID; }
		std::string_view DetailId() { return IceCover::DETAIL_ID; }

		std::span<const std::byte> LandscapeMaterials()
		{
			static std::array<std::uint32_t, ::SnowCover::MAX_LANDSCAPE_CELLS> s_cells{};
			if (const auto* block = Current(); block && block->landscapeMaterials)
				std::ranges::copy(*block->landscapeMaterials, s_cells.begin());
			return std::as_bytes(std::span(s_cells));
		}

		bool CanBeMoved(const RE::TESObjectREFR& a_reference) { return const_cast<RE::TESObjectREFR&>(a_reference).CanBeMoved(); }

		bool IsAnimated(const RE::TESObjectREFR& a_reference)
		{
			auto* base = const_cast<RE::TESObjectREFR&>(a_reference).GetBaseObject();
			return base && base->IsBoundAnimObject();
		}

		bool IsHarvestable(const RE::TESObjectREFR& a_reference) { return Util::IsHarvestableFlora(&const_cast<RE::TESObjectREFR&>(a_reference)); }

		bool IsStatic(const RE::TESObjectREFR& a_reference)
		{
			const auto* base = const_cast<RE::TESObjectREFR&>(a_reference).GetBaseObject();
			return base && (base->Is(RE::FormType::MovableStatic) || base->Is(RE::FormType::Static));
		}

		struct Listing
		{
			bool white = false;
			bool black = false;
		};

		Listing ListingOf(const Api::LightingJoinView& a_view)
		{
			const auto lists = globals::features::snowCover.GetGeometryLists();
			const char* name = a_view.leaf.node ? a_view.leaf.node->name : nullptr;
			return lists && name ? Listing{ lists->whitelist.contains(name), lists->blacklist.contains(name) } : Listing{};
		}

		bool IsActor(const Api::LightingJoinView& a_view) { return a_view.leaf.node && a_view.leaf.node->actor; }

		bool HasReference(const Api::LightingJoinView& a_view) { return a_view.leaf.node && a_view.leaf.node->userData; }

		bool NoSnow(const Api::LightingJoinView& a_view)
		{
			if (IsActor(a_view))
				return true;
			const auto listing = ListingOf(a_view);
			// BSXFlags' animated bit, as NiAVObject::HasAnimation.
			const bool animated = (a_view.leaf.node && a_view.leaf.node->bsx > 0 && (a_view.leaf.node->bsx & 2)) || (HasReference(a_view) && a_view.Fact(animatedFact));
			return listing.black || (animated && !(HasReference(a_view) && a_view.Fact(movableFact)) && !listing.white);
		}

		bool Movable(const Api::LightingJoinView& a_view)
		{
			return HasReference(a_view) && !IsActor(a_view) && a_view.Fact(movableFact) && !ListingOf(a_view).white;
		}

		bool Harvestable(const Api::LightingJoinView& a_view) { return HasReference(a_view) && a_view.Fact(harvestableFact); }

		bool Rooftop(const Api::LightingJoinView& a_view) { return HasReference(a_view) && a_view.Fact(buildingFact); }

		bool PlacedEffect(const Api::LightingJoinView& a_view) { return HasReference(a_view) && !a_view.property.lighting && a_view.Fact(staticFact); }

		bool LodTree(const Api::LightingJoinView& a_view)
		{
			const bool twoSided = (a_view.PropertyFlags() & static_cast<std::uint64_t>(RE::BSShaderProperty::EShaderPropertyFlag::kTwoSided)) != 0;
			return !HasReference(a_view) && a_view.leaf.node && Util::IsObjectLODTree(a_view.leaf.node->name, twoSided);
		}

		void Install(Api::InstallContext& a_context)
		{
			movableFact = a_context.RegisterReferenceFact({ .name = "can be moved", .none = false, .sample = &CanBeMoved });
			animatedFact = a_context.RegisterReferenceFact({ .name = "animated object", .none = false, .sample = &IsAnimated });
			harvestableFact = a_context.RegisterReferenceFact({ .name = "harvestable flora", .none = false, .sample = &IsHarvestable });
			buildingFact = a_context.RegisterReferenceFact({ .name = "building", .none = false, .sample = &::SnowCover::IsBuilding });
			staticFact = a_context.RegisterReferenceFact({ .name = "static", .none = false, .sample = &IsStatic });
			a_context.RegisterFeatureObjectBit({ .bit = kNoSnow, .applies = &NoSnow });
			a_context.RegisterFeatureObjectBit({ .bit = kMovable, .applies = &Movable });
			a_context.RegisterFeatureObjectBit({ .bit = kHarvestable, .applies = &Harvestable });
			a_context.RegisterFeatureObjectBit({ .bit = kRooftop, .applies = &Rooftop });
			a_context.RegisterFeatureObjectBit({ .bit = kLodTree, .applies = &LodTree });
			a_context.RegisterFeatureObjectBit({ .bit = kPlacedEffect, .applies = &PlacedEffect, .ports = true });

			const auto material = [&]<std::size_t Texture>(std::string_view a_name) {
				a_context.RegisterFrameTexture({ .name = a_name, .textureRegister = kMaterialRegisters[Texture], .view = &MaterialView<Texture>,
					.graphResources = { ::SnowCover::DEFAULT_TEXTURE_IDS[Texture % ::SnowCover::DEFAULT_TEXTURE_IDS.size()] }, .graphId = &MaterialId<Texture> });
			};
			material.operator()<0>("snow albedo");
			material.operator()<1>("snow normal");
			material.operator()<2>("snow rmaos");
			material.operator()<3>("alternative snow albedo");
			material.operator()<4>("alternative snow normal");
			material.operator()<5>("alternative snow rmaos");

			Api::FrameTexture map{ .name = "snow altitude map", .textureRegister = kMapRegister, .view = &NoView, .graphId = &MapId };
			std::ranges::copy(::SnowCover::MapIds() | std::views::take(Api::kFrameTextureGraphIds), map.graphResources.begin());
			a_context.RegisterFrameTexture(map);
			a_context.RegisterFrameData({ .name = "snow landscape materials", .textureRegister = kLandscapeRegister, .stride = sizeof(std::uint32_t),
				.elements = ::SnowCover::MAX_LANDSCAPE_CELLS, .contents = &LandscapeMaterials });

			a_context.RegisterFrameTexture({ .name = "placed water", .textureRegister = kPlacedWaterRegister, .view = &NoView, .graphResources = { IceCover::PLACED_WATER_ID }, .graphId = &PlacedWaterId });
			a_context.RegisterFrameTexture({ .name = "ice land vertices", .textureRegister = kLandVerticesRegister, .view = &NoView, .graphResources = { IceCover::LAND_VERTICES_ID }, .graphId = &LandVerticesId });
			a_context.RegisterFrameTexture({ .name = "ice break map", .textureRegister = kBreakMapRegister, .view = &NoView, .graphResources = { IceCover::BREAK_MAP_ID }, .graphId = &BreakMapId });
			a_context.RegisterFrameTexture({ .name = "ice detail", .textureRegister = kDetailRegister, .view = &NoView, .graphResources = { IceCover::DETAIL_ID }, .graphId = &DetailId });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "snow cover", .install = &Install, .status = [] { return FeatureStatus(globals::features::snowCover); } };
	}
}
