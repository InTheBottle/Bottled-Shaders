#pragma once

#include "PostProcessFeature.h"

#include "Buffer.h"
#include "Utils/SceneBlend.h"

struct LUT : PostProcessFeature
{
	virtual inline std::string GetType() const override { return "LUT"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.lut.name", "LUT"); }
	virtual inline std::string GetDesc() const override { return T("feature.post_processing.lut.description", "Look-up table application."); }
	virtual inline bool DrawAfterColorGrading() const override { return true; }

	int LutType = -1;  // -1 - null, 0 - 1d luma, 1 - 1d per channel, 2 - 3d in 2d, 3 - 3d
	/// Cube edge of the loaded 3d-in-2d LUT and how many strips its file stacks (an atlas has several).
	int lutTile = 0;
	int lutRows = 1;

	std::string errMsg = "";
	std::string tempPath = "";
	/// Which page (baseline or one scene context) tempPath was last filled for.
	std::string tempPathPage;
	/// Source of the last disk read, so scene applies reload only when the path or active pack changes.
	std::string attemptedPath;
	std::string attemptedPackId;

	/// A LUT stacked on top of the base grade, ENB style: color = lerp(color, LUT(color), Weight), in layer order.
	struct LutLayer
	{
		std::string Path = "";
		float Weight = 0.f;
		/// The LUT expects gamma-encoded input, as ENB, Resolve and Photoshop LUTs do.
		bool GammaInput = false;
		/// Row to use when the file is an atlas of stacked LUT strips.
		int AtlasRow = 0;
	};

	struct Settings
	{
		std::string LutPath = "";
		float3 InputMin{ 0.f };
		float3 InputMax{ 1.f };
		float Strength = 1.f;
		/// Weather and time-of-day scene LUTs: each state's value is { "Path": ... }. LutPath takes the weight they leave.
		SceneBlend LutBlend;
		/// LutPath and the scene LUTs expect gamma-encoded input.
		bool GammaInput = false;
		/// Row of LutPath to use when the file is an atlas of stacked LUT strips.
		int AtlasRow = 0;
		LutLayer Layer1;
		LutLayer Layer2;
		LutLayer Layer3;
		LutLayer Layer4;
		LutLayer Layer5;
		LutLayer Layer6;
	} settings;

	static constexpr size_t kBlendSlots = 4;
	static constexpr size_t kLayers = 6;
	std::array<LutLayer*, kLayers> Layers()
	{
		return { &settings.Layer1, &settings.Layer2, &settings.Layer3, &settings.Layer4, &settings.Layer5, &settings.Layer6 };
	}
	/// Typed paths, applied by each layer's Load button.
	std::array<std::string, kLayers> layerTempPaths;

	struct alignas(16) LUTCB
	{
		float3 InputMin;
		float Strength;
		float3 InputMax;
		int LutType;
		float4 SlotWeights;
		int SlotTypes[kBlendSlots];
		float BaseWeight;
		int GammaInput;
		int BaseTile;
		int BaseRow;
		// Padded to 8 so each array fills two float4 registers.
		float LayerWeights[8];
		int LayerTypes[8];
		int LayerTiles[8];
		int LayerRows[8];
		int LayerGamma[8];
		int SlotTiles[kBlendSlots];
	};
	static_assert(sizeof(LUTCB) == 256, "LUTCB must match lut.ps.hlsl");
	eastl::unique_ptr<ConstantBuffer> lutCB = nullptr;

	eastl::unique_ptr<Texture2D> texLUT2D = nullptr;
	eastl::unique_ptr<Texture3D> texLUT3D = nullptr;

	struct LoadedLut
	{
		int type = -1;
		/// Edge length of one LUT cube in a strip or atlas, and how many strips the atlas stacks.
		int tile = 0;
		int rows = 1;
		eastl::unique_ptr<Texture2D> tex2D;
		eastl::unique_ptr<Texture3D> tex3D;
		std::string error;
	};
	/// Scene and layer LUTs by path. Failed loads stay in, so a bad path is not re-read every frame.
	std::unordered_map<std::string, LoadedLut> blendCache;
	std::string blendCachePackId;

	struct BlendSlot
	{
		const LoadedLut* lut = nullptr;
		float weight = 0.f;
	};
	/** @brief The cached LUT for a path, loading it on first use. The cache empties when the active pack changes. */
	const LoadedLut* GetCachedLut(const std::string& path);
	/** @brief The heaviest loaded scene LUTs, at most kBlendSlots, keeping the blend's total weight. */
	std::vector<BlendSlot> ResolveBlendSlots();
	/** @brief Loads one LUT file, resolved against the active pack. On failure only error is set. */
	static LoadedLut LoadLutFile(const std::string& requestedPath);

	winrt::com_ptr<ID3D11PixelShader> lutPS = nullptr;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	void CompileRasterShaders();

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;
	void UpdateTexture();

	virtual void DrawSettings() override;
	/** @brief Path, Load/Clear, weight, gamma and atlas row for one stacked layer. */
	void DrawLayerControls(LutLayer& layer, size_t index);
	void inline Clear()
	{
		LutType = -1;
		lutTile = 0;
		lutRows = 1;
		settings.LutPath = "";
		errMsg = "";
		attemptedPath.clear();
		if (texLUT2D)
			texLUT2D.reset();
		if (texLUT3D)
			texLUT3D.reset();
	}
	/** @brief Loads a LUT from a game-relative, absolute or active-pack-relative path. A failed load keeps the path. */
	void ReadTexture(std::string requestedPath);
	/** @brief Error text for a LUT file that cannot be loaded, or empty when its extension and existence check out. */
	static std::string ValidateLutFile(const std::filesystem::path& resolvedPath);

	virtual void Draw(TextureInfo&) override;
};
