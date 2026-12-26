// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "CameraFX.h"

#include "EnginePorts/Targets/DisplayFill.h"
#include "Features/FinishedScene.h"
#include "Features/HeatHaze.h"
#include "Features/ImageSpaceModifiers.h"
#include "Features/PostProcessing.h"
#include "Features/SkySync.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/ReversedDepth.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "Utils/DebugSection.h"
#include "Utils/Game.h"
#include "Utils/MathUtils.h"
#include "Utils/Moon.h"
#include "Utils/Sun.h"
#include "Utils/UI.h"
#include "Wind.h"

#include <Render/LatchBlock.h>

#define I18N_KEY_PREFIX "feature.camera_fx."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CameraFX::Settings,
	Enabled,
	ReplaceModifiers,
	ColdFrost,
	FrostStrength,
	LowHealth,
	LowHealthStrength,
	HeartbeatBlur,
	Exhaustion,
	ExhaustionStrength,
	Hunger,
	HungerStrength,
	Poison,
	PoisonStrength,
	Transformation,
	TransformationStrength,
	SunLens,
	SunLensStrength,
	LensDirt,
	SunMaxHeight,
	MoonLens,
	MoonLensStrength,
	RainDrops,
	RainStrength,
	WaterSheet,
	WeatherFrost,
	WeatherFrostStrength,
	ColdBreath,
	EntryFog,
	FogCondensation,
	Atmosphere,
	AtmosphereStrength,
	Combat,
	Blood,
	BloodStrength,
	BloodBlur,
	BloodBlurStrength,
	ElementalSplats,
	ImpactFlash,
	FlashStrength,
	SlashStreaks,
	HitShake,
	HitShakeStrength,
	HitBlur,
	HitBlurStrength,
	StaminaBreath,
	PhotosensitiveSafe)

namespace
{
	using Theme = CameraFXModifiers::Theme;

	constexpr uint32_t kSceneMipLevels = 6;
	constexpr float kMaxStrength = 2.0f;
	constexpr float kMinSunMaxHeight = 0.2f;
	constexpr float kMaxSunMaxHeight = 1.0f;
	constexpr float kActiveEpsilon = 1e-3f;
	constexpr float kFrostGrowRate = 0.25f;
	constexpr float kFrostMeltRate = 0.35f;
	constexpr float kLightEaseRate = 1.5f;
	constexpr float kVisibilityRate = 6.0f;
	constexpr float kVisibilityFallRate = 30.0f;
	constexpr float kThemeRiseRate = 1.5f;
	constexpr float kThemeFallRate = 0.75f;
	constexpr float kMinBlurRadius = 0.01f;
	constexpr float kCelestialDistance = 100000.0f;
	constexpr float kScreenMargin = 0.15f;
	constexpr float kReferenceHeight = 1080.0f;
	constexpr float kBlurPixelsPerUnit = 1.5f;
	constexpr float kDoubleVisionUVPerUnit = 0.004f;
	constexpr float kMasserRadius = 0.035f;
	constexpr float kSecundaRadius = 0.022f;
	constexpr float kSecundaLensScale = 0.6f;
	constexpr float kContrastPivot = 0.5f;
	constexpr float kClockPeriod = 3600.0f;
	constexpr float kWindOffsetPeriod = 1000.0f;
	constexpr std::uint64_t kMaxSnapshotsSinceDraw = 8;
	constexpr UINT kDirtSize = 1024;
	constexpr uint32_t kDirtMipLevels = 11;
	constexpr UINT kFrostHeight = 1152;
	constexpr UINT kMaxFrostWidth = 4096;
	constexpr float kSwimDropsFromSheet = 0.8f;
	constexpr float kThawStart = 0.05f;
	constexpr float kBeastRiseRate = 8.0f;
	constexpr float kBeastFallRate = 1.0f;
	constexpr float kBeastBeatsPerMinute = 110.0f;
	constexpr float kBeastRestartGap = 0.5f;
	constexpr float kDefaultLowHealthInterval = 2.0f;
	constexpr float kDefaultHeartbeatSlow = 0.2f;
	constexpr float kDefaultHeartbeatFast = 0.1f;
	constexpr float kLowHealthHoldMargin = 0.25f;
	constexpr float kLowHealthRecoveryMargin = 0.01f;
	constexpr float kLowHealthFloor = 0.6f;
	constexpr float kCalmHeartRate = 64.0f;
	constexpr float kLowHealthHeartRate = 92.0f;
	constexpr float kSafeHeartRate = 72.0f;

	float Beat(float a_phase, float a_centre, float a_sharpness)
	{
		float offset = a_phase - a_centre;
		offset -= std::round(offset);
		return std::exp(-offset * offset * a_sharpness);
	}

	float ReadSetting(const RE::Setting* a_setting, float a_default, float a_min, float a_max)
	{
		return a_setting && a_setting->GetType() == RE::Setting::Type::kFloat ? Util::ClampFinite(a_setting->GetFloat(), a_default, a_min, a_max) : a_default;
	}

	constexpr const char* kClientId = "cs.camera-fx";
	constexpr std::uint32_t kVisibilityOffset = 1280;
	static_assert(sizeof(CameraFX::FrameData) <= kVisibilityOffset && kVisibilityOffset % 256 == 0);

	enum GateEntry : std::uint32_t
	{
		kVisibilityEntry,
		kDirtEntry,  // and one per mip below it
		kFrostEntry = kDirtEntry + kDirtMipLevels,
		kSceneCopyEntry,
		kSceneEntry = kSceneCopyEntry + kSceneMipLevels,
		kLensCopyEntry,
		kWeatherEntry = kLensCopyEntry + kSceneMipLevels,
		kCombatEntry,
		kGateEntries
	};

	// Each block follows its shader's resource list.
	struct SceneBlock
	{
		ShaderBindings::Handle scene, depth, linearSampler, frame;
	};
	struct LensBlock
	{
		ShaderBindings::Handle scene, visibility, dirt, frost, linearSampler, wrapSampler, frame;
	};
	struct BakeBlock
	{
		ShaderBindings::Handle output, frame;
	};
	struct VisibilityBlock
	{
		ShaderBindings::Handle depth, output, parameters;
	};

	struct ClientKey
	{
		std::shared_ptr<const RasterProgram> scene, weather, combat;
		FinishedScene::Target target;
		bool worldAtDisplaySize = false;

		bool operator==(const ClientKey&) const = default;
	};

	UINT FrostWidth(RenderGraph::Frame::Vars::Extent2D a_display)
	{
		const float aspect = static_cast<float>(a_display.width) / static_cast<float>(std::max(a_display.height, 1u));
		return static_cast<UINT>(std::clamp(std::round(kFrostHeight * aspect), static_cast<float>(kFrostHeight), static_cast<float>(kMaxFrostWidth)));
	}

	class IndentScope
	{
	public:
		IndentScope() { ImGui::Indent(); }
		~IndentScope() { ImGui::Unindent(); }
		IndentScope(const IndentScope&) = delete;
		IndentScope& operator=(const IndentScope&) = delete;
	};

	float Ease(float a_current, float a_target, float a_rate, float a_deltaTime)
	{
		return a_current + (a_target - a_current) * std::min(1.0f, a_rate * a_deltaTime);
	}

	float GetClearSky(const RE::TESWeather* a_weather)
	{
		using Flag = RE::TESWeather::WeatherDataFlag;
		if (!a_weather)
			return 0.0f;
		const auto& flags = a_weather->data.flags;
		if (flags.any(Flag::kRainy, Flag::kSnow))
			return 0.0f;
		if (flags.any(Flag::kCloudy))
			return 0.35f;
		if (flags.any(Flag::kPleasant))
			return 1.0f;
		return 0.6f;
	}

	float BlendWeathers(const RE::Sky* a_sky, float (*a_value)(const RE::TESWeather*))
	{
		const float pct = std::clamp(a_sky->currentWeatherPct, 0.0f, 1.0f);
		const float current = a_value(a_sky->currentWeather);
		return a_sky->lastWeather ? std::lerp(a_value(a_sky->lastWeather), current, pct) : current;
	}

	float GetSunGlare(const RE::TESWeather* a_weather)
	{
		return a_weather ? a_weather->data.sunGlare / 255.0f : 0.0f;
	}

	float GetMoonDiscVisibility(const RE::Moon* a_moon)
	{
		if (!a_moon || !a_moon->root || !a_moon->moonNode || !a_moon->moonMesh ||
			a_moon->root->GetFlags().any(RE::NiAVObject::Flag::kHidden) || a_moon->moonNode->GetFlags().any(RE::NiAVObject::Flag::kHidden))
			return 0.0f;
		const auto prop = skyrim_cast<RE::BSSkyShaderProperty*>(a_moon->moonMesh->GetGeometryRuntimeData().shaderProperty.get());
		return prop ? std::clamp(prop->kBlendColor.alpha, 0.0f, 1.0f) : 0.0f;
	}

	CameraFXModifiers::Blend GetModifierBlend()
	{
		auto& postProcessing = globals::features::postProcessing;
		if (!postProcessing.loaded || !postProcessing.IsPipelineRunning())
			return {};
		const auto* grading = postProcessing.GetPipelineFeature<ColorGrading>(PostProcessing::FeaturePipelineIndex::ColorGrading);
		if (!grading || !grading->IsActive())
			return {};
		const auto& grade = grading->settings;
		CameraFXModifiers::Blend blend;
		blend.baseCinematic = float3{ Util::ClampFinite(grade.gameCinematicBlend.x, 0.0f, 0.0f, 1.0f), Util::ClampFinite(grade.gameCinematicBlend.y, 0.0f, 0.0f, 1.0f),
			Util::ClampFinite(grade.gameCinematicBlend.z, 0.0f, 0.0f, 1.0f) };
		blend.baseTint = Util::ClampFinite(grade.gameTintBlend, 0.0f, 0.0f, 1.0f);
		blend.fade = Util::ClampFinite(grade.gameFadeBlend, 1.0f, 0.0f, 1.0f);
		return blend;
	}

	bool ProjectDirection(const RE::NiPoint3& a_direction, float2& o_uv, float& o_onScreen)
	{
		o_uv = float2{ 0.5f, 0.5f };
		o_onScreen = 0.0f;
		auto* camera = CS_ENGINE_READ(Camera, CapturePoint, RE::Main::WorldRootCamera());
		if (!camera)
			return false;
		const RE::NiPoint3 point = camera->world.translate + a_direction * kCelestialDistance;
		float x = 0.0f;
		float y = 0.0f;
		float z = 0.0f;
		if (!camera->WorldPtToScreenPt3(point, x, y, z, 1e-5f) || z <= 0.0f || !std::isfinite(x) || !std::isfinite(y))
			return false;
		o_uv = float2{ x, 1.0f - y };
		const float inside = std::min({ x, y, 1.0f - x, 1.0f - y });
		o_onScreen = Util::Smoothstep(-kScreenMargin, kScreenMargin, inside);
		return o_onScreen > 0.0f;
	}
}

void CameraFX::PostPostLoad()
{
	ImageSpaceModifiers::Install();
	Snapshot::RegisterCapture(&CameraFX::Capture);
}

void CameraFX::SetupResources()
{
	using namespace RenderGraph::Frame;
	using GraphResources::Lifetime;
	namespace DisplayFill = RenderGraph::Engine::Targets::DisplayFill;

	enabled = std::make_unique<Observed<bool>>("CameraFX.Enabled");
	const auto whenEnabled = [this] {
		return ExistsWhen(DependsOn(enabled->Var()), [this](const Inputs& a_in) {
			const auto* on = enabled->Get(a_in);
			return on && *on;
		});
	};
	const auto persistent = [&](const char* a_name, UINT a_width, UINT a_height, UINT a_mips, DXGI_FORMAT a_format) {
		return DeclareTexture2D(a_name,
			SizedDesc2D{ {}, [=](const Inputs&) {
							return D3D11_TEXTURE2D_DESC{ .Width = a_width, .Height = a_height, .MipLevels = a_mips, .ArraySize = 1, .Format = a_format, .SampleDesc = { .Count = 1 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
						} },
			GraphResources::Options{ .lifetime = Lifetime::Persistent, .birth = Birth::Zero() });
	};
	visibility = persistent("CameraFX::LightVisibility", 3, 1, 1, DXGI_FORMAT_R32_FLOAT);
	lensDirt = persistent("CameraFX::LensDirt", kDirtSize, kDirtSize, kDirtMipLevels, DXGI_FORMAT_R8_UNORM);
	frostMask = DeclareTexture2D("CameraFX::FrostMask",
		SizedDesc2D{ DependsOn(Vars::DisplaySize()),
			[](const Inputs& a_in) {
				return D3D11_TEXTURE2D_DESC{ .Width = FrostWidth(a_in.Get(Vars::DisplaySize())), .Height = kFrostHeight, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = { .Count = 1 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
			} },
		GraphResources::Options{ .lifetime = Lifetime::Persistent, .birth = Birth::Zero() }, whenEnabled());
	sceneCopy = FinishedScene::DeclareSceneCopy("CameraFX::SceneCopy", kSceneMipLevels);

	using ProgramDefines = std::vector<std::pair<std::wstring, std::wstring>>;
	const auto raster = [](const char* a_name, const char* a_source, std::uint32_t a_words, ProgramDefines a_defines, rhi::BlendAttachment a_blend) {
		return FinishedScene::DeclareRaster(a_name, [=](rhi::Format a_format) {
			return RasterProgram::Desc{ .pixelSource = a_source, .constantWords = a_words, .defines = a_defines, .targets = { { .format = a_format, .blend = a_blend } } };
		});
	};
	const rhi::BlendAttachment over{ .enable = true,
		.srcColor = rhi::BlendFactor::One,
		.dstColor = rhi::BlendFactor::InvSrcAlpha,
		.srcAlpha = rhi::BlendFactor::Zero,
		.dstAlpha = rhi::BlendFactor::One };
	sceneProgram = raster("CameraFX.Scene", "CameraFX/ScenePS.hlsl", ShaderBindings::Words<SceneBlock>(), {}, {});
	weatherProgram = raster("CameraFX.WeatherLens", "CameraFX/LensPS.hlsl", ShaderBindings::Words<LensBlock>(), {}, over);
	combatProgram = raster("CameraFX.CombatLens", "CameraFX/LensPS.hlsl", ShaderBindings::Words<LensBlock>(), { { L"COMBAT_PASS", L"" } }, over);

	const auto compute = [](const char* a_source, std::uint32_t a_words, ProgramDefines a_defines) {
		return RenderGraph::Programs::Queue("Camera FX", ComputeProgram::Desc{ .source = a_source, .constantWords = a_words, .defines = std::move(a_defines) });
	};
	const auto visibilityProgram = compute("CameraFX/LightVisibilityCS.hlsl", ShaderBindings::Words<VisibilityBlock>(), {});
	const auto dirtProgram = compute("CameraFX/LensBakeCS.hlsl", ShaderBindings::Words<BakeBlock>(), { { L"BAKE_DIRT", L"" } });
	const auto frostProgram = compute("CameraFX/LensBakeCS.hlsl", ShaderBindings::Words<BakeBlock>(), { { L"BAKE_FROST", L"" } });

	const auto copier = FinishedScene::Copier::Create("Camera FX");
	const auto wrapSampler = std::make_shared<org::OwnedDescriptorBinding>(ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearWrap));
	const auto latch = RenderGraph::MakeLatch("cs.camera-fx.latch", kVisibilityOffset + sizeof(VisibilityData));
	const auto gate = RenderGraph::RunGate::Create("cs.camera-fx.gate", kGateEntries);
	client = DeclareClient<ClientKey>(
		kClientId, FinishedScene::TargetDependencies(DependsOn(enabled->Var(), Vars::RenderSize())),
		[this](const Inputs& a_in) -> std::optional<ClientKey> {
			const auto* on = enabled->Get(a_in);
			if (!on || !*on)
				return std::nullopt;
			return ClientKey{ sceneProgram.For(a_in), weatherProgram.For(a_in), combatProgram.For(a_in), FinishedScene::At(a_in), DisplayFill::WorldAtDisplaySize(a_in) };
		},
		[this, visibilityProgram, dirtProgram, frostProgram, copier, wrapSampler, latch, gate](const ClientKey& a_key, FrameAnchors::ClientDesc& a_client) {
			using namespace RenderGraph::AnchorPasses;
			const auto& target = a_key.target.texture;
			const auto depth = DisplayFill::SceneDepth(a_key.worldAtDisplaySize);
			Builder builder(FrameAnchors::Anchor::EngineDraws, kClientId, FinishedScene::kCameraFX, latch, gate);
			builder.Add(Dispatch{ .name = "visibility",
				.program = visibilityProgram.Get(),
				.bindings = { Bind::Srv(depth), Bind::Uav(*visibility), Bind::Constants(kVisibilityOffset) },
				.gate = kVisibilityEntry });
			builder.Add(Dispatch{ .name = "dirt",
				.program = dirtProgram.Get(),
				.bindings = { Bind::Uav(*lensDirt, 0), Bind::Constants(0) },
				.gate = kDirtEntry });
			copier.AddMips(builder, "dirt", *lensDirt, kDirtMipLevels, kDirtEntry + 1);
			builder.Add(Dispatch{ .name = "frost",
				.program = frostProgram.Get(),
				.bindings = { Bind::Uav(*frostMask, 0), Bind::Constants(0) },
				.gate = kFrostEntry });
			copier.Add(builder, "scene-copy", target, *sceneCopy, kSceneMipLevels, kSceneCopyEntry);
			builder.Add(Draw{ .name = "scene",
				.program = a_key.scene,
				.bindings = { Bind::Srv(*sceneCopy), Bind::Srv(depth), Bind::Handle(copier.Sampler()), Bind::Constants(0) },
				.target = target,
				.gate = kSceneEntry });
			copier.Add(builder, "lens-copy", target, *sceneCopy, kSceneMipLevels, kLensCopyEntry);
			const auto lens = [&](const char* a_name, const std::shared_ptr<const RasterProgram>& a_program, std::uint32_t a_entry) {
				builder.Add(Draw{ .name = a_name,
					.program = a_program,
					.bindings = { Bind::Srv(*sceneCopy), Bind::Srv(*visibility), Bind::Srv(*lensDirt), Bind::Srv(*frostMask), Bind::Handle(copier.Sampler()),
						Bind::Handle(wrapSampler->Index()), Bind::Constants(0) },
					.target = target,
					.gate = a_entry });
			};
			lens("weather-lens", a_key.weather, kWeatherEntry);
			lens("combat-lens", a_key.combat, kCombatEntry);

			struct Bakes
			{
				RenderGraph::FirstRun dirt, frost;
				bool lit = false;
			};
			const auto bakes = std::make_shared<Bakes>();
			a_client.id = kClientId;
			a_client.passes = builder.TakeOrFatal("Camera FX");
			a_client.gates = { gate };
			a_client.registerResources = [held = std::array{ sceneCopy, visibility, lensDirt, frostMask }](org::RenderGraph& a_graph) {
				for (const auto& texture : held)
					texture->Register(a_graph);
			};
			a_client.active = [] { return FinishedScene::Running() && Snapshot::CurrentBlock<Block>(); };
			a_client.executed = [bakes](const FrameAnchors::Point&) {
				bakes->dirt.Executed();
				bakes->frost.Executed();
			};
			a_client.commit = [latch, gate, bakes, size = a_key.target.size](const FrameAnchors::Point&) {
				const auto* block = Snapshot::CurrentBlock<Block>();
				if (!block)
					return;
				globals::features::cameraFX.drawnSnapshot.store(Snapshot::CurrentId(), std::memory_order_relaxed);
				const bool lensDraws = block->weatherLens || block->combatLens;
				if (!block->scene && !lensDraws && !bakes->lit)
					return;

				const auto run = RenderGraph::RunGate::Current();
				const float width = static_cast<float>(size.width), height = static_cast<float>(size.height);
				auto frame = block->frame;
				frame.Resolution = float4{ width, height, 1.0f / width, 1.0f / height };
				frame.SunScreen.w = width / height;
				frame.Blur = float4{ block->blurRadius > kMinBlurRadius ? block->blurRadius * kBlurPixelsPerUnit * height / kReferenceHeight : 0.0f, block->doubleVision * kDoubleVisionUVPerUnit, block->dofStrength,
					static_cast<float>(kSceneMipLevels - 1) };
				const float reversed = RenderGraph::ReversedDepth::Active() ? 1.0f : 0.0f;
				frame.DepthParams = float4{ width, height, reversed, 1.0f };
				frame.CameraData = Util::GetCameraData();
				frame.Output = float4{ 0.0f, kContrastPivot, FinishedScene::Encoding(), 1.0f };
				frame.LensLook.y = block->frost || !bakes->frost.Pending() ? 1.0f : 0.0f;
				frame.LensLook.z = static_cast<float>(kDirtSize);
				latch->WriteValue(run, 0, frame);

				const auto openCopy = [&](RenderGraph::Frame::Vars::Extent2D a_size, std::uint32_t a_entry, std::uint32_t a_first, std::uint32_t a_end) {
					for (std::uint32_t mip = a_first; mip < a_end; ++mip) {
						const auto groups = FinishedScene::CopyGroups(a_size, mip);
						gate->OpenDispatch(a_entry + mip, groups[0], groups[1]);
					}
				};
				// The last run after the lights went out zeroes the texture, so the next glare eases in.
				if (block->lightsActive || bakes->lit) {
					VisibilityData data{};
					for (std::size_t i = 0; i < block->lights.size(); ++i) {
						data.Lights[i] = block->lightsActive ? block->lights[i] : float4{};
						data.Lights[i].w = 1.0f - std::exp(-kVisibilityRate * block->deltaTime);
					}
					data.DepthParams = float4{ width, height, reversed, 1.0f - std::exp(-kVisibilityFallRate * block->deltaTime) };
					latch->WriteValue(run, kVisibilityOffset, data);
					gate->OpenDispatch(kVisibilityEntry, 1);
					bakes->lit = block->lightsActive;
				}
				if (lensDraws) {
					constexpr std::uint32_t kDirtGroups = kDirtSize / 8;
					if (bakes->dirt.Pending())
						openCopy({ kDirtSize, kDirtSize }, kDirtEntry, 1, kDirtMipLevels);
					bakes->dirt.Open(*gate, kDirtEntry, kDirtGroups, kDirtGroups);
					if (block->frost)
						bakes->frost.Open(*gate, kFrostEntry, (FrostWidth(size) + 7) / 8, (kFrostHeight + 7) / 8);
				}
				if (block->scene) {
					openCopy(size, kSceneCopyEntry, 0, block->sceneMips ? kSceneMipLevels : 1);
					gate->OpenDraw(kSceneEntry);
				}
				if (lensDraws)
					openCopy(size, kLensCopyEntry, 0, block->lensMips ? kSceneMipLevels : 1);
				if (block->weatherLens)
					gate->OpenDraw(kWeatherEntry);
				if (block->combatLens)
					gate->OpenDraw(kCombatEntry);
			};
			return true;
		});
}

void CameraFX::Prepass()
{
	const auto& wind = Wind::Get();
	RenderInputs inputs{ GetModifierBlend(), { wind.direction, wind.speed, globals::features::heatHaze.GetNearestFireDistance() } };
	const std::scoped_lock lock(settingsLock);
	renderInputs = inputs;
	enabled->Observe(settings.Enabled);
}

void CameraFX::DataLoaded()
{
	CameraFXModifiers::ResolveForms();
	CameraFXLens::WeatherLens::ResolveForms();
	combat.Register();

	lowHealthIntervalSetting = RE::GetINISetting("fLowHealthIModInterval:Display");
	if (auto* gameSettings = RE::GameSettingCollection::GetSingleton()) {
		heartbeatSlowSetting = gameSettings->GetSetting("fPlayerHealthHeartbeatSlow");
		heartbeatFastSetting = gameSettings->GetSetting("fPlayerHealthHeartbeatFast");
	}
}

void CameraFX::GameLoaded()
{
	const std::scoped_lock lock(settingsLock);
	ResetGameState();
}

void CameraFX::ResetGameState()
{
	weather.Reset();
	combat.Reset();
	frost = 0.0f;
	sunAmount = 0.0f;
	moonAmount = {};
	themeLevels = {};
	lowHealthHoldSeconds = 0.0f;
	lowHealthSeverity = 0.0f;
	beastAge = 99.0f;
	beastLevel = 0.0f;
	beastAbsentSeconds = 99.0f;
	beastVampire = false;
}

bool CameraFX::TakesOverModifiers() const
{
	if (!loaded || !takesOver.load(std::memory_order_relaxed))
		return false;
	auto* ui = CS_ENGINE_READ(UI, Other, globals::game::ui);
	return ui && !ui->IsMenuOpen(RE::MainMenu::MENU_NAME) && !ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) && !ui->IsMenuOpen(RE::MapMenu::MENU_NAME) &&
	       !ui->IsMenuOpen(RE::StatsMenu::MENU_NAME);
}

std::array<bool, CameraFXModifiers::kThemeCount> CameraFX::GetEnabledThemes() const
{
	std::array<bool, CameraFXModifiers::kThemeCount> themes{};
	themes[static_cast<size_t>(Theme::kCold)] = settings.ColdFrost;
	themes[static_cast<size_t>(Theme::kLowHealth)] = settings.LowHealth;
	themes[static_cast<size_t>(Theme::kExhaustion)] = settings.Exhaustion;
	themes[static_cast<size_t>(Theme::kHunger)] = settings.Hunger;
	themes[static_cast<size_t>(Theme::kPoison)] = settings.Poison;
	themes[static_cast<size_t>(Theme::kWerewolf)] = settings.Transformation;
	themes[static_cast<size_t>(Theme::kVampireLord)] = settings.Transformation;
	return themes;
}

void CameraFX::UpdateThemeClocks(float a_deltaTime)
{
	const float lowHealth = std::min(frameData.Themes.x, 1.0f);
	const float exhaustion = std::min(frameData.Themes.y, 1.0f);

	float beatsPerMinute = std::lerp(kCalmHeartRate, kLowHealthHeartRate, lowHealthSeverity);
	if (settings.PhotosensitiveSafe)
		beatsPerMinute = std::min(beatsPerMinute, kSafeHeartRate);
	heartPhase = std::fmod(heartPhase + a_deltaTime * beatsPerMinute / 60.0f, 1.0f);
	const float echo = settings.PhotosensitiveSafe ? 0.0f : 0.35f * Beat(heartPhase, 0.2f, 80.0f);
	const float pulse = lowHealth > 0.0f ? std::min(Beat(heartPhase, 0.0f, 60.0f) + echo, 1.0f) : 0.0f;

	float eyelid = 0.0f;
	if (exhaustion > 0.0f) {
		blinkTimer -= a_deltaTime;
		blinkAge += a_deltaTime;
		if (blinkTimer <= 0.0f) {
			static uint32_t blinkCount = 0;
			++blinkCount;
			const float jitter = 0.75f + 0.5f * std::fmod(blinkCount * 0.6180339f, 1.0f);
			blinkTimer = std::lerp(7.0f, 2.5f, exhaustion) * jitter;
			blinkAge = 0.0f;
		}
		const float duration = std::lerp(0.25f, 0.7f, exhaustion);
		const float closure = blinkAge < duration ? std::sin(RE::NI_PI * blinkAge / duration) : 0.0f;
		const float droop = 0.08f * exhaustion;
		eyelid = std::clamp(droop + (1.0f - droop) * closure * std::min(1.0f, 0.6f + 0.4f * exhaustion), 0.0f, 1.0f);
	} else {
		blinkTimer = 0.0f;
		blinkAge = 99.0f;
	}

	hungerPhase = std::fmod(hungerPhase + a_deltaTime * 0.22f, 1.0f);
	const float hungerPulse = 0.5f - 0.5f * std::cos(2.0f * RE::NI_PI * hungerPhase);

	float beastPulse = 0.0f;
	if (beastLevel > 0.0f) {
		// The double beat at full rate peaks about 3.7 times a second, past the 3 flashes a second that
		// Photosensitive Safe keeps under, so it gets the heartbeat's treatment: a slower rate and no echo.
		const float beastRate = settings.PhotosensitiveSafe ? std::min(kBeastBeatsPerMinute, kSafeHeartRate) : kBeastBeatsPerMinute;
		beastPhase = std::fmod(beastPhase + a_deltaTime * beastRate / 60.0f, 1.0f);
		const float beastEcho = settings.PhotosensitiveSafe ? 0.0f : 0.6f * Beat(beastPhase, 0.2f, 120.0f);
		beastPulse = std::max(Beat(beastPhase, 0.0f, 120.0f), beastEcho);
	} else {
		beastPhase = 0.0f;
	}

	frameData.ThemeParams = float4{ pulse, eyelid, hungerPulse, time };
	frameData.Transform = float4{ beastLevel, beastVampire ? 1.0f : 0.0f, beastPulse, 0.0f };
}

float CameraFX::UpdateLowHealth(float a_presence, float a_step)
{
	const float slow = ReadSetting(heartbeatSlowSetting, kDefaultHeartbeatSlow, 0.0f, 1.0f);
	const float fast = std::min(ReadSetting(heartbeatFastSetting, kDefaultHeartbeatFast, 0.0f, 1.0f), slow);
	const float health = CameraFXLens::GetHealthFraction(CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton()));
	lowHealthSeverity = slow > fast ? 1.0f - std::clamp((health - fast) / (slow - fast), 0.0f, 1.0f) : 1.0f;

	if (a_presence > kActiveEpsilon)
		lowHealthHoldSeconds = ReadSetting(lowHealthIntervalSetting, kDefaultLowHealthInterval, 0.5f, 10.0f) + kLowHealthHoldMargin;
	else if (health > slow + kLowHealthRecoveryMargin)
		lowHealthHoldSeconds = 0.0f;
	else
		lowHealthHoldSeconds = std::max(0.0f, lowHealthHoldSeconds - a_step);
	return lowHealthHoldSeconds > 0.0f ? std::lerp(kLowHealthFloor, 1.0f, lowHealthSeverity) : 0.0f;
}

void CameraFX::UpdateLights(RE::Sky* a_sky)
{
	frameData.SunScreen = float4{};
	frameData.SunColor = float4{};
	frameData.MoonScreen[0] = float4{};
	frameData.MoonScreen[1] = float4{};
	lights = {};

	if (!a_sky || a_sky->mode.get() != RE::Sky::Mode::kFull || Util::IsInterior())
		return;

	const auto& skySync = globals::features::skySync;
	const auto sunDirection = skySync.GetCelestialDirection(a_sky, SkySync::Caster::Sun);
	if (sunAmount > kActiveEpsilon) {
		float2 uv{};
		float onScreen = 0.0f;
		if (ProjectDirection(sunDirection, uv, onScreen)) {
			frameData.SunScreen = float4{ uv.x, uv.y, onScreen, 0.0f };
			lights[0] = float4{ uv.x, uv.y, 1.0f, 0.0f };
		}
		const auto& sunColor = a_sky->skyColor[RE::TESWeather::ColorTypes::kSun];
		const float peak = std::max({ sunColor.red, sunColor.green, sunColor.blue, 1e-3f });
		frameData.SunColor = float4{ sunColor.red / peak, sunColor.green / peak, sunColor.blue / peak, 0.0f };
	}

	const float night = Util::Smoothstep(0.0f, 0.1f, -sunDirection.z);
	const std::pair<RE::Moon*, SkySync::Caster> moons[2] = { { a_sky->masser, SkySync::Caster::Masser }, { a_sky->secunda, SkySync::Caster::Secunda } };
	for (size_t i = 0; i < 2; ++i) {
		const auto [moon, caster] = moons[i];
		if (moonAmount[i] <= kActiveEpsilon || !moon || night <= 0.0f)
			continue;
		float2 uv{};
		float onScreen = 0.0f;
		if (!ProjectDirection(skySync.GetCelestialDirection(a_sky, caster), uv, onScreen))
			continue;
		frameData.MoonScreen[i] = float4{ uv.x, uv.y, moonAmount[i] * onScreen, i == 0 ? kMasserRadius : kSecundaRadius };
		lights[i + 1] = float4{ uv.x, uv.y, 1.0f, 0.0f };
	}
}

void CameraFX::UpdateFrame(float a_deltaTime, bool a_paused)
{
	const float step = a_paused ? 0.0f : a_deltaTime;
	// The clocks wrap to keep float precision, but every drop, sparkle and sway jumps when they do, so they wait for
	// a frame with nothing on screen (last frame's state) and only force it at twice the period.
	const bool drawing = sceneActive || weatherLens || combatLens;
	auto wrapClock = [drawing](float a_clock, float a_period) {
		return std::abs(a_clock) >= a_period && (!drawing || std::abs(a_clock) >= 2.0f * a_period) ? std::fmod(a_clock, a_period) : a_clock;
	};
	time = wrapClock(time + step, kClockPeriod);

	if (settings.ReplaceModifiers)
		CameraFXModifiers::Snapshot(modifierFrame);
	else
		modifierFrame.captures.clear();
	resolved = CameraFXModifiers::Resolve(modifierFrame, GetEnabledThemes(), renderInputs.blend);
	auto& lowHealthPresence = resolved.themes[static_cast<size_t>(Theme::kLowHealth)];
	lowHealthPresence = UpdateLowHealth(lowHealthPresence, step);

	auto theme = [&](Theme a_theme, bool a_enabled, float a_strength) {
		const auto index = static_cast<size_t>(a_theme);
		const float target = a_enabled ? resolved.themes[index] * a_strength : 0.0f;
		themeLevels[index] = Util::Approach(themeLevels[index], target, kThemeRiseRate, kThemeFallRate, step);
		return themeLevels[index];
	};
	const float coldTheme = theme(Theme::kCold, settings.ColdFrost, 1.0f);

	CameraFXLens::WeatherOptions weatherOptions;
	weatherOptions.rain = settings.RainDrops;
	weatherOptions.rainStrength = settings.RainStrength;
	weatherOptions.waterSheet = settings.WaterSheet;
	weatherOptions.weatherFrost = settings.WeatherFrost;
	weatherOptions.weatherFrostStrength = settings.WeatherFrostStrength;
	weatherOptions.coldBreath = settings.ColdBreath;
	weatherOptions.entryFog = settings.EntryFog;
	weatherOptions.condensation = settings.FogCondensation;
	weatherOptions.atmosphere = settings.Atmosphere;
	weatherOptions.atmosphereStrength = settings.AtmosphereStrength;
	weatherOptions.coldTheme = coldTheme;
	weatherOptions.surroundings = renderInputs.surroundings;
	weather.Update(step, a_deltaTime, weatherOptions);

	CameraFXLens::CombatOptions combatOptions;
	combatOptions.blood = settings.Blood;
	combatOptions.bloodStrength = settings.BloodStrength;
	combatOptions.elemental = settings.ElementalSplats;
	combatOptions.flash = settings.ImpactFlash;
	combatOptions.flashStrength = settings.FlashStrength;
	combatOptions.slash = settings.SlashStreaks;
	combatOptions.shake = settings.HitShake;
	combatOptions.shakeStrength = settings.HitShakeStrength;
	combatOptions.hitBlur = settings.HitBlur;
	combatOptions.hitBlurStrength = settings.HitBlurStrength;
	combatOptions.stamina = settings.StaminaBreath;
	combatOptions.photosensitiveSafe = settings.PhotosensitiveSafe;
	combat.Update(step, a_deltaTime, settings.Combat, combatOptions);

	const auto& weatherState = weather.Get();
	const auto& combatState = combat.Get();
	const float frostTarget = std::max({ coldTheme * settings.FrostStrength, weatherState.frost, combatState.frost }) * (1.0f - weatherState.heat);
	const float meltRate = kFrostMeltRate * (1.0f + 3.0f * weatherState.heat);
	frost = frostTarget > frost ? std::min(frostTarget, frost + step * kFrostGrowRate) : std::max(frostTarget, frost - step * meltRate);

	frameData.Themes = float4{ theme(Theme::kLowHealth, settings.LowHealth, settings.LowHealthStrength),
		theme(Theme::kExhaustion, settings.Exhaustion, settings.ExhaustionStrength),
		theme(Theme::kHunger, settings.Hunger, settings.HungerStrength),
		theme(Theme::kPoison, settings.Poison, settings.PoisonStrength) };

	const float werewolf = resolved.themes[static_cast<size_t>(Theme::kWerewolf)];
	const float vampireLord = resolved.themes[static_cast<size_t>(Theme::kVampireLord)];
	const float beastPresence = std::min(std::max(werewolf, vampireLord), 1.0f);
	if (beastPresence > kActiveEpsilon) {
		if (beastAbsentSeconds > kBeastRestartGap)
			beastAge = 0.0f;
		beastAbsentSeconds = 0.0f;
		beastVampire = vampireLord > werewolf;
	} else {
		beastAbsentSeconds = std::min(beastAbsentSeconds + step, 99.0f);
	}
	beastAge = std::min(beastAge + step, 99.0f);
	const float beastEnvelope = Util::Smoothstep(0.0f, 0.12f, beastAge) * (0.3f + 0.7f * std::exp(-beastAge * 0.8f)) * (1.0f - Util::Smoothstep(4.0f, 6.0f, beastAge));
	const float beastTarget = settings.Transformation ? beastPresence * beastEnvelope * settings.TransformationStrength : 0.0f;
	beastLevel = Util::Approach(beastLevel, beastTarget, kBeastRiseRate, kBeastFallRate, step);
	UpdateThemeClocks(a_deltaTime);

	auto* sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky);
	float sunTarget = 0.0f;
	std::array<float, 2> moonTargets{};
	if (sky && sky->mode.get() == RE::Sky::Mode::kFull && !Util::IsInterior()) {
		const auto& skySync = globals::features::skySync;
		const float clearSky = BlendWeathers(sky, GetClearSky);
		const auto sunDirection = skySync.GetCelestialDirection(sky, SkySync::Caster::Sun);
		if (settings.SunLens) {
			const float height = sunDirection.z;
			const float low = Util::Smoothstep(-0.03f, 0.06f, height) * (1.0f - Util::Smoothstep(0.15f, std::max(settings.SunMaxHeight, kMinSunMaxHeight), height));
			const float glare = BlendWeathers(sky, GetSunGlare);
			sunTarget = Util::Sun::GetVisibility() * clearSky * std::lerp(0.5f, 1.0f, glare) * low * settings.SunLensStrength;
		}
		if (settings.MoonLens) {
			const float night = Util::Smoothstep(0.0f, 0.1f, -sunDirection.z);
			const auto& syncSettings = skySync.settings;
			const RE::Moon* moons[2] = { sky->masser, sky->secunda };
			for (size_t i = 0; i < 2; ++i) {
				if (!moons[i])
					continue;
				// The phase alone: the light colour's alpha is the sky blend, near 1 every night, which lit the flare
				// for crescents and half moons as brightly as for a full moon.
				const float phase = Util::Moon::GetPhaseIntensity(moons[i], syncSettings.NewMoonIntensity, syncSettings.CrescentMoonIntensity, syncSettings.FullMoonIntensity);
				const float fullness = Util::Smoothstep(0.6f, 1.0f, phase / std::max(static_cast<float>(syncSettings.FullMoonIntensity), 1e-3f));
				moonTargets[i] = GetMoonDiscVisibility(moons[i]) * fullness * night * clearSky * settings.MoonLensStrength * (i == 0 ? 1.0f : kSecundaLensScale);
			}
		}
	}
	sunAmount = Ease(sunAmount, sunTarget, kLightEaseRate, step > 0.0f ? step : a_deltaTime);
	for (size_t i = 0; i < 2; ++i)
		moonAmount[i] = Ease(moonAmount[i], moonTargets[i], kLightEaseRate, step > 0.0f ? step : a_deltaTime);
	UpdateLights(sky);

	const auto& generic = resolved.generic;
	frameData.Grade = float4{ generic.cinematic.x, generic.cinematic.y, generic.cinematic.z, time };
	frameData.TintColor = generic.tint;
	frameData.FadeColor = generic.fade;
	// The game's own fade, which has already darkened the scene whenever Camera FX leaves the modifiers to the game
	// (Replace Modifiers off, or a frame it fell back). The lens fades with it, so drops and glare don't hang over
	// a black screen. It is zero while Camera FX takes over, since the modifiers' fade then reaches the game as zero.
	float gameFade = 0.0f;
	if (auto* imageSpaceManager = CS_ENGINE_READ(ImageSpace, CapturePoint, globals::game::imageSpaceManager)) {
		const auto& data = imageSpaceManager->GetRuntimeData().data;
		gameFade = Util::ClampFinite(data.modData.data[RE::ImageSpaceModData::kFadeAmount] * data.modAmount, 0.0f, 0.0f, 1.0f);
	}
	frameData.LensLook.w = gameFade;
	frameData.Radial = float4{ generic.radialStrength, generic.radialStart, generic.radialRampUp, generic.radialDownStart };
	frameData.Radial2 = float4{ generic.radialRampDown, generic.radialCenter.x, generic.radialCenter.y, 0.0f };
	frameData.DepthOfField = float4{ generic.dofDistance, generic.dofRange, generic.dofMode, 0.0f };
	frameData.Lens = float4{ frost, sunAmount, std::max(moonAmount[0], moonAmount[1]), settings.LensDirt };

	const bool lensClear = !weatherState.underwater;
	const float breathVisible = settings.ColdBreath && combatState.firstPerson && lensClear ? Util::Smoothstep(0.15f, 0.5f, weatherState.breathCold) : 0.0f;
	const float extraDrops = lensClear ? std::max(weatherState.sheet * kSwimDropsFromSheet, weatherState.splash) : 0.0f;
	const float thaw = lensClear ? std::clamp(weatherState.heat * 1.5f, 0.0f, 1.0f) * Util::Smoothstep(kThawStart, 0.3f, frost) : 0.0f;
	frameData.Weather = float4{ lensClear ? weatherState.rain : 0.0f, weatherState.lookUp, lensClear ? weatherState.sheet : 0.0f, weatherState.entryFog };
	frameData.Weather2 = float4{ lensClear ? weatherState.condensation : 0.0f, lensClear ? weatherState.ash : 0.0f, lensClear ? weatherState.dust : 0.0f, lensClear ? weatherState.embers : 0.0f };
	frameData.Weather3 = float4{ extraDrops, breathVisible, combatState.exhaleAge, combatState.exhaleStrength };
	windOffset = wrapClock(windOffset + weatherState.wind.x * step, kWindOffsetPeriod);
	frameData.Wind = float4{ weatherState.wind.x, windOffset, weatherState.windSpeed, combatState.firstPerson ? 1.0f : 0.0f };
	frameData.Combat = float4{ combatState.flash, combatState.shock, combatState.fire, combatState.staminaLow };
	frameData.Combat3 = float4{ combatState.hitU, combatState.hitV, combatState.hitAge, settings.PhotosensitiveSafe ? 1.0f : 0.0f };
	frameData.Combat4 = float4{ combatState.shockAge, combatState.shockSeed, combatState.shockLasting, combatState.exhaleSeed };
	frameData.LensLook.x = thaw;
	frameData.HitBlur = float4{ combatState.hitBlur, combatState.hitBlurU, combatState.hitBlurV, 0.0f };
	frameData.Blurs = float4{ settings.BloodBlur ? settings.BloodBlurStrength : 0.0f, settings.HeartbeatBlur ? 1.0f : 0.0f, 0.0f, 0.0f };

	const uint32_t splatCount = static_cast<uint32_t>(std::min<size_t>(combatState.splats.size(), CameraFXLens::kMaxSplats));
	bool blurredSplats = false;
	for (uint32_t i = 0; i < splatCount; ++i) {
		const auto& splat = combatState.splats[i];
		blurredSplats |= splat.type != CameraFXLens::SplatType::kFire && splat.type != CameraFXLens::SplatType::kGrit;
		const float life = std::max(splat.life, 0.01f);
		const float fadeIn = std::clamp(splat.age / 0.08f, 0.0f, 1.0f);
		const float fadeOut = 1.0f - Util::Smoothstep(0.7f * life, life, splat.age);
		frameData.Splats[i * 2] = float4{ splat.u, splat.v, splat.radius, std::clamp(splat.strength, 0.0f, 1.0f) * fadeIn * fadeOut };
		frameData.Splats[i * 2 + 1] = float4{ static_cast<float>(splat.type), splat.seed, std::clamp(splat.age / life, 0.0f, 1.0f), splat.angle };
	}
	frameData.Combat2 = float4{ combatState.slash, combatState.slashAngle, combatState.flashWarmth, static_cast<float>(splatCount) };
	const bool breathing = breathVisible > kActiveEpsilon && combatState.exhaleAge < 2.8f;
	const bool staminaPulse = combatState.staminaLow > kActiveEpsilon && combatState.exhaleAge < 1.0f;

	const float themesTotal = frameData.Themes.x + frameData.Themes.y + frameData.Themes.z + frameData.Themes.w;
	const bool hitBlurring = combatState.hitBlur > kActiveEpsilon;
	const bool transforming = beastLevel > kActiveEpsilon;
	sceneActive = generic.active || themesTotal > kActiveEpsilon || hitBlurring || transforming;
	lightsActive = (sunAmount > kActiveEpsilon && frameData.SunScreen.z > 0.0f) || frameData.MoonScreen[0].z > kActiveEpsilon || frameData.MoonScreen[1].z > kActiveEpsilon;
	if (!lightsActive) {
		frameData.Lens.y = 0.0f;
		frameData.Lens.z = 0.0f;
		frameData.SunScreen.z = 0.0f;
		frameData.MoonScreen[0].z = 0.0f;
		frameData.MoonScreen[1].z = 0.0f;
	}

	const float weatherOverlay = frost + frameData.Weather.x + frameData.Weather.z + frameData.Weather.w + frameData.Weather2.x + frameData.Weather2.y +
	                             frameData.Weather2.z + extraDrops + thaw + combatState.slash + combatState.flash + combatState.fire;
	const float weatherLight = frameData.Weather2.w + frameData.Weather2.x + combatState.flash + combatState.fire;
	weatherLens = weatherOverlay > kActiveEpsilon || breathing || staminaPulse || lightsActive || weatherLight > kActiveEpsilon;
	const bool discharging = combatState.shock > kActiveEpsilon && combatState.shockAge < 1.0f;
	combatLens = splatCount > 0 || discharging || combatState.shockLasting > kActiveEpsilon;
	lensNeedsMips = frost > kActiveEpsilon || frameData.Weather.z > kActiveEpsilon || frameData.Weather.w > kActiveEpsilon || frameData.Weather2.x > kActiveEpsilon ||
	                breathing || blurredSplats || (frameData.Lens.y > kActiveEpsilon && settings.LensDirt > kActiveEpsilon);
	sceneNeedsMips = generic.blurRadius > kMinBlurRadius || generic.dofStrength > kActiveEpsilon || frameData.Themes.y > kActiveEpsilon || hitBlurring ||
	                 transforming || (settings.HeartbeatBlur && frameData.Themes.x > kActiveEpsilon);
}

CameraFX::Block CameraFX::MakeBlock(float a_deltaTime) const
{
	const auto& generic = resolved.generic;
	return { .frame = frameData,
		.lights = lights,
		.deltaTime = a_deltaTime,
		.blurRadius = generic.blurRadius,
		.doubleVision = generic.doubleVision,
		.dofStrength = generic.dofStrength,
		.scene = sceneActive,
		.weatherLens = weatherLens,
		.combatLens = combatLens,
		.lightsActive = lightsActive,
		.frost = frost > kActiveEpsilon,
		.sceneMips = sceneNeedsMips,
		.lensMips = lensNeedsMips };
}

void CameraFX::Capture(Snapshot::Builder& a_builder)
{
	auto& self = globals::features::cameraFX;
	if (!self.loaded)
		return;
	const auto& built = a_builder.Built();
	const auto& menus = built.menus;
	const std::scoped_lock lock(self.settingsLock);
	// A New Game from the main menu sends no load event.
	if (menus.main && !self.clearedAtMainMenu)
		self.ResetGameState();
	self.clearedAtMainMenu = menus.main;

	const bool draws = self.settings.Enabled && built.kind == Snapshot::FrameKind::World && !menus.main && !menus.loading && !menus.map && !menus.stats;
	self.takesOver.store(draws && self.settings.ReplaceModifiers && built.id <= self.drawnSnapshot.load(std::memory_order_relaxed) + kMaxSnapshotsSinceDraw, std::memory_order_relaxed);
	if (!draws) {
		if (!self.settings.Enabled)
			self.combat.Disable();
		return;
	}
	const float deltaTime = std::clamp(CS_ENGINE_READ(Timer, CapturePoint, RE::GetSecondsSinceLastFrame()), 0.0f, 0.1f);
	self.UpdateFrame(deltaTime, menus.paused);
	a_builder.Set(self.MakeBlock(deltaTime));
}

void CameraFX::DrawSettings()
{
	const std::scoped_lock lock(settingsLock);
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	auto featureDisabled = Util::DisableGuard(!settings.Enabled);

	ImGui::Checkbox(T(TKEY("replace_modifiers"), "Replace Imagespace Modifiers"), &settings.ReplaceModifiers);
	Util::HoverTip(T(TKEY("replace_modifiers_tooltip"), "Draws every game screen effect (damage, fades, spells, survival and more) itself, after upscaling and before the HUD. Off leaves them to the game."));
	ImGui::Checkbox(T(TKEY("photosensitive_safe"), "Photosensitive Safe"), &settings.PhotosensitiveSafe);
	Util::HoverTip(T(TKEY("photosensitive_safe_tooltip"), "Caps and spaces out flashes, keeps flicker slow and calms the low health heartbeat."));

	ImGui::Spacing();
	if (!ImGui::BeginTabBar("##CameraFXTabs"))  // i18n-ignore: tab bar id
		return;

	if (ImGui::BeginTabItem(T(TKEY("tab_survival"), "Health and Survival"))) {
		if (!settings.ReplaceModifiers)
			Util::SettingHint(T(TKEY("themes_need_replace"), "Turn on Replace Imagespace Modifiers to use these."), false);
		{
			auto themesDisabled = Util::DisableGuard(!settings.ReplaceModifiers);

			ImGui::Checkbox(T(TKEY("low_health"), "Low Health: Heartbeat"), &settings.LowHealth);
			Util::HoverTip(T(TKEY("low_health_tooltip"), "Low health darkens and reddens the edges in time with a heartbeat that quickens as health drops."));
			if (settings.LowHealth) {
				IndentScope indent;
				Util::PercentageSlider(T(TKEY("low_health_strength"), "Heartbeat Strength"), &settings.LowHealthStrength, 0.0f, 200.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
				ImGui::Checkbox(T(TKEY("heartbeat_blur"), "Heartbeat Blur"), &settings.HeartbeatBlur);
				Util::HoverTip(T(TKEY("heartbeat_blur_tooltip"), "The edges of the view soften with each heartbeat while health is low."));
			}

			ImGui::Checkbox(T(TKEY("poison"), "Poison: Sickly Edges"), &settings.Poison);
			Util::HoverTip(T(TKEY("poison_tooltip"), "Poison tints the edges green and makes the view sway."));
			if (settings.Poison) {
				IndentScope indent;
				Util::PercentageSlider(T(TKEY("poison_strength"), "Poison Strength"), &settings.PoisonStrength, 0.0f, 200.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
			}

			ImGui::Checkbox(T(TKEY("transformation"), "Beast Transformation"), &settings.Transformation);
			Util::HoverTip(T(TKEY("transformation_tooltip"), "Turning into a werewolf or Vampire Lord floods the edges with a pounding, blurred red (or violet) haze on top of the game's own effect."));
			if (settings.Transformation) {
				IndentScope indent;
				Util::PercentageSlider(T(TKEY("transformation_strength"), "Transformation Strength"), &settings.TransformationStrength, 0.0f, 200.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
			}

			ImGui::SeparatorText(T(TKEY("survival_mode"), "Survival Mode"));

			ImGui::Checkbox(T(TKEY("cold_frost"), "Cold: Lens Frost"), &settings.ColdFrost);
			Util::HoverTip(T(TKEY("cold_frost_tooltip"), "Survival Mode cold grows frost in from the lens edges instead of the blue blur."));
			if (settings.ColdFrost) {
				IndentScope indent;
				Util::PercentageSlider(T(TKEY("frost_strength"), "Frost Strength"), &settings.FrostStrength, 0.0f, 200.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
			}

			ImGui::Checkbox(T(TKEY("exhaustion"), "Exhaustion: Heavy Eyes"), &settings.Exhaustion);
			Util::HoverTip(T(TKEY("exhaustion_tooltip"), "Survival Mode exhaustion makes the eyelids droop and blink slowly."));
			if (settings.Exhaustion) {
				IndentScope indent;
				Util::PercentageSlider(T(TKEY("exhaustion_strength"), "Exhaustion Strength"), &settings.ExhaustionStrength, 0.0f, 200.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
			}

			ImGui::Checkbox(T(TKEY("hunger"), "Hunger: Fading Colour"), &settings.Hunger);
			Util::HoverTip(T(TKEY("hunger_tooltip"), "Survival Mode hunger drains colour from the view in slow waves."));
			if (settings.Hunger) {
				IndentScope indent;
				Util::PercentageSlider(T(TKEY("hunger_strength"), "Hunger Strength"), &settings.HungerStrength, 0.0f, 200.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
			}
		}
		ImGui::EndTabItem();
	}

	if (ImGui::BeginTabItem(T(TKEY("tab_sun_moon"), "Sun and Moon"))) {
		ImGui::Checkbox(T(TKEY("sun_lens"), "Sun Glare"), &settings.SunLens);
		Util::HoverTip(T(TKEY("sun_lens_tooltip"), "A low sun in a clear sky veils the lens and lights its dust. Hidden as soon as anything stands between you and the sun."));
		if (settings.SunLens) {
			IndentScope indent;
			Util::PercentageSlider(T(TKEY("sun_lens_strength"), "Glare Strength"), &settings.SunLensStrength, 0.0f, 200.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
			ImGui::SliderFloat(T(TKEY("sun_max_height"), "Sun Height Limit"), &settings.SunMaxHeight, kMinSunMaxHeight, kMaxSunMaxHeight, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			Util::HoverTip(T(TKEY("sun_max_height_tooltip"), "Sun elevation (as a sine) at which the glare has faded out. Lower keeps it to sunrise and sunset."));
		}

		ImGui::Checkbox(T(TKEY("moon_lens"), "Moon Glow"), &settings.MoonLens);
		Util::HoverTip(T(TKEY("moon_lens_tooltip"), "A full or nearly full moon on a clear night lights the lens gently."));
		if (settings.MoonLens) {
			IndentScope indent;
			Util::PercentageSlider(T(TKEY("moon_lens_strength"), "Glow Strength"), &settings.MoonLensStrength, 0.0f, 200.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
		}

		if (settings.SunLens || settings.MoonLens) {
			ImGui::Spacing();
			Util::PercentageSlider(T(TKEY("lens_dirt"), "Lens Dirt"), &settings.LensDirt, 0.0f, 100.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
			Util::HoverTip(T(TKEY("lens_dirt_tooltip"), "Dust and smudges on the lens that only show against the sun or moon."));
		}
		ImGui::EndTabItem();
	}

	if (ImGui::BeginTabItem(T(TKEY("tab_weather"), "Weather"))) {
		ImGui::Checkbox(T(TKEY("rain_drops"), "Rain Drops"), &settings.RainDrops);
		Util::HoverTip(T(TKEY("rain_drops_tooltip"), "Rain beads and runs on the lens while you are out in it. More lands when you look up; none under a roof."));
		if (settings.RainDrops) {
			IndentScope indent;
			Util::PercentageSlider(T(TKEY("rain_strength"), "Rain Strength"), &settings.RainStrength, 0.0f, 200.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
		}

		ImGui::Checkbox(T(TKEY("weather_frost"), "Snow and Blizzard Frost"), &settings.WeatherFrost);
		Util::HoverTip(T(TKEY("weather_frost_tooltip"), "Snowfall frosts the lens edges lightly, blizzards heavily. Melts near fires while Heat Haze is on."));
		if (settings.WeatherFrost) {
			IndentScope indent;
			Util::PercentageSlider(T(TKEY("weather_frost_strength"), "Snow Frost Strength"), &settings.WeatherFrostStrength, 0.0f, 200.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
		}

		ImGui::Checkbox(T(TKEY("atmosphere"), "Ash, Dust and Embers"), &settings.Atmosphere);
		Util::HoverTip(T(TKEY("atmosphere_tooltip"), "Ash storms settle grey ash on the lens, dry gales blow dust past it and burning skies carry embers."));
		if (settings.Atmosphere) {
			IndentScope indent;
			Util::PercentageSlider(T(TKEY("atmosphere_strength"), "Ash and Dust Strength"), &settings.AtmosphereStrength, 0.0f, 200.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
		}

		ImGui::SeparatorText(T(TKEY("lens_moisture"), "Water and Fog"));
		ImGui::Checkbox(T(TKEY("water_sheet"), "Water After Swimming"), &settings.WaterSheet);
		Util::HoverTip(T(TKEY("water_sheet_tooltip"), "Swimming splashes the lens; surfacing or climbing out leaves a sheet of water that drains off it in drops and runs."));
		ImGui::Checkbox(T(TKEY("fog_condensation"), "Fog Condensation"), &settings.FogCondensation);
		Util::HoverTip(T(TKEY("fog_condensation_tooltip"), "Dense fog beads fine droplets on the lens edges."));
		ImGui::Checkbox(T(TKEY("entry_fog"), "Fogged Lens Indoors"), &settings.EntryFog);
		Util::HoverTip(T(TKEY("entry_fog_tooltip"), "Stepping into a warm interior from the cold fogs the lens, which clears from the centre."));
		ImGui::Checkbox(T(TKEY("cold_breath"), "Cold Breath"), &settings.ColdBreath);
		Util::HoverTip(T(TKEY("cold_breath_tooltip"), "In first person your breath shows as vapour in the cold, faster when you are out of breath."));
		ImGui::EndTabItem();
	}

	if (ImGui::BeginTabItem(T(TKEY("tab_combat"), "Combat"))) {
		ImGui::Checkbox(T(TKEY("combat_enabled"), "Combat Effects"), &settings.Combat);
		Util::HoverTip(T(TKEY("combat_enabled_tooltip"), "Lens and camera effects from fighting."));
		{
			auto combatDisabled = Util::DisableGuard(!settings.Combat);

			ImGui::SeparatorText(T(TKEY("combat_lens"), "On the Lens"));
			ImGui::Checkbox(T(TKEY("blood"), "Blood Splatter"), &settings.Blood);
			Util::HoverTip(T(TKEY("blood_tooltip"), "Close hits spray blood (or oil from machines) onto the lens. Ghosts do not bleed."));
			if (settings.Blood) {
				IndentScope indent;
				Util::PercentageSlider(T(TKEY("blood_strength"), "Blood Strength"), &settings.BloodStrength, 0.0f, 200.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
			}

			ImGui::Checkbox(T(TKEY("blood_blur"), "Blood Blur"), &settings.BloodBlur);
			Util::HoverTip(T(TKEY("blood_blur_tooltip"), "Blood, oil and venom on the lens blur what is behind them, and blood and oil leave a soft smudge around the splash."));
			if (settings.BloodBlur) {
				IndentScope indent;
				Util::PercentageSlider(T(TKEY("blood_blur_strength"), "Blood Blur Strength"), &settings.BloodBlurStrength, 0.0f, 200.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
			}

			ImGui::Checkbox(T(TKEY("elemental"), "Elemental Hits"), &settings.ElementalSplats);
			Util::HoverTip(T(TKEY("elemental_tooltip"), "Fire scorches, frost freezes, shock crackles and poison spatters the lens; giants and dragons throw up grit."));
			ImGui::Checkbox(T(TKEY("slash"), "Slash Streaks"), &settings.SlashStreaks);
			Util::HoverTip(T(TKEY("slash_tooltip"), "Melee hits you take leave a streak across the view from the side they came from."));

			ImGui::SeparatorText(T(TKEY("combat_camera"), "On the Camera"));
			ImGui::Checkbox(T(TKEY("hit_shake"), "Hit Shake"), &settings.HitShake);
			Util::HoverTip(T(TKEY("hit_shake_tooltip"), "The camera jolts when you are hit, harder from power attacks and big creatures. Uses the game camera, so frame generation stays correct."));
			if (settings.HitShake) {
				IndentScope indent;
				Util::PercentageSlider(T(TKEY("hit_shake_strength"), "Shake Strength"), &settings.HitShakeStrength, 0.0f, 200.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
			}

			ImGui::Checkbox(T(TKEY("hit_blur"), "Hit Blur"), &settings.HitBlur);
			Util::HoverTip(T(TKEY("hit_blur_tooltip"), "Taking a hit briefly smears the view outward from the attacker, harder from power attacks, bashes and big creatures. Blocked hits blur less."));
			if (settings.HitBlur) {
				IndentScope indent;
				Util::PercentageSlider(T(TKEY("hit_blur_strength"), "Hit Blur Strength"), &settings.HitBlurStrength, 0.0f, 200.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
			}

			ImGui::Checkbox(T(TKEY("impact_flash"), "Impact Flash"), &settings.ImpactFlash);
			Util::HoverTip(T(TKEY("impact_flash_tooltip"), "Heavy hits and spells flash the view briefly."));
			if (settings.ImpactFlash) {
				IndentScope indent;
				Util::PercentageSlider(T(TKEY("flash_strength"), "Flash Strength"), &settings.FlashStrength, 0.0f, 200.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
			}

			ImGui::Checkbox(T(TKEY("stamina_breath"), "Stamina Breaths"), &settings.StaminaBreath);
			Util::HoverTip(T(TKEY("stamina_breath_tooltip"), "Low stamina darkens the edges in time with your breathing."));
		}
		ImGui::EndTabItem();
	}

	ImGui::EndTabBar();
}

void CameraFX::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;
	const std::scoped_lock lock(settingsLock);

	ImGui::Text(T(TKEY("debug_modifiers"), "Modifiers: %zu"), modifierFrame.captures.size());
	if (!modifierFrame.captures.empty() && ImGui::BeginTable("##CameraFXModifiers", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
		ImGui::TableSetupColumn(T(TKEY("debug_form_id"), "FormID"));
		ImGui::TableSetupColumn(T(TKEY("debug_theme"), "Theme"));
		ImGui::TableSetupColumn(T(TKEY("strength"), "Strength"));
		ImGui::TableSetupColumn(T(TKEY("debug_activity"), "Activity"));
		ImGui::TableHeadersRow();
		for (const auto& capture : modifierFrame.captures) {
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImGui::Text("%08X", capture.formID);
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(CameraFXModifiers::GetThemeName(capture.theme));
			ImGui::TableNextColumn();
			ImGui::Text("%.2f", capture.strength);
			ImGui::TableNextColumn();
			ImGui::Text("%.2f", CameraFXModifiers::GetActivity(capture));
		}
		ImGui::EndTable();
	}
	const auto& generic = resolved.generic;
	ImGui::TextWrapped(T(TKEY("debug_grade"), "Grade: sat %.2f bright %.2f contrast %.2f"), generic.cinematic.x, generic.cinematic.y, generic.cinematic.z);
	ImGui::TextWrapped(T(TKEY("debug_tint_fade"), "Tint %.2f  Fade %.2f  Blur %.2f  Double vision %.2f"), generic.tint.w, generic.fade.w, generic.blurRadius, generic.doubleVision);
	ImGui::TextWrapped(T(TKEY("debug_radial"), "Radial %.2f  DoF %.2f"), generic.radialStrength, generic.dofStrength);
	ImGui::TextWrapped(T(TKEY("debug_lights"), "Frost %.2f  Sun %.2f  Masser %.2f  Secunda %.2f"), frost, sunAmount, moonAmount[0], moonAmount[1]);
	ImGui::TextWrapped(T(TKEY("debug_themes"), "Low health %.2f  Exhaustion %.2f  Hunger %.2f  Poison %.2f"), frameData.Themes.x, frameData.Themes.y, frameData.Themes.z, frameData.Themes.w);
	ImGui::TextWrapped(T(TKEY("debug_heartbeat"), "Health severity %.2f  Heartbeat hold %.2f s"), lowHealthSeverity, lowHealthHoldSeconds);
	const auto& weatherState = weather.Get();
	const auto& combatState = combat.Get();
	ImGui::TextWrapped(T(TKEY("debug_weather"), "Rain %.2f  Roof exposure %.2f  Sheet %.2f  Splash %.2f  Entry fog %.2f  Condensation %.2f"), weatherState.rain, weatherState.exposure, weatherState.sheet, weatherState.splash, weatherState.entryFog, weatherState.condensation);
	ImGui::TextWrapped(T(TKEY("debug_water_state"), "Underwater %d  Swimming %d"), weatherState.underwater ? 1 : 0, weatherState.swimming ? 1 : 0);
	ImGui::TextWrapped(T(TKEY("debug_atmosphere"), "Ash %.2f  Dust %.2f  Embers %.2f  Heat %.2f  Breath cold %.2f"), weatherState.ash, weatherState.dust, weatherState.embers, weatherState.heat, weatherState.breathCold);
	ImGui::TextWrapped(T(TKEY("debug_combat"), "Splats %zu  Flash %.2f  Shock %.2f  Lasting shock %.2f  Fire %.2f  Exertion %.2f"), combatState.splats.size(), combatState.flash, combatState.shock, combatState.shockLasting, combatState.fire, combatState.exertion);
	ImGui::TextWrapped(T(TKEY("debug_blur"), "Hit blur %.2f  Transformation %.2f (%s, %.1f s)"), combatState.hitBlur, beastLevel,
		CameraFXModifiers::GetThemeName(beastVampire ? Theme::kVampireLord : Theme::kWerewolf), beastAge);
}

void CameraFX::LoadSettings(json& o_json)
{
	const std::scoped_lock lock(settingsLock);
	settings = o_json;
	const Settings defaults{};
	auto sanitize = [](float& a_value, float a_default, float a_min, float a_max) {
		a_value = Util::ClampFinite(a_value, a_default, a_min, a_max);
	};
	sanitize(settings.FrostStrength, defaults.FrostStrength, 0.0f, kMaxStrength);
	sanitize(settings.LowHealthStrength, defaults.LowHealthStrength, 0.0f, kMaxStrength);
	sanitize(settings.ExhaustionStrength, defaults.ExhaustionStrength, 0.0f, kMaxStrength);
	sanitize(settings.HungerStrength, defaults.HungerStrength, 0.0f, kMaxStrength);
	sanitize(settings.PoisonStrength, defaults.PoisonStrength, 0.0f, kMaxStrength);
	sanitize(settings.TransformationStrength, defaults.TransformationStrength, 0.0f, kMaxStrength);
	sanitize(settings.SunLensStrength, defaults.SunLensStrength, 0.0f, kMaxStrength);
	sanitize(settings.LensDirt, defaults.LensDirt, 0.0f, 1.0f);
	sanitize(settings.SunMaxHeight, defaults.SunMaxHeight, kMinSunMaxHeight, kMaxSunMaxHeight);
	sanitize(settings.MoonLensStrength, defaults.MoonLensStrength, 0.0f, kMaxStrength);
	sanitize(settings.RainStrength, defaults.RainStrength, 0.0f, kMaxStrength);
	sanitize(settings.WeatherFrostStrength, defaults.WeatherFrostStrength, 0.0f, kMaxStrength);
	sanitize(settings.AtmosphereStrength, defaults.AtmosphereStrength, 0.0f, kMaxStrength);
	sanitize(settings.BloodStrength, defaults.BloodStrength, 0.0f, kMaxStrength);
	sanitize(settings.BloodBlurStrength, defaults.BloodBlurStrength, 0.0f, kMaxStrength);
	sanitize(settings.FlashStrength, defaults.FlashStrength, 0.0f, kMaxStrength);
	sanitize(settings.HitShakeStrength, defaults.HitShakeStrength, 0.0f, kMaxStrength);
	sanitize(settings.HitBlurStrength, defaults.HitBlurStrength, 0.0f, kMaxStrength);
}

void CameraFX::SaveSettings(json& o_json)
{
	o_json = settings;
}

void CameraFX::RestoreDefaultSettings()
{
	const std::scoped_lock lock(settingsLock);
	settings = {};
}

#undef I18N_KEY_PREFIX
