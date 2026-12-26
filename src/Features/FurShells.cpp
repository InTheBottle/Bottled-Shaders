#include "FurShells.h"

#include <DirectXTex.h>

#include "EnginePorts/MainTick.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Holders.h"
#include "State.h"
#include "Utils/Game.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.fur_shells."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	FurShells::Settings,
	Enabled,
	ShellCount,
	Length,
	BodyLength,
	Droop,
	RootThreshold,
	TipThreshold,
	RootDarkening,
	ShellColor,
	FadeStart,
	FadeEnd,
	HideCoveredFur,
	OverlayFur)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	FurShells::ShellOverride,
	Enabled,
	ShellCount,
	Length,
	Droop,
	RootThreshold,
	TipThreshold,
	RootDarkening,
	ShellColor,
	FadeStart,
	FadeEnd)

namespace
{
	constexpr uint32_t MaxShells = 32;
	constexpr uint32_t ResolvesPerFrame = 16;
	constexpr uint32_t PruneInterval = 30;
	constexpr uint32_t GhostInterval = 8;
	constexpr size_t MaxEntries = 8192;
	constexpr size_t MaxMissingShells = 65536;
	constexpr uint32_t MaxOverrideSize = 65536;
	constexpr std::string_view EmptyOverlayPath = "textures\\actors\\character\\overlays\\default.dds";

	bool HasGhostTexture(const RE::TESTexture& a_texture)
	{
		const std::string_view path = a_texture.textureName.c_str();
		return !std::ranges::search(path, std::string_view("ghost"), [](char a_left, char a_right) {
			return std::tolower(static_cast<unsigned char>(a_left)) == a_right;
		}).empty();
	}

	bool IsGhostShader(const RE::TESEffectShader* a_shader)
	{
		return a_shader && (HasGhostTexture(a_shader->fillTexture) || HasGhostTexture(a_shader->membranePaletteTexture));
	}

	const RE::Actor* GetOwnerActor(const RE::NiAVObject* a_object)
	{
		for (; a_object; a_object = a_object->parent) {
			if (const auto* owner = a_object->GetUserData())
				return owner->As<RE::Actor>();
		}
		return nullptr;
	}

	std::string NormalizeTexturePath(const char* a_path)
	{
		std::string path = a_path;
		std::ranges::transform(path, path.begin(), [](char a_char) {
			return a_char == '/' ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(a_char)));
		});
		if (path.starts_with("data\\"))
			path.erase(0, 5);
		if (!path.starts_with("textures\\"))
			path.insert(0, "textures\\");
		return path;
	}

	ID3D11ShaderResourceView* GetView(const RE::NiSourceTexture* a_texture)
	{
		return a_texture && a_texture->rendererTexture ? REX::W32::AsReal(a_texture->rendererTexture->resourceView) : nullptr;
	}

	template <class Key>
	Key GetSkinKey(const RE::BSGeometry& a_geometry)
	{
		const auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get();
		const auto* partition = skin ? skin->skinPartition.get() : nullptr;
		return partition ? Key{ partition, skin->rootParent } : Key{};
	}

	DXGI_FORMAT GetViewFormat(ID3D11ShaderResourceView* a_view)
	{
		if (!a_view)
			return DXGI_FORMAT_UNKNOWN;
		D3D11_SHADER_RESOURCE_VIEW_DESC desc;
		a_view->GetDesc(&desc);
		return desc.Format;
	}

	bool IsSingleChannelFormat(DXGI_FORMAT a_format)
	{
		switch (a_format) {
		case DXGI_FORMAT_BC4_UNORM:
		case DXGI_FORMAT_BC4_SNORM:
		case DXGI_FORMAT_R8_UNORM:
		case DXGI_FORMAT_R16_UNORM:
			return true;
		default:
			return false;
		}
	}

	float GetShellEncoding(DXGI_FORMAT a_shellFormat, ID3D11ShaderResourceView* a_diffuseView)
	{
		const bool shellSRGB = DirectX::IsSRGB(a_shellFormat);
		const bool diffuseSRGB = DirectX::IsSRGB(GetViewFormat(a_diffuseView));
		return shellSRGB == diffuseSRGB ? 0.0f : (shellSRGB ? 1.0f : -1.0f);
	}

	std::string GetOverridePath(const std::string& a_shellPath)
	{
		return a_shellPath.substr(0, a_shellPath.size() - 4) + ".json";
	}

	void ClampOverride(FurShells::ShellOverride& a_values)
	{
		a_values.ShellCount = std::clamp(a_values.ShellCount, 1u, MaxShells);
		a_values.Length = std::clamp(a_values.Length, 0.05f, 6.0f);
		a_values.Droop = std::clamp(a_values.Droop, 0.0f, 2.0f);
		a_values.RootThreshold = std::clamp(a_values.RootThreshold, 0.0f, 1.0f);
		a_values.TipThreshold = std::clamp(a_values.TipThreshold, 0.0f, 1.0f);
		a_values.RootDarkening = std::clamp(a_values.RootDarkening, 0.0f, 1.0f);
		a_values.ShellColor = std::clamp(a_values.ShellColor, 0.0f, 1.0f);
		a_values.FadeStart = std::clamp(a_values.FadeStart, 0.0f, 8000.0f);
		a_values.FadeEnd = std::clamp(a_values.FadeEnd, 0.0f, 8000.0f);
	}

	RE::NiSourceTexturePtr LoadShell(const std::string& a_path, bool& a_exists, std::string& a_shellPath)
	{
		constexpr std::string_view pbrPrefix = "textures\\pbr\\";

		a_exists = false;
		if (!a_path.ends_with(".dds"))
			return nullptr;

		const std::string stem = a_path.substr(0, a_path.size() - 4);
		std::array<std::string, 2> candidates{ stem + "_shell.dds", std::string() };
		if (stem.starts_with(pbrPrefix))
			candidates[1] = "textures\\" + stem.substr(pbrPrefix.size()) + "_shell.dds";

		for (const auto& candidate : candidates) {
			if (candidate.empty() || !RE::BSResourceNiBinaryStream(candidate).good())
				continue;
			a_exists = true;

			RE::NiPointer<RE::NiTexture> texture;
			RE::BSShaderManager::GetTexture(candidate.c_str(), true, texture, false);
			if (texture && texture->GetRTTI() == globals::rtti::NiSourceTextureRTTI.get()) {
				logger::info("[Fur Shells] {} uses {}", a_path, candidate);
				a_shellPath = candidate;
				return RE::NiSourceTexturePtr(static_cast<RE::NiSourceTexture*>(texture.get()));
			}
		}

		return nullptr;
	}
}

void FurShells::RestoreDefaultSettings()
{
	settings = {};
}

void FurShells::LoadSettings(json& o_json)
{
	settings = o_json;

	// The sliders clamp, a hand-edited settings file does not: 0 shells or a negative length would hide or invert all fur.
	settings.ShellCount = std::clamp(settings.ShellCount, 1u, MaxShells);
	settings.Length = std::clamp(settings.Length, 0.1f, 6.0f);
	settings.BodyLength = std::clamp(settings.BodyLength, 0.05f, 3.0f);
	settings.Droop = std::clamp(settings.Droop, 0.0f, 2.0f);
	settings.RootThreshold = std::clamp(settings.RootThreshold, 0.0f, 1.0f);
	settings.TipThreshold = std::clamp(settings.TipThreshold, 0.0f, 1.0f);
	settings.RootDarkening = std::clamp(settings.RootDarkening, 0.0f, 1.0f);
	settings.ShellColor = std::clamp(settings.ShellColor, 0.0f, 1.0f);
	settings.FadeStart = std::clamp(settings.FadeStart, 0.0f, 8000.0f);
	settings.FadeEnd = std::clamp(settings.FadeEnd, 0.0f, 8000.0f);
}

void FurShells::SaveSettings(json& o_json)
{
	o_json = settings;
}

void FurShells::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("enabled_tooltip"), "Draws fur shells on meshes whose texture has a _shell.dds beside it."));

	int shellCount = static_cast<int>(settings.ShellCount);
	if (ImGui::SliderInt(T(TKEY("shell_count"), "Shells"), &shellCount, 1, static_cast<int>(MaxShells), "%d", ImGuiSliderFlags_AlwaysClamp))
		settings.ShellCount = static_cast<uint32_t>(shellCount);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("shell_count_tooltip"), "Layers drawn up close. Each one is another lighting pass over the fur."));

	ImGui::SliderFloat(T(TKEY("length"), "Length"), &settings.Length, 0.1f, 6.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("length_tooltip"), "Fur length in game units."));

	ImGui::SliderFloat(T(TKEY("body_length"), "Body Length"), &settings.BodyLength, 0.05f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("body_length_tooltip"), "Fur length on skin, such as khajiit bodies and heads, in game units."));

	ImGui::SliderFloat(T(TKEY("droop"), "Droop"), &settings.Droop, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("droop_tooltip"), "How far the tips sag, in game units."));

	ImGui::SliderFloat(T(TKEY("root_threshold"), "Root Cutoff"), &settings.RootThreshold, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("root_threshold_tooltip"), "Shell texture alpha needed at the root. Lower is denser."));

	ImGui::SliderFloat(T(TKEY("tip_threshold"), "Tip Cutoff"), &settings.TipThreshold, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("tip_threshold_tooltip"), "Shell texture alpha needed at the tip. Higher thins the strands toward the end."));

	ImGui::SliderFloat(T(TKEY("root_darkening"), "Root Brightness"), &settings.RootDarkening, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("root_darkening_tooltip"), "Brightness at the root. Tips stay at full brightness."));

	ImGui::SliderFloat(T(TKEY("shell_color"), "Shell Texture Color"), &settings.ShellColor, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("shell_color_tooltip"), "0 colors the fur from the armor's own texture, 1 from the shell texture."));

	ImGui::SliderFloat(T(TKEY("fade_start"), "Fade Start"), &settings.FadeStart, 0.0f, 8000.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("fade_end"), "Fade End"), &settings.FadeEnd, 0.0f, 8000.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("fade_tooltip"), "Shells thin out between these distances and stop past the end."));

	ImGui::Checkbox(T(TKEY("hide_covered_fur"), "Hide Fur Under Clothing"), &settings.HideCoveredFur);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("hide_covered_fur_tooltip"), "Skips fur whose roots are covered by clothing, armor or anything else in front of them, so it stops poking through. Works in the world view, not in first person or menus."));

	ImGui::Checkbox(T(TKEY("overlay_fur"), "Show Overlays On Fur"), &settings.OverlayFur);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("overlay_fur_tooltip"), "Carries RaceMenu overlays such as tattoos, body paint and fur patterns up through the fur, so they color it instead of staying hidden under it. Each overlay in use draws the fur once more."));

	ImGui::Text("%s: %u", T(TKEY("fur_shapes"), "Shapes with fur"), furCount.load(std::memory_order_relaxed));

	DrawOverrideSettings();
}

void FurShells::DrawOverrideSettings()
{
	if (!ImGui::TreeNodeEx(T(TKEY("shell_overrides"), "Shell Texture Overrides"), ImGuiTreeNodeFlags_DefaultOpen))
		return;

	const std::scoped_lock hold(lock);
	if (Util::SearchableCombo(T(TKEY("shell_texture"), "Shell Texture"), selectedShellName, shellTextures))
		overrideStatus.clear();
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("shell_texture_tooltip"), "Shell textures drawn this session. If one is missing, bring its armor or creature on screen first."));

	const auto selected = shellTextures.find(selectedShellName);
	if (auto* selectedShell = selected != shellTextures.end() ? &selected->second : nullptr) {
		auto& values = selectedShell->values;
		if (!selectedShell->overridden)
			values = GetGlobalValues(selectedShell->skin);

		ImGui::TextDisabled("%s", selectedShell->overridden ? T(TKEY("override_active"), "This texture uses its own values.") : T(TKEY("override_inactive"), "No override yet. This texture follows the settings above."));

		bool edited = ImGui::Checkbox(T(TKEY("override_enabled"), "Enabled"), &values.Enabled);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("override_enabled_tooltip"), "Turn off to stop fur growing on meshes that use this shell texture."));

		int shellCount = static_cast<int>(values.ShellCount);
		if (ImGui::SliderInt(T(TKEY("shell_count"), "Shells"), &shellCount, 1, static_cast<int>(MaxShells), "%d", ImGuiSliderFlags_AlwaysClamp)) {
			values.ShellCount = static_cast<uint32_t>(shellCount);
			edited = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("shell_count_tooltip"), "Layers drawn up close. Each one is another lighting pass over the fur."));

		edited |= ImGui::SliderFloat(T(TKEY("length"), "Length"), &values.Length, 0.05f, 6.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("length_tooltip"), "Fur length in game units."));

		edited |= ImGui::SliderFloat(T(TKEY("droop"), "Droop"), &values.Droop, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("droop_tooltip"), "How far the tips sag, in game units."));

		edited |= ImGui::SliderFloat(T(TKEY("root_threshold"), "Root Cutoff"), &values.RootThreshold, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("root_threshold_tooltip"), "Shell texture alpha needed at the root. Lower is denser."));

		edited |= ImGui::SliderFloat(T(TKEY("tip_threshold"), "Tip Cutoff"), &values.TipThreshold, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("tip_threshold_tooltip"), "Shell texture alpha needed at the tip. Higher thins the strands toward the end."));

		edited |= ImGui::SliderFloat(T(TKEY("root_darkening"), "Root Brightness"), &values.RootDarkening, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("root_darkening_tooltip"), "Brightness at the root. Tips stay at full brightness."));

		edited |= ImGui::SliderFloat(T(TKEY("shell_color"), "Shell Texture Color"), &values.ShellColor, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("shell_color_tooltip"), "0 colors the fur from the armor's own texture, 1 from the shell texture."));

		edited |= ImGui::SliderFloat(T(TKEY("fade_start"), "Fade Start"), &values.FadeStart, 0.0f, 8000.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		edited |= ImGui::SliderFloat(T(TKEY("fade_end"), "Fade End"), &values.FadeEnd, 0.0f, 8000.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("fade_tooltip"), "Shells thin out between these distances and stop past the end."));

		if (edited) {
			selectedShell->overridden = true;
			valuesChanged = true;
		}

		if (ImGui::Button(T(TKEY("create_override"), "Create Override"))) {
			selectedShell->overridden = true;
			valuesChanged = true;
			overrideStatusFailed = !SaveOverride(selectedShellName, values, overrideStatus);
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("create_override_tooltip"), "Saves these values as a .json beside the shell texture. Mod Organizer 2 puts the new file in Overwrite, so the texture's mod stays untouched."));

		ImGui::SameLine();
		if (ImGui::Button(T(TKEY("discard_override"), "Discard Changes"))) {
			LoadOverride(selectedShellName, *selectedShell);
			valuesChanged = true;
			overrideStatus.clear();
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("discard_override_tooltip"), "Reloads the saved override for this texture, or returns it to the settings above when none is saved."));

		if (!overrideStatus.empty()) {
			if (overrideStatusFailed)
				ImGui::TextColored(Util::Colors::GetError(), "%s: %s", T(TKEY("override_failed"), "Could not write"), overrideStatus.c_str());
			else
				ImGui::TextColored(Util::Colors::GetSuccess(), "%s: %s", T(TKEY("override_saved"), "Saved"), overrideStatus.c_str());
		}
	}

	ImGui::TreePop();
}

FurShells::ShellOverride FurShells::GetGlobalValues(bool a_skin) const
{
	return {
		.Enabled = true,
		.ShellCount = settings.ShellCount,
		.Length = a_skin ? settings.BodyLength : settings.Length,
		.Droop = settings.Droop,
		.RootThreshold = settings.RootThreshold,
		.TipThreshold = settings.TipThreshold,
		.RootDarkening = settings.RootDarkening,
		.ShellColor = settings.ShellColor,
		.FadeStart = settings.FadeStart,
		.FadeEnd = settings.FadeEnd
	};
}

void FurShells::LoadOverride(const std::string& a_shellPath, ShellData& a_data)
{
	a_data.overridden = false;

	const std::string path = GetOverridePath(a_shellPath);
	RE::BSResourceNiBinaryStream stream(path);
	if (stream.good()) {
		const uint32_t size = stream.stream->totalSize;
		std::string text(std::min(size, MaxOverrideSize), '\0');
		if (size != 0 && size <= MaxOverrideSize && stream.read(text.data(), size)) {
			try {
				a_data.values = json::parse(text, nullptr, true, true).get<ShellOverride>();
				ClampOverride(a_data.values);
				a_data.overridden = true;
				logger::info("[Fur Shells] {} uses override {}", a_shellPath, path);
			} catch (const json::exception& e) {
				logger::warn("[Fur Shells] Failed to parse {}: {}", path, e.what());
			}
		} else {
			logger::warn("[Fur Shells] Failed to read {}", path);
		}
	}
}

bool FurShells::SaveOverride(const std::string& a_shellPath, const ShellOverride& a_values, std::string& a_outputPath)
{
	a_outputPath = "Data\\" + GetOverridePath(a_shellPath);
	if (a_shellPath.find("..") != std::string::npos || a_shellPath.find(':') != std::string::npos) {
		logger::error("[Fur Shells] Refused to write {}", a_outputPath);
		return false;
	}

	std::error_code error;
	std::filesystem::create_directories(std::filesystem::path(a_outputPath).parent_path(), error);

	std::ofstream fileStream(a_outputPath);
	if (fileStream.is_open())
		fileStream << std::setw(4) << json(a_values);
	fileStream.close();
	if (fileStream.fail()) {
		logger::error("[Fur Shells] Failed to write {}", a_outputPath);
		return false;
	}

	logger::info("[Fur Shells] Wrote override {}", a_outputPath);
	return true;
}

void FurShells::UpdateGhostActors()
{
	ghostActors.clear();
	auto* processLists = settings.Enabled ? CS_ENGINE_READ(Data, CapturePoint, RE::ProcessLists::GetSingleton()) : nullptr;
	if (!processLists)
		return;
	processLists->ForEachShaderEffect([this](RE::ShaderReferenceEffect* a_effect) {
		if (!a_effect->finished && IsGhostShader(a_effect->effectData)) {
			if (const auto target = a_effect->target.get(); target) {
				if (const auto* actor = target->As<RE::Actor>())
					ghostActors.push_back(actor);
			}
		}
		return RE::BSContainer::ForEachResult::kContinue;
	});
}

bool FurShells::IsGhostGeometry(const RE::BSGeometry* a_geometry) const
{
	const auto* actor = GetOwnerActor(a_geometry);
	return actor && (actor->IsGhost() || std::ranges::find(ghostActors, actor) != ghostActors.end());
}

DrawcallLimitFix::Fur FurShells::FurOf(const RE::BSGeometry& a_geometry, const RE::BSLightingShaderMaterialBase& a_material)
{
	return globals::features::furShells.Lookup(a_geometry, a_material);
}

DrawcallLimitFix::Fur FurShells::Lookup(const RE::BSGeometry& a_geometry, const RE::BSLightingShaderMaterialBase& a_material)
{
	const auto* diffuse = a_material.diffuseTexture.get();
	if (!diffuse)
		return {};
	const SkinKey skin = GetSkinKey<SkinKey>(a_geometry);

	const std::scoped_lock hold(lock);
	const auto shape = shapes.find(&a_geometry);
	if (shape != shapes.end()) {
		if (shape->second.diffuse == diffuse && shape->second.normal == a_material.normalTexture.get() && shape->second.skin == skin)
			return shape->second.fur;
	} else {
		const auto entry = entries.find(diffuse);
		if (entry != entries.end() && entry->second.name == diffuse->name && !entry->second.shell && !(skin.partition && bodies.contains(skin)))
			return {};
	}
	// An object no owner references yet would be freed with the reference taken here. It is captured again when it is attached.
	if (a_geometry.GetRefCount() > 0)
		queue.emplace_back(const_cast<RE::BSGeometry*>(&a_geometry));
	return {};
}

const FurShells::Entry* FurShells::FindEntry(const RE::BSLightingShaderMaterialBase& a_material)
{
	auto* diffuse = a_material.diffuseTexture.get();
	if (const auto it = entries.find(diffuse); it != entries.end() && it->second.name == diffuse->name)
		return &it->second;

	RE::NiSourceTexturePtr shell;
	std::string shellPath;
	std::string previousPath;
	const char* setPath = a_material.textureSet ? a_material.textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse) : nullptr;
	for (const char* diffusePath : { diffuse->name.c_str(), setPath }) {
		if (shell || !diffusePath || !*diffusePath)
			continue;

		std::string path = NormalizeTexturePath(diffusePath);
		if (path == previousPath || missingShells.contains(path))
			continue;
		if (resolveBudget == 0)
			return nullptr;
		--resolveBudget;

		bool exists = false;
		shell = LoadShell(path, exists, shellPath);
		if (!exists) {
			if (missingShells.size() >= MaxMissingShells)
				missingShells.clear();
			missingShells.emplace(path);
		}
		previousPath = std::move(path);
	}

	const bool emptyOverlay = NormalizeTexturePath(diffuse->name.c_str()) == EmptyOverlayPath || (setPath && NormalizeTexturePath(setPath) == EmptyOverlayPath);
	const std::scoped_lock hold(lock);
	ShellData* data = nullptr;
	if (shell) {
		const auto [it, inserted] = shellTextures.try_emplace(shellPath);
		if (inserted)
			LoadOverride(shellPath, it->second);
		data = &it->second;
	}
	if (entries.size() >= MaxEntries)
		entries.clear();
	return &entries.insert_or_assign(diffuse, Entry{ diffuse->name, std::move(shell), data, emptyOverlay }).first->second;
}

void FurShells::DropShape(const RE::BSGeometry* a_geometry)
{
	const auto it = shapes.find(a_geometry);
	if (it == shapes.end())
		return;
	const Shape shape = std::move(it->second);
	{
		const std::scoped_lock hold(lock);
		shapes.erase(a_geometry);
	}
	SetBody(shape.skin, a_geometry, nullptr);
	if (shape.fur.row) {
		DrawcallLimitFix::RefreshFur(*a_geometry);
		DrawcallLimitFix::ReleaseFur(shape.fur);
	}
}

void FurShells::SetShape(Shape a_shape, const DrawcallLimitFix::FurMaterial* a_material)
{
	const auto geometry = a_shape.geometry;
	DrawcallLimitFix::Fur previous;
	if (const auto it = shapes.find(geometry.get()); it != shapes.end())
		previous = it->second.fur;
	if (a_material)
		a_shape.fur = DrawcallLimitFix::AcquireFur(*a_material);
	const bool changed = a_shape.fur != previous;
	{
		const std::scoped_lock hold(lock);
		shapes.insert_or_assign(geometry.get(), std::move(a_shape));
	}
	if (changed)
		DrawcallLimitFix::RefreshFur(*geometry);
	DrawcallLimitFix::ReleaseFur(previous);
}

void FurShells::SetBody(const SkinKey& a_key, const RE::BSGeometry* a_geometry, const DrawcallLimitFix::FurMaterial* a_material)
{
	if (!a_key.partition)
		return;
	const auto it = bodies.find(a_key);
	const bool ours = it != bodies.end() && it->second.geometry == a_geometry;
	if (a_material ? ours && it->second.material == *a_material : !ours)
		return;
	{
		const std::scoped_lock hold(lock);
		if (a_material)
			bodies.insert_or_assign(a_key, Body{ a_geometry, *a_material });
		else
			bodies.erase(it);
	}
	QueueSkin(a_key, *a_geometry);
}

void FurShells::QueueSkin(const SkinKey& a_key, const RE::BSGeometry& a_body)
{
	RE::NiAVObject* root = a_body.parent;
	while (root && root->parent && !root->GetUserData())
		root = root->parent;
	if (!root)
		return;
	const std::scoped_lock hold(lock);
	RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* a_geometry) {
		if (a_geometry != &a_body && GetSkinKey<SkinKey>(*a_geometry) == a_key)
			queue.emplace_back(a_geometry);
		return RE::BSVisit::BSVisitControl::kContinue;
	});
}

FurShells::Resolve FurShells::ResolveShape(const RE::NiPointer<RE::BSGeometry>& a_geometry)
{
	auto& data = a_geometry->GetGeometryRuntimeData();
	const auto* property = data.shaderProperty.get();
	const auto* base = property ? property->material : nullptr;
	const auto* material = base && base->GetType() == RE::BSShaderMaterial::Type::kLighting ? static_cast<const RE::BSLightingShaderMaterialBase*>(base) : nullptr;  // lifetime-ok: the held geometry's own, on the main thread between the frame's jobs
	auto* diffuse = material ? material->diffuseTexture.get() : nullptr;
	if (!diffuse) {
		DropShape(a_geometry.get());
		return Resolve::Done;
	}

	using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
	Shape shape{ .geometry = a_geometry, .diffuse = diffuse, .normal = material->normalTexture.get(), .skin = GetSkinKey<SkinKey>(*a_geometry) };
	const auto* entry = FindEntry(*material);
	if (!entry)
		return Resolve::Later;

	auto* normalView = property->flags.any(Flag::kModelSpaceNormals) ? GetView(material->normalTexture.get()) : nullptr;
	const auto body = shape.skin.partition ? bodies.find(shape.skin) : bodies.end();
	if (body != bodies.end() && body->second.geometry != a_geometry.get()) {
		if (entry->emptyOverlay || property->flags.any(Flag::kModelSpaceNormals) != static_cast<bool>(body->second.material.normals)) {
			DropShape(a_geometry.get());
			return Resolve::Done;
		}
		auto fur = body->second.material;
		fur.shellColor = 0.0f;
		fur.shellEncoding = 0.0f;
		fur.flags |= DrawcallLimitFix::FurMaterial::kOverlay;
		shape.overlay = true;
		SetShape(std::move(shape), &fur);
		return Resolve::Done;
	}

	// Fur grows on opaque shapes alone.
	const auto* alpha = data.alphaProperty.get();
	const bool decal = property->flags.any(Flag::kDecal, Flag::kDynamicDecal);
	if (!entry->shell || !entry->data || decal || (alpha && alpha->GetAlphaBlending())) {
		DropShape(a_geometry.get());
		return Resolve::Done;
	}
	auto* shellView = GetView(entry->shell.get());
	if (!shellView || (property->flags.any(Flag::kModelSpaceNormals) && !normalView))
		return Resolve::Later;

	ShellOverride values;
	{
		const std::scoped_lock hold(lock);
		const auto feature = material->GetFeature();
		entry->data->skin = feature == RE::BSShaderMaterial::Feature::kFaceGen || feature == RE::BSShaderMaterial::Feature::kFaceGenRGBTint;
		values = entry->data->overridden ? entry->data->values : GetGlobalValues(entry->data->skin);
	}
	shape.shell = entry->shell;
	shape.ghost = IsGhostGeometry(a_geometry.get());
	if (!settings.Enabled || !values.Enabled || shape.ghost) {
		SetBody(shape.skin, a_geometry.get(), nullptr);
		SetShape(std::move(shape), nullptr);
		return Resolve::Done;
	}

	using Fur = DrawcallLimitFix::FurMaterial;
	const auto shellFormat = GetViewFormat(shellView);
	const bool singleChannel = IsSingleChannelFormat(shellFormat);
	Fur fur{ .shellCount = std::min(values.ShellCount, MaxShells), .length = values.Length, .droop = values.Droop, .rootThreshold = values.RootThreshold, .tipThreshold = values.TipThreshold, .rootDarkening = values.RootDarkening, .fadeStart = values.FadeStart, .fadeEnd = values.FadeEnd };
	fur.shells.copy_from(shellView);
	fur.normals.copy_from(normalView);
	fur.flags = (singleChannel ? Fur::kSingleChannel : 0u) | (settings.HideCoveredFur ? Fur::kRootTest : 0u);
	fur.shellColor = singleChannel ? 0.0f : values.ShellColor;
	if (fur.shellColor > 0.0f)
		fur.shellEncoding = GetShellEncoding(shellFormat, GetView(diffuse));
	const SkinKey skin = shape.skin;
	SetShape(std::move(shape), &fur);
	SetBody(skin, a_geometry.get(), settings.OverlayFur ? &fur : nullptr);
	return Resolve::Done;
}

void FurShells::ApplySettings()
{
	const Settings current = settings;
	const std::scoped_lock hold(lock);
	if (current == applied && !valuesChanged)
		return;
	applied = current;
	valuesChanged = false;
	// The bodies first, whose fur their overlays take.
	for (const bool overlays : { false, true })
		for (const auto& [geometry, shape] : shapes)
			if (shape.overlay == overlays)
				queue.push_back(shape.geometry);
}

void FurShells::PruneShapes()
{
	std::vector<const RE::BSGeometry*> released;
	for (const auto& [geometry, shape] : shapes)
		if (geometry->GetRefCount() == 1)
			released.push_back(geometry);
	for (const auto* geometry : released) {
		const auto held = shapes.find(geometry)->second.geometry;
		DropShape(geometry);
	}
}

void FurShells::LeaveWorld()
{
	ankerl::unordered_dense::map<const RE::BSGeometry*, Shape> left;
	std::vector<RE::NiPointer<RE::BSGeometry>> waiting;
	{
		const std::scoped_lock hold(lock);
		left.swap(shapes);
		waiting.swap(queue);
		bodies.clear();
	}
	for (const auto& [geometry, shape] : left)
		DrawcallLimitFix::ReleaseFur(shape.fur);
}

void FurShells::Update()
{
	resolveBudget = ResolvesPerFrame;
	if (!entries.empty() && globals::state->IsMainOrLoadingMenuOpen()) {
		const std::scoped_lock hold(lock);
		entries.clear();
	}
	ApplySettings();
	if (++ticks % PruneInterval == 0)
		PruneShapes();
	if (ticks % GhostInterval == 0 && !shapes.empty()) {
		UpdateGhostActors();
		std::vector<RE::NiPointer<RE::BSGeometry>> changed;
		for (const auto& [geometry, shape] : shapes)
			if (!shape.overlay && IsGhostGeometry(geometry) != shape.ghost)
				changed.push_back(shape.geometry);
		const std::scoped_lock hold(lock);
		queue.insert(queue.end(), changed.begin(), changed.end());
	}

	std::vector<RE::NiPointer<RE::BSGeometry>> pending;
	{
		const std::scoped_lock hold(lock);
		pending.swap(queue);
	}
	ankerl::unordered_dense::set<const RE::BSGeometry*> seen;
	std::vector<RE::NiPointer<RE::BSGeometry>> later;
	for (auto& geometry : pending) {
		if (!seen.insert(geometry.get()).second || geometry->GetRefCount() == (shapes.contains(geometry.get()) ? 2u : 1u))
			continue;
		if (ResolveShape(geometry) == Resolve::Later)
			later.push_back(std::move(geometry));
	}
	if (!later.empty()) {
		const std::scoped_lock hold(lock);
		queue.insert(queue.end(), std::make_move_iterator(later.begin()), std::make_move_iterator(later.end()));
	}

	uint32_t count = 0;
	for (const auto& [geometry, shape] : shapes)
		count += shape.fur.row ? 1 : 0;
	furCount.store(count, std::memory_order_relaxed);
}

void FurShells::PostPostLoad()
{
	if (!RenderGraph::Engine::MainTick::AddIdle("Fur Shells", [] {
			if (globals::features::furShells.loaded)
				globals::features::furShells.Update();
		})) {
		logger::error("[Fur Shells] The main thread's tick could not be hooked, so no fur is drawn");
		return;
	}
	Snapshot::Holders::Register({ .name = "FurShells.Shapes", .bound = Snapshot::Holders::Bound::World, .side = Snapshot::Holders::Side::Game,
		.count = [] {
			auto& fur = globals::features::furShells;
			const std::scoped_lock hold(fur.lock);
			return Snapshot::Holders::Count{ .items = fur.shapes.size() + fur.queue.size() };
		},
		.holds = "a shape that wears fur, or one whose texture is still to be looked up",
		.end = [] { globals::features::furShells.LeaveWorld(); } });
	DrawcallLimitFix::SetFurSource(&FurOf);
}

#undef I18N_KEY_PREFIX
