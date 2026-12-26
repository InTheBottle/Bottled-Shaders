#pragma once
// One-time CI smoke test: no Neural Rendering behavior changes.

#include "Feature.h"
#include "NeuralRendering/ModelScale.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

/**
  * @brief DLSS Neural Rendering (NGX Feature 18). ORGNeuralRendering runs it on the render graph.
 */
struct NeuralRendering : Feature
{
	virtual inline std::string GetName() override { return "Neural Rendering"; }
	virtual std::string GetDisplayName() override { return T("feature.neural_rendering.name", "Neural Rendering"); }
	virtual inline std::string GetShortName() override { return "NeuralRendering"; }
	virtual std::string_view GetShaderDefineName() override { return "NEURAL_RENDERING"; }
	virtual bool HasShaderDefine(RE::BSShader::Type a_type) override { return a_type == RE::BSShader::Type::Lighting || a_type == RE::BSShader::Type::Grass; }
	virtual inline bool IsCore() const override { return false; }
	virtual inline std::string_view GetCategory() const override { return FeatureCategories::kDisplay; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.neural_rendering.description", "Enhance lighting, color, and detail with DLSS Neural Rendering. Requires a compatible nvngx_dlssnr.dll."),
			{ T("feature.neural_rendering.key_feature_1", "Enhance the image before or after upscaling, or at the final image stage"),
				T("feature.neural_rendering.key_feature_2", "Adjust enhancements and protect neutral colors by material"),
				T("feature.neural_rendering.key_feature_3", "Adjust resolution to balance quality and performance"),
				T("feature.neural_rendering.key_feature_4", "Matched on/off comparison screenshots") } };
	}

	/** @brief Per-material multipliers and toggles applied by the local colour resolve. */
	struct CategoryStrengths
	{
		float colorStrength = 1.0f;
		float transferStrength = 1.0f;
		/// Per-category multipliers on broad relighting and detail contrast. Equal values scale the entire
		/// luminance edit.
		float broadLuminosity = 1.0f;
		float detailLuminosity = 1.0f;
		/// Limit this category's chroma change to saturation on renderer-neutral pixels (see ResolveNeuralColor).
		/// Off by default; Hair enables it.
		bool hueGuard = false;
		/// Multipliers on Local Tone and Local Structure Strength inside the model, through the DLSSNR control
		/// mask. Any value other than one on any category switches the model to the mask.
		float localTone = 1.0f;
		float localStructure = 1.0f;
	};

	/**
	 * @brief Settings slots of the categories encoded in the deferred Masks2 target, mirrored by
	 * NeuralRenderingCategories.hlsli.
	 *
	 * The first seven are materials. From kEverythingElseGroup on they are object groups, stored beside
	 * the material. Every pixel has one of each, and its group's strengths multiply its material's.
	 */
	enum class MaterialCategory : std::uint32_t
	{
		kEverythingElse = 0,
		kSkin,
		kHair,
		kEyes,
		kFoliage,
		kLandscape,
		kEquipment,
		kEverythingElseGroup,
		kPlayer,
		kNpc,
		kCreature,
		kCount
	};

	/** @brief The actor a drawn reference is. */
	enum class Owner : std::uint32_t
	{
		kNone = 0,
		kPlayer,
		kPlayerCreature,  ///< The player, while their race lacks the ActorTypeNPC keyword.
		kNpc,
		kCreature,  ///< Actors whose race lacks the ActorTypeNPC keyword.
	};

	static constexpr std::size_t kMaterialCategoryCount = static_cast<std::size_t>(MaterialCategory::kCount);
	/// Slots below this are materials; the rest are object groups, in NeuralRenderingCategories.hlsli order.
	static constexpr std::size_t kMaterialSlotCount = static_cast<std::size_t>(MaterialCategory::kEverythingElseGroup);
	using CategoryStrengthArray = std::array<CategoryStrengths, kMaterialCategoryCount>;

	/** @brief How the colour the model edits is encoded; mirrored by ColorTransfer.hlsli. */
	enum class ColorDomain : uint32_t
	{
		kSceneLinear = 0,   ///< Linear, open-ended HDR scene colour (every pre-tonemap placement).
		kDisplayGamma = 1,  ///< Finished gamma-2.2 display-referred frame, 0-1 in SDR (Finished Image).
		/// Pre-tonemap gamma-encoded color with Linear Lighting off; decode using kNeuralSceneGamma.
		kSceneGamma = 2,
	};

	/** @brief Where in the frame Neural Rendering runs (Settings::placement). */
	enum class Placement : uint32_t
	{
		kBeforeUpscaling = 0,
		kAfterUpscaling = 1,
		kSeparateUpscaling = 2,
		kFinishedImage = 3,
	};

	/**
	 * @brief Preset values applied to Settings; subsequent edits are tracked by MatchesPreset().
	 */
	enum class Preset : uint32_t
	{
		kFull = 0,         ///< The model's own answer applied in full; the default.
		kVanillaPlus = 1,  ///< Legacy proxy, luminance-only edit capped at one stop.
		kCount
	};

	static constexpr std::size_t kPresetCount = static_cast<std::size_t>(Preset::kCount);

	/**
	 * @brief How the scene-linear placements build the image the model sees (Settings::proxyCurve).
	 *
	 * No effect on Finished Image, whose proxy is the finished frame itself. Mirrored by
	 * ColorTransfer.hlsli (kNeuralProxyCurve*).
	 */
	enum class ProxyCurve : uint32_t
	{
		kDisplayMatched = 0,  ///< The ISHDR replica, or the ACES fallback when grading cannot be captured.
		kNeutwo = 1,          ///< Exposed scene linear through the RenoDX Neutwo curve, then the domain encode.
		kLegacy = 2,          ///< Per-channel Reinhard, no exposure, no Linear Lighting decode.
		kCount
	};

	/**
	 * @brief Display transform used by pre-tonemap proxies. Defaults to no exposure or grading; ignored
	 * for display gamma.
	 */
	struct DisplayTransform
	{
		bool vanillaGrading = false;                        ///< The vanilla tonemap owns the frame and the ISHDR constants below are valid.
		float param[4]{};                                   ///< ISHDR Param: y white point, z Hejl-Burgess-Dawson.
		float cinematic[4]{};                               ///< ISHDR Cinematic: x saturation, z contrast, w brightness.
		float tint[4]{};                                    ///< ISHDR Tint: xyz colour, w amount.
		bool postProcessExposure = false;                   ///< Post Processing's Histogram Auto Exposure is active downstream.
		float postProcessAdaptedLuminance = 0.18f;          ///< Post Processing's latest adapted luminance read back.
		float postProcessExposureScale = 0.18f;             ///< 0.18 * exp2(exposure compensation).
		float postProcessAdaptationRange[2]{ 0.0f, 1.0f };  ///< Linear clamp range of the adapted luminance.
	};

	/** @brief Per-evaluation settings handed to the backend. */
	struct Options
	{
		uint32_t style = 3;
		uint32_t network = 0;
		float intensity = 0.8f;
		float colorStrength = 1.0f;
		/// Weight of the model's edit (0..2): zero leaves the frame untouched, one applies it exactly.
		float transferStrength = 1.0f;
		/// Multiplier on the edge-aware low-frequency luminance edit; does not affect chroma.
		float broadLuminosity = 1.0f;
		/// Multiplier on the remaining luminance detail. Band passes are skipped when effective Broad and
		/// Detail strengths match for every category.
		float detailLuminosity = 1.0f;
		/// Band blur radius in native model texels (2..32), scaled to preserve screen coverage. Used only when
		/// bands differ.
		float bandRadius = 8.0f;
		/// Two-sided luminance-ratio limit (1/maxRatio..maxRatio), enabled by ratioGuardEnabled. One prevents
		/// luminance changes.
		float maxRatio = 2.0f;
		/// Enable the luminance-ratio limit to reduce unstable brightness changes.
		bool ratioGuardEnabled = false;
		/// Per-material strength multipliers and neutral-color guards, combined with global strengths.
		CategoryStrengthArray categoryStrengths{};
		/// Fade lower-resolution edits at depth silhouettes to reduce background bleed. No effect at native
		/// scale.
		bool depthAwareResolve = false;
		/// Evaluate every other frame and reproject the previous edit between evaluations.
		bool alternateFrames = false;
		float localToneStrength = 1.0f;
		float localStructureStrength = 1.0f;
		float skinStructureStrength = -1.0f;
		bool automaticMask = true;
		/// Show raw material categories instead of the resolved image. Model evaluation still runs.
		bool debugCategoryView = false;
		/// Write raw model output, retaining renderer alpha. Supported only in display gamma; bypasses
		/// strengths and guards.
		bool rawModelOutput = false;
		/// Debug view: mark pixels the ratio guard clamped (red brighten, blue darken).
		bool debugGuardClamp = false;
		/// Debug views of the luminosity bands (mid-grey = no change, +-2 stops). Only meaningful while the bands differ.
		bool debugBroadBand = false;
		bool debugDetailBand = false;
		/// Enable staged peak-luminance readback for the settings UI.
		bool measureModelPeak = false;
		bool reset = false;

		/// Color projection jitter in render pixels: raster position = unjittered position + offset. Zero for
		/// resolved color; the backend compensates before evaluation.
		float jitterOffsetX = 0.0f;
		float jitterOffsetY = 0.0f;

		/// Guide jitter relative to color, in guide texels. Zero when both rasters share jitter; set after
		/// upscaling.
		float guideJitterOffsetX = 0.0f;
		float guideJitterOffsetY = 0.0f;

		/// Per-axis model scale (NeuralRenderingModelScale::kMinimum..kMaximum). Above one the scene is enlarged
		/// for the model. Changes are debounced before rebuilding shared resources.
		float resolutionScaleX = 1.0f;
		float resolutionScaleY = 1.0f;

		/// Input/output color encoding. The resolve applies enhancements in decoded linear light.
		ColorDomain colorDomain = ColorDomain::kSceneLinear;

		/// How the scene-linear placements build the proxy; ignored by Finished Image.
		ProxyCurve proxyCurve = ProxyCurve::kDisplayMatched;

		/// Captured ISHDR grading and Post Processing exposure for pre-tonemap proxies. Finished Image uses
		/// identity.
		DisplayTransform display{};

		/// HDR display peak relative to paper white, used for display-gamma highlight rolloff. Zero for SDR and
		/// scene domains.
		float highlightWhite = 0.0f;

		/// Split-screen comparison split as a fraction of the frame width (see CompareView);
		/// negative disables it.
		float wipePosition = -1.0f;
		/// DLSS-SR quality/preset mirrored from Upscaling for Separate Upscaling; ignored otherwise.
		uint32_t superResolutionQualityMode = 1;
		uint32_t superResolutionPreset = 0;
	};

	struct Settings
	{
		bool enabled = false;
		/// Which preset the current values came from (see Preset). Never re-applied on load:
		/// the stored values win, and the UI marks the preset "(modified)" where they differ.
		uint preset = static_cast<uint>(Preset::kFull);
		/// Name of the user preset the current values came from (see UserPreset); empty when they
		/// came from the built-in @ref preset. Like @ref preset, never re-applied on load.
		std::string userPreset;
		/// Show the settings that shape the edit itself rather than where and how big it runs.
		bool showAdvanced = false;
		uint placement = static_cast<uint>(Placement::kFinishedImage);
		uint style = 0;  // 0=Default, 1=Natural, 2=Cinematic
		/// 0=Performance (the runtime's smaller, faster model), 1=Quality (the older model). Rebuilds the model.
		uint network = 0;
		float intensity = 1.0f;
		float colorStrength = 1.0f;
		/// How the scene-linear placements build the proxy (see ProxyCurve).
		uint proxyCurve = static_cast<uint>(ProxyCurve::kDisplayMatched);
		float localToneStrength = 1.0f;
		float localStructureStrength = 1.0f;
		float skinStructureStrength = -1.0f;
		bool automaticMask = true;
		uint resolutionMode = 0;  // 0=Uniform scale, 1=Per-axis (experimental anamorphic) scale
		float resolutionScale = 1.0f;
		float resolutionScaleX = 1.0f;
		float resolutionScaleY = 1.0f;
		float transferStrength = 1.0f;
		/// Smooth and remaining halves of the luminance edit (see Options::broadLuminosity).
		float broadLuminosity = 1.0f;
		float detailLuminosity = 1.0f;
		float bandRadius = 8.0f;  // Model texels; only used while the two above differ.
		float maxRatio = 2.0f;    // Two-sided guard on the model/proxy luminance ratio (1/x..x).
		// Off by default: Max Ratio is not applied, so a large, correct light/dark swing is never capped.
		bool ratioGuardEnabled = false;
		CategoryStrengths everythingElseStrengths;
		// Full damps skin colour: the model's own skin tint is its most visible overreach.
		CategoryStrengths skinStrengths{ 0.6f, 1.0f, 1.0f, 1.0f, false };
		// Hair is the only category that hue-guards its chroma change by default.
		CategoryStrengths hairStrengths{ 1.0f, 1.0f, 1.0f, 1.0f, true };
		CategoryStrengths eyesStrengths;
		CategoryStrengths foliageStrengths;
		CategoryStrengths landscapeStrengths;
		CategoryStrengths equipmentStrengths;
		/// Object groups; neutral by default, so the material strengths apply unchanged.
		CategoryStrengths everythingElseGroupStrengths;
		CategoryStrengths playerStrengths;
		CategoryStrengths npcStrengths;
		CategoryStrengths creatureStrengths;
		bool depthAwareResolve = false;  // Experimental; see Options::depthAwareResolve.
		bool alternateFrames = false;
		/// Debug view: render the classified material category instead of the model's edit.
		bool debugCategoryView = false;
		bool rawModelOutput = false;  // Diagnostic: skip the resolve, write Feature 18's answer directly (Finished Image only).
	};

	Settings settings;

	/**
	 * @brief Preset-owned settings. Excludes enable, model resolution, alternate frames, Advanced
	 * visibility, and runtime comparison controls.
	 */
	struct PresetValues
	{
		uint placement;
		uint style;
		uint network;  ///< Same values as Settings::network.
		float intensity;
		float localToneStrength;
		float localStructureStrength;
		float skinStructureStrength;
		bool automaticMask;
		uint proxyCurve;
		float colorStrength;
		float transferStrength;
		float broadLuminosity;
		float detailLuminosity;
		float bandRadius;
		bool ratioGuardEnabled;
		float maxRatio;
		bool depthAwareResolve;
		CategoryStrengthArray categories;
	};

	/** @brief The preset table, indexed by Preset. */
	static const PresetValues& GetPreset(Preset a_preset);

	/**
	 * @brief Apply preset values and record the selection. Artistic tuning updates on the next evaluation;
	 * model-raster changes follow the backend's resolution debounce.
	 */
	void ApplyPreset(Preset a_preset);

	/**
	 * @brief Compare settings against a preset, excluding Placement and NR Intensity. Float tolerance is
	 * 1e-4.
	 */
	bool MatchesPreset(Preset a_preset) const;

	/** @brief The values the current @ref settings would store as a preset. */
	PresetValues CapturePresetValues() const;

	/**
	 * @brief Writes @p a_values into @ref settings without changing which preset is recorded
	 *        as their source (Settings::preset / Settings::userPreset).
	 */
	void ApplyPresetValues(const PresetValues& a_values);

	/** @brief MatchesPreset() against any value table, e.g. a user preset's. */
	bool MatchesPresetValues(const PresetValues& a_values) const;

	/**
	 * @brief User preset stored as a named JSON file in UserPresetDirectory(). Missing values default to
	 * Full; values are sanitized on load.
	 */
	struct UserPreset
	{
		std::string name;  ///< UTF-8; also the file's stem.
		PresetValues values;
	};

	/** @brief Data/SKSE/Plugins/CommunityShaders/NeuralRendering/Presets. */
	static std::filesystem::path UserPresetDirectory();

	/** @brief Re-reads every preset file; unreadable or malformed files are skipped with a warning. */
	void RefreshUserPresets();

	/** @brief The loaded user preset named @p a_name (exact match), or nullptr. */
	const UserPreset* FindUserPreset(std::string_view a_name) const;

	/** @brief Writes @p a_values into @ref settings and records @p a_preset as their source. */
	void ApplyUserPreset(const UserPreset& a_preset);

	/**
	 * @brief Creates or overwrites the preset file named @p a_name and updates the loaded list.
	 * @return False (logged) when the file cannot be written.
	 */
	bool WriteUserPreset(const std::string& a_name, const PresetValues& a_values);

	/**
	 * @brief Renames a user preset's file, following it in Settings::userPreset if it is active.
	 * @return False (logged) when the file cannot be renamed.
	 */
	bool RenameUserPreset(const std::string& a_from, const std::string& a_to);

	/**
	 * @brief Deletes a user preset's file; if it was active, the label falls back to the
	 *        built-in Settings::preset while the current values stay as they are.
	 * @return False (logged) when the file cannot be removed.
	 */
	bool DeleteUserPreset(const std::string& a_name);

	/**
	  * Runtime-only comparison aids; never saved.
	 */
	struct CompareView
	{
		bool wipe = false;          ///< Split screen: left of wipePosition shows the frame without Neural Rendering.
		float wipePosition = 0.5f;  ///< Split position as a fraction of the frame width.
		/// Keep re-evaluating one captured frame instead of the live one, so tuning changes can
		/// be judged on an identical image. Supported by Finished Image and After Upscaling.
		bool frameHold = false;
	};
	CompareView compareView;

	/**
	  * Runtime-only debug views and readbacks; never saved.
	 */
	struct DebugState
	{
		bool guardClampView = false;  ///< Mark the pixels the ratio guard actually clamped.
		bool broadBandView = false;   ///< Show the smooth half of the model's luminance edit.
		bool detailBandView = false;  ///< Show the remainder.
		bool measurePeak = false;     ///< Read the model answer's peak luminance back each frame.
	};
	DebugState debugState;

	NeuralRendering();
	~NeuralRendering();

	NeuralRendering(const NeuralRendering&) = delete;
	NeuralRendering& operator=(const NeuralRendering&) = delete;

	// Feature interface overrides
	virtual void DrawSettings() override;
	virtual void SaveSettings(json& o_json) override;
	virtual void LoadSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	virtual void SetupResources() override;
	virtual void DataLoaded() override;

	// ---- Runtime (NGX Feature 18) ----

	/**
	 * @brief Checks whether a usable nvngx_dlssnr.dll can be found and loaded.
	 * @return True when the runtime probe succeeded; the probe runs once and its result is cached.
	 */
	bool IsAvailable() const;

	/**
	 * @brief Checks whether Feature 18 has produced at least one successful frame.
	 * @return True after a successful evaluation; false does not imply the runtime is absent.
	 */
	bool IsFeatureAvailable() const;

	/** @brief Whether Raw Model Output applies: only Finished Image shows it, and the setting outlives a placement change. */
	bool ShowsRawModelOutput() const;

	/**
	 * @brief Delayed resolve diagnostics, updated only while measurement is enabled.
	 */
	struct DebugReadback
	{
		float modelPeakLuminance = 0.0f;   ///< Peak luminance of the model's answer, in model-space units.
		float guardClampedPercent = 0.0f;  ///< Share of resolved pixels the ratio guard actually clamped.
		bool valid = false;
	};
	DebugReadback GetDebugReadback() const;

	// ---- Frame (ORGNeuralRendering, PostChain) ----

	/** @brief Before a world frame's post chain: plan the frame and advance a comparison. */
	void BeginFrame();

	/** @brief After a world frame's post chain: queue the comparison's screenshots. */
	void EndFrame();

	/** @brief Add what depends on where in the frame a_placement runs: jitter, colour encoding and display transform. */
	void PlaceOptions(Options& a_options, Placement a_placement) const;

	// ---- Material categories (DrawcallLimitFix/Integrations/NeuralRendering) ----

	/** @brief Who a_reference is. Game thread. */
	Owner OwnerOf(const RE::TESObjectREFR& a_reference) const;

	/** @brief Whether a_name is a hair or facial hair head part, or an extra part of one (hairlines). */
	bool IsHairHeadPart(std::string_view a_name) const;

	// ---- Controls (Menu hotkeys and settings UI) ----

	/**
	 * @brief Reset NR and DLSS histories together on the next frame.
	 */
	void RequestHistoryReset();

	/** @brief Requests a Neural Rendering on/off comparison screenshot pair; captured over the next few rendered frames. */
	void RequestComparisonCapture();

private:
	/** @brief Upscaling is loaded and resolves to DLSS this frame (the only upscaler NR runs with). */
	bool IsDLSSActive() const;
	bool IsPlacement(Placement a_placement) const { return settings.placement == static_cast<uint>(a_placement); }

	/**
	 * @brief Builds the placement-independent Neural Rendering options from the current settings.
	 *
	 * PlaceOptions adds the rest.
	 */
	Options MakeOptions() const;

	/**
	 * @brief Combine captured vanilla exposure/grading with active Post Processing auto exposure.
	 */
	DisplayTransform MakeDisplayTransform() const;

	/** @brief Neural Rendering's switch this frame. A comparison runs its own. */
	bool RunsThisFrame() const;

	/** @brief Whether any category has its own model Local Tone or Local Structure, which takes the control mask. */
	bool UsesControlMask() const;

	/**
	 * @brief Drive the comparison capture.
	 * @param a_framePhaseStart True before the frame's post chain, false after it.
	 */
	void ServiceComparison(bool a_framePhaseStart);

	/** @brief Loaded user presets, sorted by name; see RefreshUserPresets(). */
	std::vector<UserPreset> userPresets;
	bool userPresetsLoaded = false;

	/** Runtime state of the preset name and delete popups; never saved. */
	struct PresetEditor
	{
		enum class Action
		{
			kNone,
			kSaveAsNew,  ///< Store the current values under a new name.
			kCopy,       ///< Store the active preset's stored values under a new name.
			kRename,     ///< Rename the active user preset.
		};
		Action action = Action::kNone;
		bool popupOpen = false;
		bool openRequested = false;
		std::string name;        ///< The name being typed.
		std::string renameFrom;  ///< kRename only.
		PresetValues source{};   ///< kSaveAsNew / kCopy: the values to store.
		std::string error;       ///< Shown inside the name popup.
		std::string status;      ///< Shown under the preset buttons (a failed Save or Delete).
		std::string deleteName;  ///< The preset the delete confirmation is about.
	};
	PresetEditor presetEditor;

	/** @brief Draws the preset combo, Reset to preset, and the save/copy/rename/delete buttons. */
	void DrawPresetControls();

	/** @brief Draws the preset name and delete confirmation popups, outside any disabled block. */
	void DrawPresetPopups();

	/** @brief Opens the name popup for @p a_action, pre-filled with @p a_name. */
	void OpenPresetNamePopup(PresetEditor::Action a_action, std::string a_name, const PresetValues& a_source);

	/**
	 * @brief Why @p a_name cannot name a new preset, or nullptr when it can.
	 * @param a_name The sanitized name.
	 * @param a_renameFrom The preset being renamed (it may keep its own name), or empty.
	 */
	const char* PresetNameProblem(const std::string& a_name, const std::string& a_renameFrom) const;

	/** @brief Draws one per-category strengths tree node in the settings UI. */
	void DrawCategoryStrengths(const char* a_id, const char* a_label, CategoryStrengths& a_strengths, const char* a_tooltip = nullptr);

	/** @brief Every per-category block of @ref settings in MaterialCategory order. */
	std::array<CategoryStrengths*, kMaterialCategoryCount> CategorySettings();
	std::array<const CategoryStrengths*, kMaterialCategoryCount> CategorySettings() const;

	/**
	 * @brief Whether any category has different effective Broad and Detail strengths (global times
	 * category).
	 */
	bool BandsSeparated() const;

	/**
	 * @brief The category codes whose pixels the current settings would change, one bit per code at
	 * material | group << 3 (as CategoryPresenceCS.hlsl reports them).
	 *
	 * A code is unaffected when its Transfer Strength is zero, or when its model Local Tone and Local
	 * Structure are both zero; each value is global times material times group, as the decode and the
	 * control mask apply them.
	 */
	std::uint32_t AffectedCategoryCodes() const;

	/**
	 * @brief Decide whether Neural Rendering stands down this frame because nothing on screen would
	 * change (see @ref idle). Called from BeginFrame().
	 */
	void UpdateIdle();

	/** @brief The stored proxy curve, or Display-matched when it is out of range. */
	ProxyCurve ResolveProxyCurve() const;

	/**
	 * @brief Whether kMAIN holds linear light this frame.
	 *
	 * Linear Lighting's setting, except on the flat world map, where Linear Lighting stands
	 * down (the same test HDR Display's BuildHDRData applies).
	 */
	static bool IsLinearLightingActive();

	/**
	 * @brief Pre-tonemap color domain: linear with Linear Lighting, gamma otherwise. Legacy retains scene-
	 * linear handling for compatibility.
	 */
	ColorDomain SceneColorDomain(ProxyCurve a_curve) const;

	/** The first use of the vanilla grading is logged once so its values can be checked against the game's imagespace. */
	mutable bool displayTransformLogged = false;

	/** Resolved once in DataLoaded(); identifies humanoid races for the Equipment category. */
	RE::BGSKeyword* actorTypeNPCKeyword = nullptr;
	/** Lower-case editor IDs, built once in DataLoaded(). Head part nodes are named by them. */
	std::unordered_set<std::string> hairHeadParts;

	/** Nothing on screen would change this frame, so the model does not run. The first evaluation afterwards resets history. */
	bool idle = false;
	/** Consecutive frames whose latest presence scan held no affected code. */
	uint32_t unaffectedFrames = 0;
	/** Whether this frame scans for the category codes on screen (see UpdateIdle()). */
	bool scanCategories = false;
	bool holdWasActive = false;

	/** Set by RequestHistoryReset(); consumed by BeginFrame() into resetThisFrame. */
	std::atomic<bool> pendingReset{ false };
	bool resetThisFrame = false;

	std::atomic<bool> comparePending{ false };
	/** Render thread only. The off image is warmed up, captured and held, then the on image. */
	enum class CompareStep
	{
		kNone,
		kOffWarmUp,
		kOffCaptured,
		kOnWarmUp,
		kOnCaptured,
	};
	CompareStep compareStep = CompareStep::kNone;
	uint32_t compareFrames = 0;
	std::string compareStamp;

	class MenuOpenCloseEventHandler : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		virtual RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override;
		static bool Register();
	};
};
