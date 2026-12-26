// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "EyeshineMasks.h"

#include "RenderGraph/GraphResources.h"
#include "RenderGraph/PublishedResources.h"

#include <DirectXTex.h>

namespace
{
	constexpr auto kDirectory = "Data\\Shaders\\NightEye\\Eyeshine";

	std::string Lower(std::string_view a_text)
	{
		std::string text(a_text);
		std::ranges::transform(text, text.begin(), [](unsigned char a_character) { return static_cast<char>(std::tolower(a_character)); });
		return text;
	}

	std::string NormalizeTexturePath(std::string_view a_path)
	{
		auto path = Lower(a_path);
		std::ranges::replace(path, '/', '\\');
		if (path.starts_with("data\\"))
			path.erase(0, 5);
		if (!path.starts_with("textures\\"))
			path.insert(0, "textures\\");
		return path;
	}

	/** @brief A mask's lit texels with an empty border of one texel. */
	struct Crop
	{
		std::uint32_t mask = 0;
		std::uint32_t maskWidth = 0, maskHeight = 0;
		std::int32_t left = 0, top = 0;
		std::uint32_t width = 0, height = 0;
		std::vector<std::uint8_t> texels;
	};

	std::optional<Crop> LoadCrop(const std::filesystem::path& a_path)
	{
		DirectX::ScratchImage file;
		DirectX::TexMetadata metadata{};
		if (FAILED(DirectX::LoadFromDDSFile(a_path.c_str(), DirectX::DDS_FLAGS_NONE, &metadata, file)) || metadata.format != DXGI_FORMAT_R8_UNORM || metadata.arraySize != 1 ||
			metadata.dimension != DirectX::TEX_DIMENSION_TEXTURE2D)
			return std::nullopt;
		const auto& image = *file.GetImage(0, 0, 0);
		const auto width = static_cast<std::uint32_t>(image.width), height = static_cast<std::uint32_t>(image.height);
		std::uint32_t left = width, top = height, right = 0, bottom = 0;
		for (std::uint32_t y = 0; y < height; ++y) {
			const auto* row = image.pixels + y * image.rowPitch;
			for (std::uint32_t x = 0; x < width; ++x) {
				if (row[x]) {
					left = std::min(left, x);
					right = std::max(right, x + 1);
					top = std::min(top, y);
					bottom = std::max(bottom, y + 1);
				}
			}
		}
		if (left >= right)
			return std::nullopt;
		Crop crop{ .maskWidth = width, .maskHeight = height, .left = static_cast<std::int32_t>(left) - 1, .top = static_cast<std::int32_t>(top) - 1, .width = right - left + 2, .height = bottom - top + 2 };
		crop.texels.resize(static_cast<std::size_t>(crop.width) * crop.height);
		for (std::uint32_t y = top; y < bottom; ++y)
			std::memcpy(crop.texels.data() + static_cast<std::size_t>(y - top + 1) * crop.width + 1, image.pixels + y * image.rowPitch + left, right - left);
		return crop;
	}
}

void EyeshineMasks::SetupResources()
{
	const D3D11_TEXTURE2D_DESC desc{ .Width = kAtlasSize, .Height = kAtlasSize, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R8_UNORM, .SampleDesc = { .Count = 1 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE };
	atlas = std::make_unique<GraphResources::Texture2D>(desc, kAtlasId, GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent });
	atlas->UploadZeros();
	PublishedResources::Publish(*atlas);
	uploads = RenderGraph::TextureUploads::Create("Night Eye", { atlas->Graph() });
	client = RenderGraph::Frame::DeclareClient<bool>(
		kClientId, {}, [](const RenderGraph::Frame::Inputs&) -> std::optional<bool> { return true; },
		[this](const bool&, FrameAnchors::ClientDesc& a_client) {
			a_client.id = kClientId;
			a_client.passes.push_back(uploads->Pass("cs.night-eye.masks.upload", FrameAnchors::Anchor::EarlyPrepass, 0));
			a_client.registerResources = [this](org::RenderGraph& a_graph) { atlas->Register(a_graph); };
			a_client.commit = [held = uploads](const FrameAnchors::Point&) { held->Commit(); };
			a_client.executed = [held = uploads](const FrameAnchors::Point&) { held->Executed(); };
			a_client.active = [held = uploads] { return held->Pending(); };
			return true;
		});
}

void EyeshineMasks::Load()
{
	if (!uploads || masks.load())
		return;
	const auto configurationPath = std::filesystem::path(kDirectory) / "Masks.json";
	std::ifstream stream(configurationPath);
	if (!stream.is_open()) {
		logger::warn("[NightEye] Eyeshine mask configuration unavailable: {}", configurationPath.string());
		return;
	}

	auto set = std::make_shared<Set>();
	std::vector<Crop> crops;
	try {
		const auto configuration = json::parse(stream);
		if (!configuration.is_array() || configuration.size() > kMaxMasks)
			throw std::runtime_error(std::format("Eyeshine mask configuration must be an array with at most {} entries", kMaxMasks));
		set->shapes.resize(1);
		for (const auto& entry : configuration) {
			const auto maskFile = std::filesystem::path(entry.at("mask").get<std::string>());
			if (maskFile.empty() || maskFile.has_parent_path() || maskFile.extension() != ".dds")
				throw std::runtime_error("Eyeshine masks must name a DDS file inside the Eyeshine directory");
			std::vector<std::string> shapes;
			for (const auto& name : entry.at("geometry"))
				shapes.push_back(Lower(name.get<std::string>()));
			if (shapes.empty())
				throw std::runtime_error("Eyeshine masks require explicit geometry names");
			auto crop = LoadCrop(std::filesystem::path(kDirectory) / maskFile);
			if (!crop) {
				logger::warn("[NightEye] Unable to use eyeshine mask {}", maskFile.string());
				continue;
			}
			crop->mask = static_cast<std::uint32_t>(set->shapes.size());
			for (const auto& alias : entry.at("diffuse"))
				set->textures.insert_or_assign(NormalizeTexturePath(alias.get<std::string>()), crop->mask);
			set->shapes.push_back(std::move(shapes));
			crops.push_back(std::move(*crop));
		}
	} catch (const std::exception& e) {
		logger::error("[NightEye] Failed to load {}: {}", configurationPath.string(), e.what());
		return;
	}

	std::ranges::sort(crops, std::greater{}, &Crop::height);
	std::uint32_t x = 0, y = 0, shelf = 0;
	for (const auto& crop : crops) {
		if (x + crop.width > kAtlasSize) {
			x = 0;
			y += shelf;
			shelf = 0;
		}
		if (crop.width > kAtlasSize || y + crop.height > kAtlasSize) {
			logger::warn("[NightEye] No room for eyeshine mask {}", crop.mask);
			set->shapes[crop.mask].clear();
			continue;
		}
		shelf = std::max(shelf, crop.height);
		set->table[crop.mask] = { { static_cast<float>(crop.maskWidth), static_cast<float>(crop.maskHeight) }, { static_cast<float>(crop.left), static_cast<float>(crop.top) },
			{ static_cast<float>(crop.width), static_cast<float>(crop.height) }, { static_cast<float>(x), static_cast<float>(y) } };
		uploads->Queue({ .x = x, .y = y, .width = crop.width, .height = crop.height }, crop.texels.data(), crop.width, 1);
		x += crop.width;
	}
	logger::info("[NightEye] Loaded {} eyeshine masks", crops.size());
	masks.store(std::move(set));
}

std::uint32_t EyeshineMasks::IndexOf(const char* a_texturePath) const
{
	const auto set = masks.load();
	if (!set || !a_texturePath || !*a_texturePath)
		return 0;
	const auto found = set->textures.find(NormalizeTexturePath(a_texturePath));
	return found == set->textures.end() ? 0 : found->second;
}

bool EyeshineMasks::Covers(std::uint32_t a_mask, std::string_view a_shape) const
{
	const auto set = masks.load();
	return set && a_mask < set->shapes.size() && std::ranges::find(set->shapes[a_mask], Lower(a_shape)) != set->shapes[a_mask].end();
}

std::span<const EyeshineMasks::Entry> EyeshineMasks::Table() const
{
	static const std::array<Entry, kMaxMasks + 1> kNone{};
	const auto set = masks.load();
	return set ? std::span<const Entry>(set->table) : std::span<const Entry>(kNone);
}
