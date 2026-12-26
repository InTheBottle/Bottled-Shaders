#include "SoftBody.h"

#include <imgui.h>

#include "../I18n/I18n.h"
#include "SoftBodyProviders.h"
#include "Utils/DebugSection.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.soft_body."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	SoftBody::Settings,
	PressureBlanch,
	Curved,
	CurvePixelsPerSegment,
	CurveStrength)

namespace
{
	constexpr float kMinPixelsPerSegment = 4.0f;
	constexpr float kMaxPixelsPerSegment = 40.0f;
}

float SoftBody::CurvePixels() const { return std::clamp(settings.CurvePixelsPerSegment, kMinPixelsPerSegment, kMaxPixelsPerSegment); }

void SoftBody::DrawSettings()
{
	if (publishing.load(std::memory_order_relaxed))
		ImGui::Text("%s", I18n::GetSingleton()->Format(TKEY("status_active"), { { "shapes", std::to_string(publishedShapes.load(std::memory_order_relaxed)) } }, "Soft body plugin connected. Shapes published: {shapes}").c_str());
	else
		ImGui::Text("%s", T(TKEY("status_idle"), "No soft body plugin is publishing. This feature is idle."));

	ImGui::SeparatorText(T(TKEY("curve"), "Curved Surface"));
	ImGui::Checkbox(T(TKEY("curved"), "Curve Triangles"), &settings.Curved);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("curved_tooltip"), "Draws each triangle of a published shape as a curved surface made of smaller triangles, which rounds its outline up close. Needs a plugin that publishes surface data."));
	}
	{
		auto _ = Util::DisableGuard(!settings.Curved);
		ImGui::SliderFloat(T(TKEY("curve_pixels"), "Segment Length (pixels)"), &settings.CurvePixelsPerSegment, kMinPixelsPerSegment, kMaxPixelsPerSegment, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("curve_pixels_tooltip"), "An edge is cut into pieces about this long on screen. Lower is rounder and costs more."));
		}
		ImGui::SliderFloat(T(TKEY("curve_strength"), "Curve Strength"), &settings.CurveStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("curve_strength_tooltip"), "How far the smaller triangles leave the original flat triangle. 0 = flat."));
		}
	}

	ImGui::SeparatorText(T(TKEY("contact"), "Contact"));
	ImGui::SliderFloat(T(TKEY("pressure_blanch"), "Pressed Skin Paleness"), &settings.PressureBlanch, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("pressure_blanch_tooltip"), "How pale skin turns where something presses into it. Needs a plugin that publishes contact data."));
	}
}

void SoftBody::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	section.Hint(T(TKEY("debug_hint"), "Paints the plugin's per-vertex data onto the shapes it publishes. A shape nothing touches is one flat colour in the pressure and stretch views."));

	ImGui::Text(T(TKEY("debug_drawn"), "Shapes in the scene: %u of %u."), drawnShapes.load(std::memory_order_relaxed), publishedShapes.load(std::memory_order_relaxed));
	ImGui::Text(T(TKEY("debug_shared"), "Layers over a published shape: %u."), drawnLayers.load(std::memory_order_relaxed));
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("debug_shared_tooltip"), "A layer another mod draws over a shape, such as a body overlay, uses the shape's vertices and is deformed with it. Zero with an overlay on screen means the overlay has vertices of its own and stays undeformed."));
	}

	const char* views[] = {
		T(TKEY("debug_view_off"), "Off"),
		T(TKEY("debug_view_pressure"), "Pressure"),
		T(TKEY("debug_view_stretch"), "Stretch (red) / compression (blue)"),
		T(TKEY("debug_view_curve"), "Curve weight")
	};
	int view = static_cast<int>(debugView);
	if (ImGui::Combo(T(TKEY("debug_view"), "Show"), &view, views, static_cast<int>(std::size(views))))
		debugView = static_cast<DebugView>(view);
}

void SoftBody::LoadSettings(json& o_json)
{
	settings = o_json;
}

void SoftBody::SaveSettings(json& o_json)
{
	o_json = settings;
}

void SoftBody::RestoreDefaultSettings()
{
	settings = {};
}

SoftBody::CommonBufferData SoftBody::GetCommonBufferData() const
{
	return {
		std::clamp(settings.PressureBlanch, 0.0f, 1.0f),
		static_cast<uint>(debugView)
	};
}

std::vector<SoftBody::FrameShape> SoftBody::SampleFrame()
{
	SoftBodyProviders::SetReady(true);
	SoftBodyProviders::RunCallbacks(++frame);
	const auto publications = SoftBodyProviders::Snapshot();

	std::vector<FrameShape> shapes;
	for (const auto& publication : publications) {
		for (const auto& shape : publication->shapes)
			shapes.push_back({ publication, &shape });
	}
	const auto byGeometry = [](const FrameShape& a_shape) { return a_shape.shape->geometry; };
	std::ranges::stable_sort(shapes, std::less<const void*>{}, byGeometry);
	shapes.erase(std::ranges::unique(shapes, {}, byGeometry).begin(), shapes.end());

	publishing.store(!publications.empty(), std::memory_order_relaxed);
	publishedShapes.store(static_cast<uint32_t>(shapes.size()), std::memory_order_relaxed);
	return shapes;
}

void SoftBody::NoteDrawn(uint32_t a_shapes, uint32_t a_layers)
{
	drawnShapes.store(a_shapes, std::memory_order_relaxed);
	drawnLayers.store(a_layers, std::memory_order_relaxed);
}

#undef I18N_KEY_PREFIX
