#pragma once

#include "Features/DrawcallLimitFix.h"

#include <atomic>
#include <mutex>

struct FurShells : Feature
{
	virtual inline std::string GetName() override { return "Fur Shells"; }
	virtual std::string GetDisplayName() override { return T("feature.fur_shells.name", "Fur Shells"); }
	virtual inline std::string GetShortName() override { return "FurShells"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kCharacters; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.fur_shells.description", "Grows layered fur on armors and creatures at draw time from the shell textures that fur mesh mods ship, so the layered meshes themselves are no longer needed."),
			{ T("feature.fur_shells.key_feature_1", "Uses the _shell.dds texture next to an armor or creature texture"),
				T("feature.fur_shells.key_feature_2", "Works on any body shape, refit or physics mesh"),
				T("feature.fur_shells.key_feature_3", "Shell count drops with distance"),
				T("feature.fur_shells.key_feature_4", "Adjustable length, density and droop") } };
	}

	struct Settings
	{
		bool Enabled = true;
		uint32_t ShellCount = 12;
		float Length = 1.2f;
		float BodyLength = 0.4f;
		float Droop = 0.15f;
		float RootThreshold = 0.0f;
		float TipThreshold = 1.0f;
		float RootDarkening = 0.6f;
		float ShellColor = 1.0f;
		float FadeStart = 700.0f;
		float FadeEnd = 2500.0f;
		bool HideCoveredFur = true;
		bool OverlayFur = true;
		bool operator==(const Settings&) const = default;
	} settings;

	struct ShellOverride
	{
		bool Enabled = true;
		uint32_t ShellCount = 12;
		float Length = 1.2f;
		float Droop = 0.15f;
		float RootThreshold = 0.0f;
		float TipThreshold = 1.0f;
		float RootDarkening = 0.6f;
		float ShellColor = 1.0f;
		float FadeStart = 700.0f;
		float FadeEnd = 2500.0f;
	};

	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	/** @brief Gives the scene renderer each geometry's fur. */
	virtual void PostPostLoad() override;

private:
	struct ShellData
	{
		ShellOverride values;
		bool overridden = false;
		bool skin = false;
	};

	struct Entry
	{
		RE::BSFixedString name;
		RE::NiSourceTexturePtr shell;
		ShellData* data = nullptr;
		bool emptyOverlay = false;
	};

	/** @brief The skin that a body and the overlays on it share. */
	struct SkinKey
	{
		const RE::NiSkinPartition* partition = nullptr;
		const RE::NiAVObject* rootParent = nullptr;
		bool operator==(const SkinKey&) const = default;
	};
	struct SkinKeyHash
	{
		size_t operator()(const SkinKey& a_key) const { return std::hash<const void*>{}(a_key.partition) ^ (std::hash<const void*>{}(a_key.rootParent) * 31); }
	};

	struct Body
	{
		const RE::BSGeometry* geometry = nullptr;
		DrawcallLimitFix::FurMaterial material;
	};

	/** @brief A geometry that wears fur, or would without a setting or a ghost effect. */
	struct Shape
	{
		RE::NiPointer<RE::BSGeometry> geometry;  // holder: FurShells.Shapes
		const RE::NiSourceTexture* diffuse = nullptr;
		const RE::NiSourceTexture* normal = nullptr;
		SkinKey skin;
		RE::NiSourceTexturePtr shell;
		DrawcallLimitFix::Fur fur;
		bool overlay = false;
		bool ghost = false;
	};

	enum class Resolve
	{
		Done,
		Later,
	};

	static DrawcallLimitFix::Fur FurOf(const RE::BSGeometry& a_geometry, const RE::BSLightingShaderMaterialBase& a_material);
	DrawcallLimitFix::Fur Lookup(const RE::BSGeometry& a_geometry, const RE::BSLightingShaderMaterialBase& a_material);
	void Update();
	void ApplySettings();
	void PruneShapes();
	void LeaveWorld();
	Resolve ResolveShape(const RE::NiPointer<RE::BSGeometry>& a_geometry);
	void SetShape(Shape a_shape, const DrawcallLimitFix::FurMaterial* a_material);
	void DropShape(const RE::BSGeometry* a_geometry);
	void SetBody(const SkinKey& a_key, const RE::BSGeometry* a_geometry, const DrawcallLimitFix::FurMaterial* a_material);
	void QueueSkin(const SkinKey& a_key, const RE::BSGeometry& a_body);
	const Entry* FindEntry(const RE::BSLightingShaderMaterialBase& a_material);
	ShellOverride GetGlobalValues(bool a_skin) const;
	void LoadOverride(const std::string& a_shellPath, ShellData& a_data);
	bool SaveOverride(const std::string& a_shellPath, const ShellOverride& a_values, std::string& a_outputPath);
	void DrawOverrideSettings();
	void UpdateGhostActors();
	bool IsGhostGeometry(const RE::BSGeometry* a_geometry) const;

	std::mutex lock;  // everything below but the UI's and the main thread's own state
	std::unordered_map<std::string, ShellData> shellTextures;
	ankerl::unordered_dense::map<const RE::NiSourceTexture*, Entry> entries;
	ankerl::unordered_dense::map<const RE::BSGeometry*, Shape> shapes;
	std::unordered_map<SkinKey, Body, SkinKeyHash> bodies;
	std::vector<RE::NiPointer<RE::BSGeometry>> queue;  // holder: FurShells.Shapes
	bool valuesChanged = false;  // a shell texture's own values

	// The UI's.
	std::string selectedShellName;
	std::string overrideStatus;
	bool overrideStatusFailed = false;

	// The main thread's.
	Settings applied;
	ankerl::unordered_dense::set<std::string> missingShells;
	std::vector<const RE::Actor*> ghostActors;
	uint32_t resolveBudget = 0;
	uint32_t ticks = 0;
	std::atomic<uint32_t> furCount{ 0 };
};
