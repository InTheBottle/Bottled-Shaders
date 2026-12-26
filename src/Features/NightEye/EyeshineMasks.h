#pragma once

#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/TextureUploads.h"

/** @brief Night Eye's masks for creatures whose eyes share a texture with their body: Masks.json and the atlas the lit parts are packed into. */
class EyeshineMasks
{
public:
	static constexpr std::uint32_t kMaxMasks = 31;
	static constexpr std::uint32_t kAtlasSize = 1024;  // NightEye.hlsli, kAtlasSize
	static constexpr const char* kAtlasId = "NightEye::EyeshineAtlas";
	static constexpr const char* kClientId = "cs.night-eye.masks";

	/** @brief NightEye.hlsli's MaskEntry. */
	struct Entry
	{
		float2 maskSize;
		float2 cropOrigin;
		float2 cropSize;
		float2 atlasOrigin;
	};
	static_assert(sizeof(Entry) == 32);

	/** @brief Setup, render thread. */
	void SetupResources();
	/** @brief Once, when the game's data is loaded. */
	void Load();

	/** @brief The mask of a diffuse texture, from 1. 0 for none. Any thread. */
	std::uint32_t IndexOf(const char* a_texturePath) const;
	/** @brief Whether mask a_mask is meant for a shape of this name. Any thread. */
	bool Covers(std::uint32_t a_mask, std::string_view a_shape) const;
	/** @brief kMaxMasks + 1 entries, the first unused. Any thread. */
	std::span<const Entry> Table() const;

private:
	struct Set
	{
		std::array<Entry, kMaxMasks + 1> table{};
		std::vector<std::vector<std::string>> shapes;
		std::unordered_map<std::string, std::uint32_t> textures;
	};

	std::atomic<std::shared_ptr<const Set>> masks;
	std::shared_ptr<RenderGraph::TextureUploads> uploads;
	std::unique_ptr<GraphResources::Texture2D> atlas;
	RenderGraph::Frame::DeclaredClient client;
};
