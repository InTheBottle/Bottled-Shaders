#include "RadianceCascades.h"

#include "Features/Effects11.h"
#include "Features/Effects11/SettingManager.h"
#include "Features/LightLimitFix.h"
#include "Features/ScreenSpaceGI.h"
#include "Features/Skylighting.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "Utils/DebugSection.h"
#include "Utils/Game.h"
#include "Utils/MathUtils.h"
#include "Utils/Serialize.h"
#include "Utils/UI.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	RadianceCascades::Settings,
	Enabled,
	ExteriorResolution,
	Quality,
	Thickness,
	Strength,
	AOPower,
	AOSource,
	AOQuality,
	BentNormals,
	AORadius,
	LightScene,
	Temporal,
	FarLayer,
	FarBounce,
	FarSky,
	FarMeasureAlbedo,
	TracedAmbient,
	ReplaceAmbient,
	InteriorAmbient,
	ExteriorAmbient,
	MultiBounce,
	InteriorLayer,
	InteriorStrength,
	InteriorHalfRate,
	InteriorScreenReach,
	InteriorAmbientBounce,
	E11AOScale,
	E11ILScale)

#define I18N_KEY_PREFIX "feature.radiance_cascades."

namespace
{
	const char* VoxelLightKind(const InteriorVoxels::LightStat& a_light)
	{
		if (a_light.spot) {
			return T(TKEY("voxel_kind_spot"), "spot");
		}
		if (a_light.shadow) {
			return T(TKEY("voxel_kind_shadow"), "shadow");
		}
		return T(TKEY("voxel_kind_point"), "point");
	}
}

void RadianceCascades::RestoreDefaultSettings()
{
	settings = {};
	userSettings = settings;
	ApplyE11Overlay();
}

void RadianceCascades::LoadSettings(json& o_json)
{
	settings = o_json;
	ValidateSettings();
	userSettings = settings;
	ApplyE11Overlay();
}

void RadianceCascades::SaveSettings(json& o_json)
{
	o_json = userSettings;
}

void RadianceCascades::ApplyE11Overlay()
{
	appliedE11Overlay = GetE11Overlay();
	if (appliedE11Overlay.active) {
		settings.Enabled = appliedE11Overlay.enabled;
		settings.AOPower = appliedE11Overlay.aoPower;
		settings.Strength = appliedE11Overlay.strength;
	}
}

bool RadianceCascades::IsManagedByE11() const
{
	const auto& effects11 = globals::features::effects11;
	return effects11.IsActive() && effects11.OwnsFeature(E11Handoff::Feature::RadianceCascades);
}

RadianceCascades::E11Overlay RadianceCascades::GetE11Overlay() const
{
	E11Overlay overlay;
	if (!IsManagedByE11())
		return overlay;
	auto& settingManager = SettingManager::GetSingleton();
	const bool interior = Util::IsInterior();
	overlay.active = true;
	overlay.enabled = settingManager.GetValue<bool>("EnableAmbientOcclusion", "EFFECT");
	const float aoAmount = settingManager.GetValue<float>(interior ? "AOAmountInterior" : "AOAmount", "SSAO_SSIL");
	const float ilAmount = settingManager.GetValue<bool>("UseIndirectLighting", "SSAO_SSIL") ?
	                           settingManager.GetValue<float>(interior ? "ILAmountInterior" : "ILAmount", "SSAO_SSIL") :
	                           0.0f;
	overlay.aoPower = Util::ClampFinite(aoAmount * userSettings.E11AOScale, 1.0f, 0.0f, 6.0f);
	overlay.strength = Util::ClampFinite(ilAmount * userSettings.E11ILScale, 0.0f, 0.0f, 10.0f);
	return overlay;
}

void RadianceCascades::RefreshE11Overlay()
{
	if (GetE11Overlay() == appliedE11Overlay)
		return;
	json document = userSettings;
	LoadSettings(document);
}

void RadianceCascades::ValidateSettings()
{
	settings.ExteriorResolution = std::clamp(settings.ExteriorResolution, (int)kExteriorHalf, (int)kExteriorResolutionCount - 1);
	settings.Quality = std::clamp(settings.Quality, (int)kQualityLow, (int)kQualityCount - 1);
	settings.Thickness = std::clamp(settings.Thickness, 1.0f, 500.0f);
	settings.Strength = std::clamp(settings.Strength, 0.0f, 10.0f);
	settings.AOPower = Util::ClampFinite(settings.AOPower, 1.0f, 0.0f, 6.0f);
	settings.AOSource = std::clamp(settings.AOSource, (int)kAOCascades, (int)kAOSourceCount - 1);
	settings.AOQuality = std::clamp(settings.AOQuality, (int)kAOQualityLow, (int)kAOQualityCount - 1);
	settings.AORadius = Util::ClampFinite(settings.AORadius, 150.0f, 16.0f, 1000.0f);
	settings.E11AOScale = Util::ClampFinite(settings.E11AOScale, 0.25f, 0.0f, 4.0f);
	settings.E11ILScale = Util::ClampFinite(settings.E11ILScale, 0.25f, 0.0f, 4.0f);
	settings.Temporal = std::clamp(settings.Temporal, 0.0f, 0.95f);
	settings.FarBounce = std::clamp(settings.FarBounce, 0.0f, 1.0f);
	settings.FarSky = std::clamp(settings.FarSky, 0.0f, 1.0f);
	settings.TracedAmbient = Util::ClampFinite(settings.TracedAmbient, 1.0f, 0.0f, 1.0f);
	settings.InteriorAmbient = Util::ClampFinite(settings.InteriorAmbient, 0.25f, 0.0f, 1.0f);
	settings.ExteriorAmbient = Util::ClampFinite(settings.ExteriorAmbient, 1.0f, 0.0f, 1.0f);
	settings.MultiBounce = Util::ClampFinite(settings.MultiBounce, 0.5f, 0.0f, 1.0f);
	settings.InteriorStrength = std::clamp(settings.InteriorStrength, 0.0f, 10.0f);
	settings.InteriorScreenReach = Util::ClampFinite(settings.InteriorScreenReach, 256.0f, 0.0f, 2048.0f);
	settings.InteriorAmbientBounce = Util::ClampFinite(settings.InteriorAmbientBounce, 0.0f, 0.0f, 1.0f);
}

void RadianceCascades::DrawSettings()
{
	const auto syncUserSettings = SKSE::stl::scope_exit([this]() noexcept {
		Settings edited = settings;
		if (appliedE11Overlay.active) {
			edited.Enabled = userSettings.Enabled;
			edited.AOPower = userSettings.AOPower;
			edited.Strength = userSettings.Strength;
		}
		userSettings = edited;
	});
	const bool e11Managed = appliedE11Overlay.active;
	if (e11Managed)
		Util::Text::WrappedInfo("%s", T(TKEY("e11_managed"), "The active Effects 11 preset drives Enabled, Indirect Lighting and AO Strength from its [EFFECT] EnableAmbientOcclusion and [SSAO_SSIL] settings. Hand Radiance Cascades GI back on its scene page to use your own values."));

	{
		auto enabledGuard = Util::DisableGuard(e11Managed);
		ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Indirect lighting and ambient occlusion."));

	ImGui::Checkbox(T(TKEY("light_scene"), "Light the Scene"), &settings.LightScene);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("light_scene_tooltip"), "Applies this indirect light and AO to the scene. Off, it still runs so the debug views can be inspected."));

	ImGui::SeparatorText(T(TKEY("ambient"), "Ambient"));
	{
		auto strengthGuard = Util::DisableGuard(e11Managed);
		ImGui::SliderFloat(T(TKEY("indirect_lighting"), "Indirect Lighting"), &settings.Strength, 0.0f, 10.0f, "%.2f");
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("indirect_lighting_tooltip"), "Brightness of all bounced light: from surfaces on screen, from off screen outdoors and from the interior voxels. 1 is one physical bounce. Does not change the AO."));
	ImGui::Checkbox(T(TKEY("replace_ambient"), "Replace Ambient"), &settings.ReplaceAmbient);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("replace_ambient_tooltip"), "The game's flat ambient gives way to light bounced from lamps, fires and lit surfaces, down to the kept shares below. Outdoors the ambient is the sky's light, so it stays whole until Exterior Ambient Kept is lowered."));
	{
		auto replaceGuard = Util::DisableGuard(!settings.ReplaceAmbient);
		ImGui::SliderFloat(T(TKEY("interior_ambient"), "Interior Ambient Kept"), &settings.InteriorAmbient, 0.0f, 1.0f, "%.2f");
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("interior_ambient_tooltip"), "How much of the game's ambient stays indoors while Replace Ambient is on. 0 leaves rooms lit by bounced light alone."));
	{
		auto replaceGuard = Util::DisableGuard(!settings.ReplaceAmbient);
		ImGui::SliderFloat(T(TKEY("exterior_ambient"), "Exterior Ambient Kept"), &settings.ExteriorAmbient, 0.0f, 1.0f, "%.2f");
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("exterior_ambient_tooltip"), "How much of the game's ambient stays outdoors while Replace Ambient is on. Lower it and shade is lit by bounced sunlight instead. Raise Sky Light in the Far Layer to bring the sky back through the traced light."));
	ImGui::SliderFloat(T(TKEY("multi_bounce"), "Extra Bounces"), &settings.MultiBounce, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("multi_bounce_tooltip"), "How much of the indirect light bounces again. Higher carries light further around corners and deeper into rooms."));

	ImGui::SeparatorText(T(TKEY("near_layer"), "Near Layer"));
	{
		const char* qualityNames[kQualityCount] = {
			T(TKEY("quality_low"), "Low"),
			T(TKEY("quality_medium"), "Medium"),
			T(TKEY("quality_high"), "High"),
		};
		ImGui::SliderInt(T(TKEY("quality"), "Quality"), &settings.Quality, 0, kQualityCount - 1, qualityNames[settings.Quality], ImGuiSliderFlags_NoInput);
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("quality_tooltip"), "Rays and depth samples used to gather light from what is on screen. Higher places distant light more precisely."));
	ImGui::SliderFloat(T(TKEY("thickness"), "Thickness"), &settings.Thickness, 1.0f, 500.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("thickness_tooltip"), "How deep surfaces on screen are assumed to be, in game units. Higher blocks more light behind thin objects."));
	ImGui::RadioButton(T(TKEY("ao_source_traced"), "Ray-Traced AO"), &settings.AOSource, kAOTraced);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("ao_source_traced_tooltip"), "CORTAO by Daniel Isheden: traces rays against the depth buffer for every pixel at full resolution. Sharper contact shadows and cleaner AO on curved surfaces such as skin."));
	ImGui::SameLine();
	ImGui::RadioButton(T(TKEY("ao_source_cascades"), "Cascade AO"), &settings.AOSource, kAOCascades);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("ao_source_cascades_tooltip"), "Reuses the indirect light trace at half resolution. Costs nothing extra but is coarser."));
	{
		auto qualityGuard = Util::DisableGuard(settings.AOSource != kAOTraced);
		const char* qualityNames[kAOQualityCount] = {
			T(TKEY("ao_quality_low"), "Low (8 samples)"),
			T(TKEY("ao_quality_medium"), "Medium (12 samples)"),
			T(TKEY("ao_quality_high"), "High (16 samples)"),
			T(TKEY("ao_quality_ultra"), "Ultra (24 samples)"),
		};
		ImGui::SliderInt(T(TKEY("ao_quality"), "AO Quality"), &settings.AOQuality, 0, kAOQualityCount - 1, qualityNames[settings.AOQuality], ImGuiSliderFlags_NoInput);
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("ao_quality_tooltip"), "Depth samples per pixel for ray-traced AO. The main cost of the AO; higher is smoother."));
	{
		auto bentGuard = Util::DisableGuard(settings.AOSource != kAOTraced);
		ImGui::Checkbox(T(TKEY("bent_normals"), "Bent Normals"), &settings.BentNormals);
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("bent_normals_tooltip"), "Darkens reflections more toward the side the ray-traced AO found blocked, and less toward the open side."));
	{
		auto aoGuard = Util::DisableGuard(e11Managed);
		ImGui::SliderFloat(T(TKEY("ao_power"), "AO Strength"), &settings.AOPower, 0.0f, 6.0f, "%.2f");
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("ao_power_tooltip"), "How dark the AO is. 1 leaves it as traced, higher deepens it, 0 removes it."));
	ImGui::SliderFloat(T(TKEY("ao_radius"), "AO Radius"), &settings.AORadius, 16.0f, 1000.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("ao_radius_tooltip"), "How far away a surface can be and still darken the AO, in game units."));
	ImGui::SliderFloat(T(TKEY("temporal"), "Temporal Smoothing"), &settings.Temporal, 0.0f, 0.95f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("temporal_tooltip"), "How much of the previous frame is kept. Higher hides the probe grid but trails more in motion."));
	ImGui::SliderFloat(T(TKEY("traced_ambient"), "Traced Ambient"), &settings.TracedAmbient, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("traced_ambient_tooltip"), "Dims the game's ambient by how much of the sky and surroundings each surface can see, in place of plain AO. Follows IBL or the directional ambient, and Skylighting. 0 turns it off."));

	ImGui::SeparatorText(T(TKEY("far_layer"), "Far Layer"));
	ImGui::Checkbox(T(TKEY("far_enabled"), "Outdoor Far Layer"), &settings.FarLayer);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("far_enabled_tooltip"), "Light from beyond the screen-space reach, from probes on Skylighting's grid. Needs Skylighting; outdoors only."));
	if (settings.Enabled && settings.FarLayer && !globals::features::skylighting.loaded)
		ImGui::TextColored(ImGui::GetStyle().Colors[ImGuiCol_PlotHistogram], "%s", T(TKEY("far_needs_skylighting"), "Far layer inactive: Skylighting is not loaded."));
	ImGui::Checkbox(T(TKEY("far_measure_albedo"), "Measure Albedo From Screen"), &settings.FarMeasureAlbedo);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("far_measure_albedo_tooltip"), "Light bounced in from off screen takes the average colour of the surfaces on screen, so snow bounces more of it than dark rock. Bounce Albedo is used when this is off."));
	ImGui::SliderFloat(T(TKEY("far_bounce"), "Bounce Albedo"), &settings.FarBounce, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("far_bounce_tooltip"), "How bright the sunlit surroundings are assumed to be. Sets the strength of sunlight bounced in from off screen, such as sunlit ground lighting the underside of a cliff."));
	ImGui::SliderFloat(T(TKEY("far_sky"), "Sky Light"), &settings.FarSky, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("far_sky_tooltip"), "Adds the sky's light to the far layer. Keep at 0 while the game's ambient is still applied, or the sky is counted twice."));
	ImGui::RadioButton(T(TKEY("exterior_half"), "Half Resolution"), &settings.ExteriorResolution, kExteriorHalf);
	ImGui::SameLine();
	ImGui::RadioButton(T(TKEY("exterior_quarter"), "Quarter Resolution"), &settings.ExteriorResolution, kExteriorQuarter);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("exterior_resolution_tooltip"), "Outdoor radiance probes relative to Skylighting's grid. Quarter uses far less memory but blurs light across walls more."));

	ImGui::SeparatorText(T(TKEY("interior_layer"), "Interior Layer"));
	ImGui::Checkbox(T(TKEY("interior_enabled"), "Interior Layer"), &settings.InteriorLayer);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("interior_enabled_tooltip"), "Indoors, lights the scene from the cell's own geometry, so light from lamps, fires and windows reaches what is off screen."));
	ImGui::Checkbox(T(TKEY("interior_half_rate"), "Half-Rate Interior Update"), &settings.InteriorHalfRate);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("interior_half_rate_tooltip"), "Relights the interior voxels on one frame and spreads the bounced light on the next, which about halves their cost. Flickering and moving lights bounce up to two frames later."));
	ImGui::SliderFloat(T(TKEY("interior_strength"), "Interior Strength"), &settings.InteriorStrength, 0.0f, 10.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("interior_strength_tooltip"), "Brightness of light arriving from off screen indoors."));
	ImGui::SliderFloat(T(TKEY("interior_screen_reach"), "Interior Screen Reach"), &settings.InteriorScreenReach, 0.0f, 2048.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("interior_screen_reach_tooltip"), "Indoors, how far in game units light is gathered from what is on screen. Past it, light comes from the interior voxels, so it no longer changes with where the camera looks. 0 gathers from the whole screen."));
	{
		auto bounceGuard = Util::DisableGuard(settings.ReplaceAmbient && settings.LightScene);
		ImGui::SliderFloat(T(TKEY("interior_ambient_bounce"), "Ambient Bounce"), &settings.InteriorAmbientBounce, 0.0f, 1.0f, "%.2f");
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("interior_ambient_bounce_tooltip"), "How much of the game's ambient light bounces indoors. At 0 only light from lamps and fires does; higher brightens rooms evenly. While Replace Ambient is on, the share it keeps bounces instead."));

	if (globals::features::effects11.loaded) {
		ImGui::SeparatorText(T(TKEY("e11_calibration"), "Effects 11 Presets"));
		ImGui::SliderFloat(T(TKEY("e11_ao_scale"), "Preset AO Scale"), &settings.E11AOScale, 0.0f, 4.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("e11_ao_scale_tooltip"), "AO Strength is the preset's AOAmount times this. ENB's occlusion is weaker, so presets set it high."));
		ImGui::SliderFloat(T(TKEY("e11_il_scale"), "Preset IL Scale"), &settings.E11ILScale, 0.0f, 4.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("e11_il_scale_tooltip"), "Indirect Lighting is the preset's ILAmount times this. ENB's indirect light is faint, so presets often set ILAmount to 3 or 5."));
	}

	ValidateSettings();
}

void RadianceCascades::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	const auto farGrid = std::to_array(GetProbeSources().farDims);
	ImGui::Text(T(TKEY("far_size"), "Far layer: %u x %u x %u (%s)"), farGrid[0], farGrid[1], farGrid[2],
		FarLayerActive() ? T(TKEY("far_active"), "active") : T(TKEY("far_inactive"), "inactive"));
	ImGui::Text(T(TKEY("interior_status"), "Interior layer: %s"),
		InteriorLayerActive() ? T(TKEY("far_active"), "active") : T(TKEY("far_inactive"), "inactive"));
	if (InteriorLayerActive()) {
		DrawVoxelStats();
	}
}

// counted only while this is drawn; the numbers are one or two frames old
void RadianceCascades::DrawVoxelStats()
{
	interiorVoxels.RequestStats();
	const auto& voxels = interiorVoxels.GetStats();
	ImGui::Text(T(TKEY("voxel_grid"), "Voxel grid: %u x %u x %u bricks from %.0f %.0f %.0f"), voxels.grid[0], voxels.grid[1], voxels.grid[2], voxels.origin[0], voxels.origin[1], voxels.origin[2]);
	if (voxels.reach > 0.0f)
		ImGui::Text(T(TKEY("voxel_window"), "The grid follows the camera in a cell of %u x %u x %u bricks and lights %.0f units round it"), voxels.cell[0], voxels.cell[1], voxels.cell[2], voxels.reach);
	ImGui::Text(T(TKEY("voxel_cells"), "Surface bricks: %u of %u, surface cells: %u, default colour: %u, no direct light: %u"), voxels.bricks, voxels.brickCap, voxels.surfaceCells, voxels.defaultAlbedo, voxels.unlitCells);
	ImGui::Text(T(TKEY("voxel_meshes"), "Meshes: %u, triangles: %u, textures waiting: %u"), voxels.meshes, voxels.triangles, voxels.pendingTextures);
	ImGui::Text(T(TKEY("voxel_light_counts"), "Lights: %u taken, %u outside the grid, %u dropped, brick light slots full: %u"), voxels.taken, voxels.outside, voxels.dropped, voxels.claimFails);
	if (!ImGui::BeginTable("##voxelLights", 9, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
		return;
	}
	ImGui::TableSetupColumn(T(TKEY("voxel_col_slot"), "Slot"));
	ImGui::TableSetupColumn(T(TKEY("voxel_col_kind"), "Kind"));
	ImGui::TableSetupColumn(T(TKEY("voxel_col_radius"), "Radius"));
	ImGui::TableSetupColumn(T(TKEY("voxel_col_distance"), "Distance"));
	ImGui::TableSetupColumn(T(TKEY("voxel_col_height"), "Height"));
	ImGui::TableSetupColumn(T(TKEY("voxel_col_fade"), "Fade"));
	ImGui::TableSetupColumn(T(TKEY("voxel_col_reach"), "Cells in reach"));
	ImGui::TableSetupColumn(T(TKEY("voxel_col_visible"), "Visible"));
	ImGui::TableSetupColumn(T(TKEY("voxel_col_lit"), "Lit"));
	ImGui::TableHeadersRow();
	for (const auto& light : voxels.lights) {
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Text("%u", light.slot);
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(VoxelLightKind(light));
		ImGui::TableNextColumn();
		ImGui::Text("%.0f", light.radius);
		ImGui::TableNextColumn();
		ImGui::Text("%.0f", light.distance);
		ImGui::TableNextColumn();
		ImGui::Text("%.0f", light.height);
		ImGui::TableNextColumn();
		ImGui::Text("%.2f", light.fade);
		ImGui::TableNextColumn();
		ImGui::Text("%u", light.reach);
		ImGui::TableNextColumn();
		ImGui::Text("%u", light.visible);
		ImGui::TableNextColumn();
		ImGui::Text("%u", light.lit);
	}
	ImGui::EndTable();
}

void RadianceCascades::PostPostLoad()
{
	interiorScene.RegisterHolders();
	Snapshot::RegisterCapture([](Snapshot::Builder& a_builder) {
		auto& self = globals::features::radianceCascades;
		const auto& settings = self.settings;
		self.interiorScene.Capture(a_builder, self.loaded && settings.Enabled && settings.InteriorLayer && globals::features::lightLimitFix.loaded);
	});
	auto& ssgi = globals::features::screenSpaceGI;
	if (!ssgi.loaded)
		return;
	ssgi.loaded = false;
	ssgi.failedLoadedMessage = "Disabled as Radiance Cascades GI is installed, both cannot be used together";
	logger::info("[RadianceCascades] {}", ssgi.failedLoadedMessage);
}

void RadianceCascades::DataLoaded()
{
	interiorScene.RegisterEvents();
	// Before the first frame reads the toggle, or the INI's value would make the SAO's textures for the main menu.
	ApplyVanillaSSAO();
}

void RadianceCascades::ApplyVanillaSSAO()
{
	// A write: the vanilla SSAO's toggle on the ImageSpace manager's SAO blur shader. Only CS writes it. The blur shader is made with the
	// ImageSpace manager and never replaced, so it is read once.
	static std::remove_cvref_t<decltype(std::declval<RE::ImageSpaceManager&>().GetRuntimeData().BSImagespaceShaderISSAOBlurH)> saoBlur = nullptr;
	if (!saoBlur)
		if (auto* imageSpaceManager = CS_ENGINE_READ(ImageSpace, Other, globals::game::imageSpaceManager))
			saoBlur = imageSpaceManager->GetRuntimeData().BSImagespaceShaderISSAOBlurH;
	if (!saoBlur)
		return;
	if (!gameSAO)
		gameSAO = saoBlur->enableSAO;
	saoBlur->enableSAO = !LightsScene() && *gameSAO;
}

bool RadianceCascades::FarLayerActive() const
{
	return settings.FarLayer && !Util::IsInterior() && globals::features::skylighting.loaded;
}

bool RadianceCascades::InteriorLayerActive() const
{
	const auto snapshot = Snapshot::Current();
	return settings.InteriorLayer && snapshot && snapshot->interior && globals::features::lightLimitFix.loaded;
}

float RadianceCascades::AmbientKept() const
{
	if (!settings.ReplaceAmbient || !LightsScene())
		return 1.0f;
	if (!Util::IsInterior())
		return settings.ExteriorAmbient;
	return InteriorLayerLights() ? settings.InteriorAmbient : 1.0f;
}

bool RadianceCascades::LightsScene() const
{
	return loaded && settings.Enabled && settings.LightScene;
}

#undef I18N_KEY_PREFIX
