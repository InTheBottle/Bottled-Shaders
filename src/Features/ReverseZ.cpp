#include "ReverseZ.h"

#include "Globals.h"
#include "RenderGraph/ReversedDepth.h"
#include "Snapshot/EngineReads.h"
#include "Utils/GameThread.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.reverse_z."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ReverseZ::Settings,
	EnableReverseZ,
	NearPlane)

namespace
{
	constexpr float kMinNearPlane = 2.0f;
	constexpr float kMaxNearPlane = 15.0f;

	/** @brief Game thread. Gives the world camera this near plane through the setting the engine sizes its frustum from, or the engine's own at 0. */
	void WriteNearPlane(float a_nearPlane)
	{
		static float engineNearPlane = 0.0f;
		static bool overridden = false;

		auto* collection = CS_ENGINE_READ(Ini, Other, globals::game::iniSettingCollection);
		auto* setting = collection ? collection->GetSetting("fNearDistance:Display") : nullptr;
		auto* camera = CS_ENGINE_READ(Camera, Other, RE::Main::WorldRootCamera());
		auto* sceneGraph = CS_ENGINE_READ(Camera, Other, RE::Main::WorldRootNode());
		if (!setting || !camera || !sceneGraph || (a_nearPlane <= 0.0f && !overridden))
			return;

		auto& data = camera->GetRuntimeData2();
		float nearPlane = engineNearPlane;
		if (a_nearPlane > 0.0f) {
			if (!overridden)
				engineNearPlane = setting->GetFloat();
			nearPlane = std::max({ a_nearPlane, data.minNearPlaneDist, kMinNearPlane });
			if (data.viewFrustum.fFar > 0.0f)
				data.maxFarNearRatio = std::max(data.maxFarNearRatio, data.viewFrustum.fFar / nearPlane);
		}
		overridden = a_nearPlane > 0.0f;
		setting->data.f = nearPlane;
		// A camera state that brings its own near plane keeps it.
		if (!sceneGraph->GetRuntimeData().useCustomNear && nearPlane > 0.0f)
			data.viewFrustum.fNear = nearPlane;
	}
}

std::pair<std::string, std::vector<std::string>> ReverseZ::GetFeatureSummary()
{
	return {
		T(TKEY("summary"),
			"Renders the scene with an inverted, floating-point depth buffer so that depth "
			"precision is spread evenly across the view distance instead of being concentrated "
			"near the camera. This removes most distant z-fighting on terrain, LOD and large "
			"meshes.\n\nThe main depth buffer is reallocated at a wider format, which costs "
			"additional video memory and depth bandwidth. Changing this setting requires a "
			"game restart."),
		{ T(TKEY("summary.1"), "Removes distant z-fighting and LOD flicker"),
			T(TKEY("summary.2"), "Uniform depth precision across the whole view distance"),
			T(TKEY("summary.3"), "Improves depth-based effects at long range"),
			T(TKEY("summary.4"), "Costs extra video memory and depth bandwidth") }
	};
}

void ReverseZ::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.NearPlane = std::isfinite(settings.NearPlane) ? std::clamp(settings.NearPlane, 0.0f, kMaxNearPlane) : 0.0f;
}

void ReverseZ::SaveSettings(json& o_json)
{
	o_json = settings;
}

void ReverseZ::RestoreDefaultSettings()
{
	settings = {};
}

std::span<const Util::Settings::RestartFieldInfo> ReverseZ::GetRestartRequiredFields() const
{
	static constexpr Util::Settings::RestartFieldInfo fields[] = {
		{ "EnableReverseZ", "Reverse Z-Buffer", offsetof(Settings, EnableReverseZ), sizeof(bool) },
	};
	return fields;
}

void ReverseZ::LatchBootState()
{
	if (bootLatched)
		return;
	bootLatched = true;
	activeThisBoot = loaded && settings.EnableReverseZ;
	RenderGraph::ReversedDepth::Latch(activeThisBoot);
	logger::info("ReverseZ: {}", activeThisBoot ? "enabled" : "disabled");
}

bool ReverseZ::HasShaderDefine(RE::BSShader::Type)
{
	LatchBootState();
	return activeThisBoot;
}

std::vector<std::pair<std::string_view, std::string_view>> ReverseZ::GetCommonShaderDefines()
{
	LatchBootState();
	if (!activeThisBoot)
		return {};
	return { { GetShaderDefineName(), "" } };
}

void ReverseZ::PostPostLoad()
{
	LatchBootState();
}

void ReverseZ::Reset()
{
	const float nearPlane = activeThisBoot ? settings.NearPlane : 0.0f;
	if (nearPlane <= 0.0f && sentNearPlane <= 0.0f)
		return;
	sentNearPlane = nearPlane;
	GameThread::Write(GameWrite::kWorldNearPlane, [nearPlane] { WriteNearPlane(nearPlane); });
}

void ReverseZ::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Enable Reverse Z-Buffer"), &settings.EnableReverseZ);
	Util::HelpMarker(T(TKEY("enabled_tooltip"),
		"Inverts the depth range so precision is spread evenly over the view distance.\n"
		"Requires a game restart."));

	if (settings.EnableReverseZ != activeThisBoot)
		ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.2f, 1.0f), "%s", T(TKEY("restart_required"), "Restart the game to apply."));

	Util::DisableGuard disable(!activeThisBoot);
	if (ImGui::SliderFloat(T(TKEY("near_plane"), "Near Plane Override"), &settings.NearPlane, 0.0f, kMaxNearPlane, settings.NearPlane > 0.0f ? "%.1f" : T(TKEY("near_plane_off"), "Game default"), ImGuiSliderFlags_AlwaysClamp) && settings.NearPlane > 0.0f && settings.NearPlane < kMinNearPlane)
		settings.NearPlane = kMinNearPlane;
	Util::HelpMarker(T(TKEY("near_plane_tooltip"),
		"Distance of the camera near plane in game units. The game default is 15.\n"
		"A floating-point reverse depth buffer keeps full precision at any distance, so the near plane "
		"can be moved closer to reduce the camera and first-person arms clipping through nearby geometry.\n"
		"0 keeps the game's value, the minimum is 2. Applied to the world camera only."));
}

#undef I18N_KEY_PREFIX
