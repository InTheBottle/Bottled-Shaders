// SPDX-License-Identifier: GPL-3.0-or-later
// Ported from Truly Night Eye 1.0 by Aswordmaster.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "NightEye.h"

#include "Features/DrawcallLimitFix.h"
#include "Features/FinishedScene.h"
#include "Features/HDRDisplay.h"
#include "Features/ImageSpaceModifiers.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Publication.h"
#include "Utils/UI.h"

#include <Render/LatchBlock.h>

#define I18N_KEY_PREFIX "feature.night_eye."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	NightEye::Settings,
	Enabled,
	Exposure,
	Gamma,
	ShadowLift,
	TintColor,
	TintAmount,
	Glow,
	Vignette,
	Grain,
	TransitionSeconds,
	EyeshineAmount,
	EyeshineColor,
	CustomVFX,
	CustomAmount,
	AnaglyphEnabled,
	AnaglyphAmount,
	AnaglyphHorizontal,
	AnaglyphVertical,
	AnaglyphDesaturation,
	AnaglyphLeftColor,
	AnaglyphRightColor,
	AnaglyphSwap,
	VisionMode,
	ActorVisionAmount,
	ActorVisionBrightness,
	EnemyColor,
	AllyColor,
	NeutralColor);

namespace
{
	struct Range
	{
		float minimum;
		float maximum;
	};
	constexpr Range kUnit{ 0.0f, 1.0f };
	constexpr Range kExposure{ 0.0f, 4.0f };
	constexpr Range kGamma{ 0.2f, 2.0f };
	constexpr Range kShadowLift{ 0.0f, 0.25f };
	constexpr Range kGrain{ 0.0f, 0.1f };
	constexpr Range kTransition{ 0.0f, 2.0f };
	constexpr Range kEyeshine{ 0.0f, 8.0f };
	constexpr Range kSeparation{ -32.0f, 32.0f };
	constexpr Range kActorBrightness{ 0.0f, 4.0f };
	constexpr int kMaximumVisionMode = 2;

	constexpr float kQueryInterval = 0.1f;
	constexpr float kMaximumFrameStep = 0.1f;
	constexpr std::uint32_t kMaximumActorHandles = 4096;

	constexpr const char* kClientId = "cs.night-eye";

	// NIGHT_EYE_RESOURCES order.
	struct PushBlock
	{
		ShaderBindings::Handle scene, sceneSampler, parameters;
	};

	enum GateEntry : std::uint32_t
	{
		kCopyEntry,
		kDrawEntry,
		kGateEntries
	};

	struct ClientKey
	{
		std::shared_ptr<const RasterProgram> program;
		FinishedScene::Target target;

		bool operator==(const ClientKey&) const = default;
	};

	struct ScalarRange
	{
		float NightEye::Settings::* field;
		Range range;
	};
	constexpr std::array kScalarRanges{
		ScalarRange{ &NightEye::Settings::Exposure, kExposure },
		ScalarRange{ &NightEye::Settings::Gamma, kGamma },
		ScalarRange{ &NightEye::Settings::ShadowLift, kShadowLift },
		ScalarRange{ &NightEye::Settings::TintAmount, kUnit },
		ScalarRange{ &NightEye::Settings::Glow, kUnit },
		ScalarRange{ &NightEye::Settings::Vignette, kUnit },
		ScalarRange{ &NightEye::Settings::Grain, kGrain },
		ScalarRange{ &NightEye::Settings::TransitionSeconds, kTransition },
		ScalarRange{ &NightEye::Settings::EyeshineAmount, kEyeshine },
		ScalarRange{ &NightEye::Settings::CustomAmount, kUnit },
		ScalarRange{ &NightEye::Settings::AnaglyphAmount, kUnit },
		ScalarRange{ &NightEye::Settings::AnaglyphHorizontal, kSeparation },
		ScalarRange{ &NightEye::Settings::AnaglyphVertical, kSeparation },
		ScalarRange{ &NightEye::Settings::AnaglyphDesaturation, kUnit },
		ScalarRange{ &NightEye::Settings::ActorVisionAmount, kUnit },
		ScalarRange{ &NightEye::Settings::ActorVisionBrightness, kActorBrightness }
	};

	void Sanitize(NightEye::Settings& a_settings)
	{
		const NightEye::Settings defaults;
		for (const auto& entry : kScalarRanges) {
			auto& value = a_settings.*entry.field;
			value = std::isfinite(value) ? std::clamp(value, entry.range.minimum, entry.range.maximum) : defaults.*entry.field;
		}
		a_settings.VisionMode = std::clamp(a_settings.VisionMode, 0, kMaximumVisionMode);
		for (auto field : { &NightEye::Settings::TintColor, &NightEye::Settings::EyeshineColor, &NightEye::Settings::AnaglyphLeftColor,
				 &NightEye::Settings::AnaglyphRightColor, &NightEye::Settings::EnemyColor, &NightEye::Settings::AllyColor, &NightEye::Settings::NeutralColor }) {
			auto& color = a_settings.*field;
			for (std::size_t component = 0; component < color.size(); ++component)
				color[component] = std::isfinite(color[component]) ? std::clamp(color[component], kUnit.minimum, kUnit.maximum) : (defaults.*field)[component];
		}
	}

	float4 ToFloat4(const std::array<float, 3>& a_color, float a_w)
	{
		return { a_color[0], a_color[1], a_color[2], a_w };
	}

	class EffectVisitor : public RE::MagicTarget::ForEachActiveEffectVisitor
	{
	public:
		explicit EffectVisitor(const std::vector<const RE::EffectSetting*>& a_effects) :
			effects(a_effects) {}

		RE::BSContainer::ForEachResult Accept(RE::ActiveEffect* a_effect) override
		{
			if (a_effect && !a_effect->flags.any(RE::ActiveEffect::Flag::kInactive, RE::ActiveEffect::Flag::kDispelled)) {
				const auto* base = a_effect->GetBaseObject();
				if (base && (std::ranges::find(effects, base) != effects.end() || base->HasArchetype(RE::EffectSetting::Archetype::kNightEye))) {
					found = true;
					return RE::BSContainer::ForEachResult::kStop;
				}
			}
			return RE::BSContainer::ForEachResult::kContinue;
		}

		bool found = false;

	private:
		const std::vector<const RE::EffectSetting*>& effects;
	};

	constexpr auto kEyeWords = std::to_array<std::string_view>({ "eye", "eyes", "eyeball", "eyeballs", "eyegeo", "eyesgeo", "eyemesh", "eyesmesh",
		"maleeyes", "femaleeyes", "eyesmale", "eyesfemale", "facegeneyes" });
	constexpr auto kNonEyeWords = std::to_array<std::string_view>({ "brow", "brows", "lash", "lashes", "lid", "lids", "body", "torso", "head",
		"teeth", "tooth", "socket", "sockets" });

	bool StartsNameWord(std::string_view a_name, std::size_t a_index)
	{
		const auto current = static_cast<unsigned char>(a_name[a_index]);
		const auto previous = static_cast<unsigned char>(a_name[a_index - 1]);
		if (std::isdigit(current) != std::isdigit(previous))
			return true;
		const bool acronymEnd = std::isupper(previous) && a_index + 1 < a_name.size() && std::islower(static_cast<unsigned char>(a_name[a_index + 1]));
		return std::isupper(current) && (std::islower(previous) || acronymEnd);
	}
}

bool NightEye::IsEyeName(std::string_view a_name)
{
	bool hasEyeWord = false;
	for (std::size_t begin = 0; begin < a_name.size();) {
		if (!std::isalnum(static_cast<unsigned char>(a_name[begin]))) {
			++begin;
			continue;
		}
		std::size_t end = begin + 1;
		while (end < a_name.size() && std::isalnum(static_cast<unsigned char>(a_name[end])) && !StartsNameWord(a_name, end))
			++end;
		std::string word(a_name.substr(begin, end - begin));
		std::ranges::transform(word, word.begin(), [](unsigned char a_character) { return static_cast<char>(std::tolower(a_character)); });
		if (std::ranges::find(kNonEyeWords, word) != kNonEyeWords.end())
			return false;
		hasEyeWord |= std::ranges::find(kEyeWords, word) != kEyeWords.end();
		begin = end;
	}
	return hasEyeWord;
}

void NightEye::PostPostLoad()
{
	ImageSpaceModifiers::Install();
	Snapshot::RegisterCapture(&NightEye::Capture);
	Snapshot::Holders::Register({ .name = "NightEye.Relations", .bound = Snapshot::Holders::Bound::World, .side = Snapshot::Holders::Side::Game,
		.count = [] {
			const auto& self = globals::features::nightEye;
			const std::shared_lock lock(self.relationsLock);
			return Snapshot::Holders::Count{ .items = self.relations.size() };
		},
		.holds = "the shader properties of the actors around the player",
		.end = [] { globals::features::nightEye.SetRelations({}); } });
}

void NightEye::SetupResources()
{
	using namespace RenderGraph::Frame;
	eyeshineMasks.SetupResources();
	program = std::make_unique<Observed<Program>>("NightEye.Program");

	const auto copier = FinishedScene::Copier::Create("Night Eye");
	const auto sceneCopy = FinishedScene::DeclareSceneCopy("NightEye::SceneCopy", 1);
	const auto latch = RenderGraph::MakeLatch("cs.night-eye.latch", sizeof(GradeSettings));
	const auto gate = RenderGraph::RunGate::Create("cs.night-eye.gate", kGateEntries);
	client = DeclareClient<ClientKey>(
		kClientId, FinishedScene::TargetDependencies(DependsOn(program->Var())),
		[this](const Inputs& a_in) -> std::optional<ClientKey> {
			const auto* built = program->Get(a_in);
			auto target = FinishedScene::At(a_in);
			if (!built || !built->program || built->format != target.format)
				return std::nullopt;
			return ClientKey{ built->program, std::move(target) };
		},
		[copier, sceneCopy, latch, gate](const ClientKey& a_key, FrameAnchors::ClientDesc& a_client) {
			using namespace RenderGraph::AnchorPasses;
			Builder builder(FrameAnchors::Anchor::EngineDraws, kClientId, FinishedScene::kNightEye, latch, gate);
			copier.Add(builder, "scene-copy", a_key.target.texture, *sceneCopy, 1, kCopyEntry);
			builder.Add(Draw{ .name = "draw",
				.program = a_key.program,
				.bindings = { Bind::Srv(*sceneCopy), Bind::Handle(copier.Sampler()), Bind::Constants(0) },
				.target = a_key.target.texture,
				.gate = kDrawEntry });
			a_client.id = kClientId;
			a_client.passes = builder.TakeOrFatal("Night Eye");
			a_client.gates = { gate };
			a_client.registerResources = [sceneCopy](org::RenderGraph& a_graph) { sceneCopy->Register(a_graph); };
			a_client.active = [] { return FinishedScene::Running() && Snapshot::CurrentBlock<Block>(); };
			a_client.commit = [latch, gate, target = a_key.target](const FrameAnchors::Point&) {
				const auto* block = Snapshot::CurrentBlock<Block>();
				if (!block)
					return;
				auto grade = block->grade;
				grade.BufferDim.x = 1.0f / static_cast<float>(target.size.width);
				grade.BufferDim.y = 1.0f / static_cast<float>(target.size.height);
				grade.BufferDim.w = target.format == rhi::Format::R16G16B16A16_Float || target.format == rhi::Format::R32G32B32A32_Float ? 1.0f : 0.0f;
				grade.HDRData = globals::features::hdrDisplay.GetSharedDataHDR();
				grade.HDRData.w = FinishedScene::Encoding();
				latch->WriteValue(RenderGraph::RunGate::Current(), 0, grade);
				const auto groups = FinishedScene::CopyGroups(target.size, 0);
				gate->OpenDispatch(kCopyEntry, groups[0], groups[1]);
				gate->OpenDraw(kDrawEntry);
			};
			return true;
		});
}

void NightEye::ClearShaderCache()
{
	reloadShaders.store(true, std::memory_order_relaxed);
}

void NightEye::Prepass()
{
	if (build && build->done.load(std::memory_order_acquire)) {
		const auto result = std::exchange(build, nullptr)->result;
		shaderCompileFailed.store(!result.program, std::memory_order_relaxed);
		if (result.program) {
			program->Observe(result);
			postProcessReady.store(true, std::memory_order_release);
		} else {
			logger::error("[NightEye] Night Eye shader compilation failed; the previous shader is kept when available");
		}
	}
	if (build)
		return;

	const auto format = FinishedScene::CurrentFormat();
	if (!reloadShaders.exchange(false, std::memory_order_relaxed) && format == requestedFormat)
		return;
	requestedFormat = format;
	RasterProgram::Desc desc{ .pixelSource = "NightEye/NightEye.hlsl",
		.pixelEntry = L"mainPS",
		.constantWords = ShaderBindings::Words<PushBlock>(),
		.targets = { { .format = format } } };
	RenderGraph::Programs::ResolveDefines(desc);
	build = std::make_shared<Build>();
	build->result.format = format;
	if (!RenderGraph::Programs::Post([held = build, desc = std::move(desc)] {
			held->result.program = RenderGraph::Programs::Load(desc);
			held->done.store(true, std::memory_order_release);
		}))
		build.reset();
}

void NightEye::DataLoaded()
{
	effects.clear();
	imageSpaceModifiers.clear();
	visionModifiers.clear();
	if (auto* handler = CS_ENGINE_READ(Data, Other, RE::TESDataHandler::GetSingleton())) {
		struct EffectForm
		{
			RE::FormID localId;
			std::string_view plugin;
		};
		constexpr std::array forms{ EffectForm{ 0x6B10C, "Skyrim.esm" },
			EffectForm{ 0x803, "ccBGSSSE037-curios.esl" },
			EffectForm{ 0xBC4F8, "Ordinator - Perks of Skyrim.esp" } };
		for (const auto& form : forms) {
			if (auto* effect = handler->LookupForm<RE::EffectSetting>(form.localId, form.plugin))
				effects.push_back(effect);
		}

		struct ModifierForm
		{
			RE::FormID localId;
			std::string_view plugin;
			bool vision;
		};
		constexpr std::array modifierForms{ ModifierForm{ 0x6B108, "Skyrim.esm", true },
			ModifierForm{ 0x6B10A, "Skyrim.esm", true },
			ModifierForm{ 0x6B10B, "Skyrim.esm", false },
			ModifierForm{ 0x2C242C, "GodsAndWorship.esp", true } };
		for (const auto& form : modifierForms) {
			if (auto* modifier = handler->LookupForm<RE::TESImageSpaceModifier>(form.localId, form.plugin)) {
				imageSpaceModifiers.push_back(modifier);
				if (form.vision)
					visionModifiers.push_back(modifier);
			}
		}
	}
	logger::info("[NightEye] Resolved {} listed Night Eye magic effects and {} imagespace modifiers", effects.size(), imageSpaceModifiers.size());

	eyeshineMasks.Load();
}

bool NightEye::ReplacesImageSpaceModifier(const RE::TESImageSpaceModifier* a_modifier) const
{
	return loaded && replaces.load(std::memory_order_relaxed) && postProcessReady.load(std::memory_order_acquire) && a_modifier &&
	       std::ranges::find(imageSpaceModifiers, a_modifier) != imageSpaceModifiers.end();
}

bool NightEye::IsVisionModifier(const RE::TESImageSpaceModifier* a_modifier) const
{
	return a_modifier && std::ranges::find(visionModifiers, a_modifier) != visionModifiers.end();
}

bool NightEye::QueryEffect() const
{
	auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton());
	if (!player || !player->GetParentCell())
		return false;
	EffectVisitor visitor{ effects };
	if (auto* target = player->GetMagicTarget())
		target->VisitEffects(visitor);
	return visitor.found || ImageSpaceModifiers::IsNightEyeActive();
}

NightEye::Relations NightEye::QueryRelations() const
{
	Relations found;
	auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton());
	auto* lists = CS_ENGINE_READ(Data, CapturePoint, RE::ProcessLists::GetSingleton());
	if (!player || !lists)
		return found;
	const auto count = std::min<std::uint32_t>(lists->highActorHandles.size(), kMaximumActorHandles);
	for (std::uint32_t index = 0; index < count; ++index) {
		const auto actor = lists->highActorHandles[index].get();
		if (!actor || actor.get() == player || actor->IsDead())
			continue;
		auto* root = actor->Is3DLoaded() ? actor->Get3D(false) : nullptr;
		if (!root)
			continue;
		auto relation = Relation::kNeutral;
		if (actor->IsHostileToActor(player))
			relation = Relation::kEnemy;
		else if (actor->IsPlayerTeammate() || actor->IsSummonedByPlayer() || actor->GetFactionReaction(player) == RE::FIGHT_REACTION::kAlly)
			relation = Relation::kAlly;
		RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* a_geometry) {
			if (auto* property = a_geometry->GetGeometryRuntimeData().shaderProperty.get(); property && property->material)
				found.insert_or_assign(property, Related{ RE::NiPointer(property), relation });
			return RE::BSVisit::BSVisitControl::kContinue;
		});
	}
	return found;
}

void NightEye::SetRelations(Relations a_relations)
{
	if (a_relations.empty() && relations.empty())
		return;
	{
		const std::scoped_lock lock(relationsLock);
		std::swap(relations, a_relations);
	}
	const auto noteWhereNot = [](const Relations& a_in, const Relations& a_other) {
		for (const auto& [property, related] : a_in) {
			const auto other = a_other.find(property);
			if (other == a_other.end() || other->second.relation != related.relation)
				DrawcallLimitFix::NoteMaterialWritten(property->material);
		}
	};
	noteWhereNot(relations, a_relations);
	noteWhereNot(a_relations, relations);
}

NightEye::Relation NightEye::RelationOf(const RE::BSShaderProperty* a_property) const
{
	const std::shared_lock lock(relationsLock);
	const auto found = relations.find(a_property);
	return found == relations.end() ? Relation::kNone : found->second.relation;
}

bool NightEye::Update(const Snapshot::MenuStates& a_menus)
{
	const float frameDelta = CS_ENGINE_READ(Timer, CapturePoint, RE::GetSecondsSinceLastFrame());
	const float delta = std::isfinite(frameDelta) ? std::clamp(frameDelta, 0.0f, kMaximumFrameStep) : 0.0f;
	replaces.store(settings.Enabled, std::memory_order_relaxed);
	if (!settings.Enabled || a_menus.main || a_menus.loading || a_menus.map || a_menus.stats) {
		active.store(false, std::memory_order_relaxed);
		activation = 0.0f;
		queryElapsed = kQueryInterval;
		SetRelations({});
		return false;
	}

	elapsed += delta;
	queryElapsed += delta;
	if (queryElapsed >= kQueryInterval) {
		queryElapsed = 0.0f;
		const bool found = QueryEffect();
		active.store(found, std::memory_order_relaxed);
		if (found)
			SetRelations(settings.VisionMode != 0 && settings.ActorVisionAmount > 0.0f ? QueryRelations() : Relations{});
	}

	const float target = active.load(std::memory_order_relaxed) ? 1.0f : 0.0f;
	const float step = settings.TransitionSeconds > 0.0f ? delta / settings.TransitionSeconds : 1.0f;
	activation += std::clamp(target - activation, -step, step);
	if (activation <= 0.0f)
		SetRelations({});
	return activation > 0.0f;
}

void NightEye::Capture(Snapshot::Builder& a_builder)
{
	auto& self = globals::features::nightEye;
	if (!self.loaded)
		return;
	const std::scoped_lock lock(self.settingsLock);
	if (!self.Update(a_builder.Built().menus))
		return;

	const auto& settings = self.settings;
	const float activation = self.activation;
	const float direction = settings.AnaglyphSwap ? -1.0f : 1.0f;
	Block block{};
	block.geometry = {
		ToFloat4(settings.EyeshineColor, activation * settings.EyeshineAmount),
		{ static_cast<float>(settings.VisionMode), activation * settings.ActorVisionAmount, settings.ActorVisionBrightness, 0.0f },
		ToFloat4(settings.EnemyColor, 0.0f),
		ToFloat4(settings.AllyColor, 0.0f),
		ToFloat4(settings.NeutralColor, 0.0f)
	};
	block.grade = {
		{ settings.Exposure, settings.Gamma, settings.ShadowLift, activation },
		ToFloat4(settings.TintColor, settings.VisionMode == 0 ? settings.TintAmount : 0.0f),
		{ settings.Glow, settings.Vignette, settings.Grain, settings.CustomVFX ? settings.CustomAmount : 0.0f },
		{ 0.0f, 0.0f, self.elapsed, 0.0f },
		{ settings.AnaglyphEnabled ? settings.AnaglyphAmount : 0.0f, direction * settings.AnaglyphHorizontal, direction * settings.AnaglyphVertical, settings.AnaglyphDesaturation },
		ToFloat4(settings.AnaglyphLeftColor, 0.0f),
		ToFloat4(settings.AnaglyphRightColor, 0.0f),
		{}
	};
	a_builder.Set(std::move(block));
}

NightEye::GeometrySettings NightEye::GetCommonBufferData() const
{
	const auto* block = loaded ? Snapshot::CurrentBlock<Block>() : nullptr;
	return block ? block->geometry : GeometrySettings{};
}

void NightEye::DrawSettings()
{
	const std::scoped_lock lock(settingsLock);
	ImGui::Checkbox(T(TKEY("enable"), "Enable Night Eye"), &settings.Enabled);
	ImGui::TextUnformatted(IsEffectActive() ? T(TKEY("active"), "Night Eye is active") : T(TKEY("inactive"), "Night Eye is inactive"));

	if (!ImGui::BeginTabBar("##NightEyeTabs"))
		return;

	if (ImGui::BeginTabItem(T(TKEY("tab_visibility"), "Visibility"))) {
		ImGui::SliderFloat(T(TKEY("exposure"), "Exposure (stops)"), &settings.Exposure, kExposure.minimum, kExposure.maximum, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("gamma"), "Shadow Gamma"), &settings.Gamma, kGamma.minimum, kGamma.maximum, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("shadow_lift"), "Shadow Lift"), &settings.ShadowLift, kShadowLift.minimum, kShadowLift.maximum, "%.3f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("transition"), "Transition (seconds)"), &settings.TransitionSeconds, kTransition.minimum, kTransition.maximum, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::ColorEdit3(T(TKEY("tint_color"), "Tint Color"), settings.TintColor.data());
		ImGui::SliderFloat(T(TKEY("tint_amount"), "Tint Amount"), &settings.TintAmount, kUnit.minimum, kUnit.maximum, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("glow"), "Glow"), &settings.Glow, kUnit.minimum, kUnit.maximum, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("vignette"), "Vignette"), &settings.Vignette, kUnit.minimum, kUnit.maximum, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("grain"), "Grain"), &settings.Grain, kGrain.minimum, kGrain.maximum, "%.3f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::EndTabItem();
	}

	if (ImGui::BeginTabItem(T(TKEY("tab_eyes"), "Eyeshine"))) {
		ImGui::SliderFloat(T(TKEY("eyeshine_amount"), "Eyeshine Strength"), &settings.EyeshineAmount, kEyeshine.minimum, kEyeshine.maximum, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::ColorEdit3(T(TKEY("eyeshine_color"), "Eyeshine Color"), settings.EyeshineColor.data());
		ImGui::TextWrapped("%s", T(TKEY("eye_compatibility"), "Affects human and creature eye meshes, plus supported creature body atlases. Custom combined meshes need an eyeshine mask."));
		ImGui::EndTabItem();
	}

	if (ImGui::BeginTabItem(T(TKEY("tab_anaglyph"), "Anaglyph"))) {
		ImGui::Checkbox(T(TKEY("anaglyph_enable"), "Enable Colour Split"), &settings.AnaglyphEnabled);
		ImGui::SliderFloat(T(TKEY("anaglyph_amount"), "Colour Split Amount"), &settings.AnaglyphAmount, kUnit.minimum, kUnit.maximum, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("anaglyph_horizontal"), "Horizontal Separation (pixels)"), &settings.AnaglyphHorizontal, kSeparation.minimum, kSeparation.maximum, "%.1f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("anaglyph_vertical"), "Vertical Separation (pixels)"), &settings.AnaglyphVertical, kSeparation.minimum, kSeparation.maximum, "%.1f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("anaglyph_desaturation"), "Colour Split Desaturation"), &settings.AnaglyphDesaturation, kUnit.minimum, kUnit.maximum, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::ColorEdit3(T(TKEY("anaglyph_left"), "Left Channel Colour"), settings.AnaglyphLeftColor.data());
		ImGui::ColorEdit3(T(TKEY("anaglyph_right"), "Right Channel Colour"), settings.AnaglyphRightColor.data());
		ImGui::Checkbox(T(TKEY("anaglyph_swap"), "Swap Channels"), &settings.AnaglyphSwap);
		ImGui::TextWrapped("%s", T(TKEY("anaglyph_description"), "Splits one camera image into two adjustable colour channels. Separation is measured at the final output resolution."));
		ImGui::EndTabItem();
	}

	if (ImGui::BeginTabItem(T(TKEY("tab_actors"), "Actor Vision"))) {
		const std::array modes{ T(TKEY("vision_off"), "Off"), T(TKEY("vision_infrared"), "Infrared Style"), T(TKEY("vision_predator"), "Predator") };
		ImGui::Combo(T(TKEY("vision_mode"), "Vision Mode"), &settings.VisionMode, modes.data(), static_cast<int>(modes.size()));
		ImGui::SliderFloat(T(TKEY("actor_amount"), "Actor Highlight Amount"), &settings.ActorVisionAmount, kUnit.minimum, kUnit.maximum, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("actor_brightness"), "Actor Highlight Brightness"), &settings.ActorVisionBrightness, kActorBrightness.minimum, kActorBrightness.maximum, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::ColorEdit3(T(TKEY("enemy_color"), "Enemy Colour"), settings.EnemyColor.data());
		ImGui::ColorEdit3(T(TKEY("ally_color"), "Ally Colour"), settings.AllyColor.data());
		ImGui::ColorEdit3(T(TKEY("neutral_color"), "Neutral Colour"), settings.NeutralColor.data());
		ImGui::TextWrapped("%s", T(TKEY("vision_description"), "Highlights visible living actors using their game relationships, including modded creatures. Predator uses the editable relationship colours; Infrared Style uses simulated heat colours. Global tint is bypassed while actor vision is enabled."));
		ImGui::EndTabItem();
	}

	if (ImGui::BeginTabItem(T(TKEY("tab_custom"), "Custom VFX"))) {
		ImGui::Checkbox(T(TKEY("custom_enable"), "Enable Custom VFX"), &settings.CustomVFX);
		ImGui::SliderFloat(T(TKEY("custom_amount"), "Custom VFX Amount"), &settings.CustomAmount, kUnit.minimum, kUnit.maximum, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::TextWrapped("%s", T(TKEY("custom_file"), "Edit Data/Shaders/NightEye/CustomVFX.hlsli, then reload the shader."));
		if (Util::Button(T(TKEY("reload_shader"), "Reload Night Eye Shader")))
			ClearShaderCache();
		if (shaderCompileFailed.load(std::memory_order_relaxed))
			ImGui::TextWrapped("%s", T(TKEY("shader_failed"), "The shader did not compile. Correct the file and reload. The previous shader is retained when available. Check the log for details."));
		else if (postProcessReady.load(std::memory_order_relaxed))
			ImGui::TextWrapped("%s", T(TKEY("shader_ready"), "Night Eye shader is ready."));
		ImGui::EndTabItem();
	}

	ImGui::EndTabBar();
}

void NightEye::SaveSettings(json& o_json)
{
	o_json = settings;
}

void NightEye::LoadSettings(json& o_json)
{
	const std::scoped_lock lock(settingsLock);
	settings = o_json;
	Sanitize(settings);
}

void NightEye::RestoreDefaultSettings()
{
	const std::scoped_lock lock(settingsLock);
	settings = {};
}

#undef I18N_KEY_PREFIX
