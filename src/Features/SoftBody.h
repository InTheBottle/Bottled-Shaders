#pragma once

#include "Feature.h"

namespace SoftBodyProviders
{
	struct Publication;
	struct Shape;
}

/** @brief Draws skinned meshes using the frame's published per-vertex deformation records. */
struct SoftBody : Feature
{
	virtual inline std::string GetName() override { return "Soft Body"; }
	virtual inline std::string GetDisplayName() override { return T("feature.soft_body.name", "Soft Body"); }
	virtual inline std::string GetShortName() override { return "SoftBody"; }
	virtual inline std::string_view GetShaderDefineName() override { return "SOFT_BODY"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kCharacters; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.soft_body.description", "Draws the deformation a soft body plugin simulates for skinned meshes."),
			{ T("feature.soft_body.key_feature_1", "Lighting, motion vectors, depth and shadows all follow the deformed shape.") } };
	}

	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/** @brief One published shape, and the publication that keeps it. */
	struct FrameShape
	{
		std::shared_ptr<const SoftBodyProviders::Publication> publication;
		const SoftBodyProviders::Shape* shape = nullptr;
	};

	/** @brief Render thread, once a frame. Samples each provider and gives the newest shapes, one for a geometry, by geometry. */
	std::vector<FrameShape> SampleFrame();
	/** @brief How far the curve takes a point off its triangle, 0 .. 1. 0 while the triangles stay flat. */
	float CurveStrength() const { return settings.Curved ? std::clamp(settings.CurveStrength, 0.0f, 1.0f) : 0.0f; }
	/** @brief The length on screen, in pixels, of the pieces an edge is cut into. */
	float CurvePixels() const;
	/** @brief Render thread. The shapes the frame draws deformed, and the layers of other mods drawn over them. For the settings page. */
	void NoteDrawn(uint32_t a_shapes, uint32_t a_layers);

	struct Settings
	{
		float PressureBlanch = 0.35f;
		bool Curved = true;
		float CurvePixelsPerSegment = 10.0f;
		float CurveStrength = 0.75f;
	} settings;

	/// Mirrored by SharedData::SoftBodySettings.
	struct alignas(16) CommonBufferData
	{
		float PressureBlanch;
		uint DebugView;
		float pad[2];
	};
	STATIC_ASSERT_ALIGNAS_16(CommonBufferData);

	/** @brief The settings in the form the lighting shader reads. */
	CommonBufferData GetCommonBufferData() const;

private:
	uint64_t frame = 0;

	enum class DebugView : uint
	{
		Off,
		Pressure,
		Stretch,
		Curve
	};
	DebugView debugView = DebugView::Off;

	// Shown on the settings page
	std::atomic<bool> publishing = false;
	std::atomic<uint32_t> publishedShapes = 0;
	std::atomic<uint32_t> drawnShapes = 0;
	std::atomic<uint32_t> drawnLayers = 0;
};
