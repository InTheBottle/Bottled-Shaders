#include "RadianceReflections.h"

#include "Features/DynamicCubemaps.h"
#include "Globals.h"
#include "Utils/DebugSection.h"
#include "Utils/UI.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	RadianceReflections::Settings,
	Enabled,
	MaxDistance,
	StepCount,
	Thickness,
	RoughnessCutoff,
	EdgeFade,
	Strength,
	Occlusion,
	Temporal,
	SpatialPasses,
	WorldProbes)

#define I18N_KEY_PREFIX "feature.radiance_reflections."

void RadianceReflections::RestoreDefaultSettings()
{
	settings = {};
}

void RadianceReflections::LoadSettings(json& o_json)
{
	settings = o_json;
	ValidateSettings();
}

void RadianceReflections::SaveSettings(json& o_json)
{
	o_json = settings;
}

void RadianceReflections::ValidateSettings()
{
	settings.MaxDistance = std::clamp(settings.MaxDistance, 50.0f, 10000.0f);
	settings.StepCount = std::clamp(settings.StepCount, 16, 128);
	settings.Thickness = std::clamp(settings.Thickness, 1.0f, 500.0f);
	settings.RoughnessCutoff = std::clamp(settings.RoughnessCutoff, 0.05f, 1.0f);
	settings.EdgeFade = std::clamp(settings.EdgeFade, 0.01f, 0.5f);
	settings.Strength = std::clamp(settings.Strength, 0.0f, 1.0f);
	settings.Occlusion = std::clamp(settings.Occlusion, 0.0f, 1.0f);
	settings.Temporal = std::clamp(settings.Temporal, 0.0f, 0.97f);
	settings.SpatialPasses = std::clamp(settings.SpatialPasses, 0, kMaxSpatialPasses);
}

void RadianceReflections::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Experimental low-cost reflections."));
	if (settings.Enabled && !Reflects())
		ImGui::TextColored(ImGui::GetStyle().Colors[ImGuiCol_PlotHistogram], "%s", T(TKEY("needs_cubemaps"), "Not reflecting: needs Dynamic Cubemaps, whose reflections it refines."));

	ImGui::SliderFloat(T(TKEY("max_distance"), "Ray Length"), &settings.MaxDistance, 50.0f, 10000.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("max_distance_tooltip"), "Longest reflection ray, in game units. Longer reaches distant objects but spreads the samples thinner."));
	ImGui::SliderInt(T(TKEY("step_count"), "Steps"), &settings.StepCount, 16, 128);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("step_count_tooltip"), "Most depth steps per ray. The main cost control."));
	ImGui::SliderFloat(T(TKEY("thickness"), "Thickness"), &settings.Thickness, 1.0f, 500.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("thickness_tooltip"), "How deep surfaces on screen are assumed to be, in game units. Higher catches more hits but can reflect through thin objects."));
	ImGui::SliderFloat(T(TKEY("roughness_cutoff"), "Roughness Cutoff"), &settings.RoughnessCutoff, 0.05f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("roughness_cutoff_tooltip"), "Surfaces rougher than this keep cubemap reflections. Lower is cheaper."));
	ImGui::SliderFloat(T(TKEY("edge_fade"), "Edge Fade"), &settings.EdgeFade, 0.01f, 0.5f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("edge_fade_tooltip"), "How far from the screen borders reflections fade into the cubemap."));
	ImGui::SliderFloat(T(TKEY("strength"), "Strength"), &settings.Strength, 0.0f, 1.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("occlusion"), "Occlusion"), &settings.Occlusion, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("occlusion_tooltip"), "Darkens cubemap reflections where rays run into the back of an object, so they do not shine through walls or from under furniture."));
	ImGui::Checkbox(T(TKEY("world_probes"), "World Probes"), &settings.WorldProbes);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("world_probes_tooltip"), "Where rays find nothing, and on surfaces too rough to trace, reflect Radiance Cascades GI's world probes instead of the cubemap: local, lit by the GI and shadowed. Needs Radiance Cascades GI."));

	ImGui::SeparatorText(T(TKEY("denoiser"), "Denoiser"));
	ImGui::SliderFloat(T(TKEY("temporal"), "Temporal Smoothing"), &settings.Temporal, 0.0f, 0.97f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("temporal_tooltip"), "How many frames glossy reflections average over. Higher is smoother but trails more in motion; 0 turns it off."));
	ImGui::SliderInt(T(TKEY("spatial_passes"), "Spatial Passes"), &settings.SpatialPasses, 0, kMaxSpatialPasses);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("spatial_passes_tooltip"), "Edge-aware blur passes, each twice as wide as the last. Mirror-like surfaces stay sharp; rougher ones are smoothed more."));

	ValidateSettings();
}

void RadianceReflections::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	const auto size = TraceSize();
	ImGui::Text(T(TKEY("output_size"), "Trace resolution: %u x %u"), size[0], size[1]);
}

bool RadianceReflections::Reflects() const
{
	// The deferred composite applies the result only within its Dynamic Cubemaps block.
	return loaded && settings.Enabled && globals::features::dynamicCubemaps.loaded;
}

#undef I18N_KEY_PREFIX
