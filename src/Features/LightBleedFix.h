#pragma once

#include "Feature.h"
#include "Features/LightLimitFix.h"
#include "RenderGraph/Frame/Declare.h"

#include <atomic>
#include <mutex>
#include <span>
#include <thread>

namespace GraphResources
{
	class Texture2D;
}
namespace InteriorVoxel
{
	struct Instance;
}
namespace RenderGraph
{
	class TextureUploads;
}

/**
 * @brief Core feature that keeps the point lights Light Bleed Fix marks from shining through walls.
 *
 * Light Bleed Fix (an SKSE plugin) draws its depth cubes on the D3D11 context, which draws no scene here. So this feature makes them:
 * a worker draws the distance to the walls, floors and doors round each marked light into a cube, and Lighting.hlsl compares a pixel's
 * distance with it. It turns itself off without the plugin.
 */
struct LightBleedFix : Feature
{
	struct Settings
	{
		float Softness = 8.0f;
	};

	/// LightBleedFix.hlsli's OccluderLight.
	struct OccluderLight
	{
		float3 PositionWS;
		float Radius;
		float Softness;
		float3 pad0;
	};
	static_assert(sizeof(OccluderLight) == 32);

	static constexpr std::uint32_t kMaxLights = 16;
	static constexpr std::string_view kDepthId = "LightBleedFix::OccluderDepth";

	virtual inline std::string GetName() override { return "Light Bleed Fix"; }
	virtual std::string GetDisplayName() override { return T("feature.light_bleed_fix.name", "Light Bleed Fix"); }
	virtual inline std::string GetShortName() override { return "LightBleedFix"; }
	virtual inline std::string_view GetShaderDefineName() override { return "LIGHT_BLEED_FIX"; }
	virtual inline bool HasShaderDefine(RE::BSShader::Type t) override { return t == RE::BSShader::Type::Lighting; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }

	/** @brief The subtitle under the feature's name in the settings header; no key features. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.light_bleed_fix.description", "Community Shaders integration feature for Light Bleed Fix"), {} };
	}

	/** @brief Disables the feature when the Light Bleed Fix plugin is not installed. */
	virtual void PostPostLoad() override;
	virtual void SetupResources() override;
	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	virtual bool IsCore() const override { return true; }

	/** @brief Render thread, before the frame's lights are written: gives the marked lights nearest to a_eye a cube each. */
	void TakeLights(const std::vector<LightLimitFix::CapturedLight>& a_lights, const RE::NiPoint3& a_eye);
	/** @brief Render thread. The light flag bits that name a_light's cube, 0 without one. */
	std::uint32_t CubeBits(const RE::BSLight* a_light, const RE::NiPoint3& a_position) const;
	/** @brief Render thread. The cubes' lights, in the shader's layout. */
	std::span<const OccluderLight> Table() const { return table; }

	Settings settings;

private:
	/// A light and the cube it shows. Render thread.
	struct Slot
	{
		const RE::BSLight* light = nullptr;
		RE::NiPoint3 position{};
		float radius = 0.0f;
		std::uint64_t first = 0;  // the light's first request here
		std::uint64_t stamp = 0;  // and its last
		RE::NiPoint3 shownPosition{};
		float shownRadius = 0.0f;  // 0 until a cube of the light is there
	};

	/// A cube that is wanted round a light.
	struct Request
	{
		std::uint32_t slot = 0;
		std::uint64_t stamp = 0;
		RE::NiPoint3 position{};
		float radius = 0.0f;
	};

	/// A cube on its way to the texture.
	struct Made
	{
		Request request;
		std::uint64_t write = 0;
	};

	/// What the game thread last had drawn for a slot.
	struct Drawn
	{
		std::uint64_t stamp = 0;
		std::size_t scene = 0;  // hash of the references in reach
		bool due = false;
	};

	void Capture();
	void Scan(RE::TES& a_tes, const std::vector<Request>& a_requests);
	void Start(RE::TES& a_tes, const Request& a_request);

	std::array<Slot, kMaxLights> slots{};
	std::array<OccluderLight, kMaxLights> table{};
	std::uint64_t stamps = 0;

	std::array<Drawn, kMaxLights> drawn{};
	std::uint32_t captures = 0;

	std::mutex lock;
	std::vector<Request> requests;
	std::vector<Made> made;

	std::unique_ptr<GraphResources::Texture2D> depth;
	std::shared_ptr<RenderGraph::TextureUploads> uploads;
	RenderGraph::Frame::DeclaredClient client;
	std::atomic<bool> busy = false;
	std::jthread worker;
};
