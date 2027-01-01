#include "TacticalOptics.h"

#include "Log.h"
#include "LogThrottle.h"
#include "Menu/I18n.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "PostProcessing.h"
#include "Render/Annotation.h"
#include "Render/CanonicalDepth.h"
#include "Render/ComputePasses.h"
#include "Render/Engine.h"
#include "Render/FrameBuffer.h"
#include "Render/FrameDispatcher.h"
#include "Render/FrameProfiler.h"
#include "Render/FrameState.h"
#include "Render/RenderExtents.h"
#include "Render/RenderHooks.h"
#include "Render/SharedData.h"
#include "Render/SkyReflectionCube.h"
#include "Telemetry/Telemetry.h"
#include "UI/NativeWidgetsBridge.h"
#include "Utils/CSUtil.h"
#include "World/Weather/Core.h"

#include "RE/A/Actor.h"
#include "RE/B/BGSKeyword.h"
#include "RE/B/BSGeometry.h"
#include "RE/B/BSTimer.h"
#include "RE/C/ControlMap.h"
#include "RE/I/ImageSpaceModifierInstanceForm.h"
#include "RE/N/NiAVObject.h"
#include "RE/N/NiNode.h"
#include "RE/N/NiRTTI.h"
#include "RE/P/PlayerCamera.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/P/ProcessLists.h"
#include "RE/T/TESForm.h"
#include "RE/T/TESImageSpaceModifier.h"
#include "RE/T/TESRace.h"
#include "RE/U/UI.h"

#include <detours/detours.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>

namespace cs::features
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.tacticaloptics");
		namespace to = tactical_optics;

		constexpr auto kAnalyzeShaderPath = L"Data\\Shaders\\FO4\\TacticalOptics\\OpticsAnalyzeCS.hlsl";
		constexpr auto kCompositeShaderPath = L"Data\\Shaders\\FO4\\TacticalOptics\\OpticsCompositePS.hlsl";
		constexpr float kUnitsPerMeter = 70.0f;

		UINT Groups(UINT a_size, UINT a_group) noexcept
		{
			return (a_size + a_group - 1u) / a_group;
		}

		DXGI_FORMAT ToTypelessFormat(DXGI_FORMAT a_format) noexcept
		{
			switch (a_format) {
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_R8G8B8A8_TYPELESS:
				return DXGI_FORMAT_R8G8B8A8_TYPELESS;
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8A8_TYPELESS:
				return DXGI_FORMAT_B8G8R8A8_TYPELESS;
			case DXGI_FORMAT_R10G10B10A2_UNORM:
			case DXGI_FORMAT_R10G10B10A2_TYPELESS:
				return DXGI_FORMAT_R10G10B10A2_TYPELESS;
			default:
				return a_format;
			}
		}

		DXGI_FORMAT ToReadableFormat(DXGI_FORMAT a_format) noexcept
		{
			switch (a_format) {
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_R8G8B8A8_TYPELESS:
				return DXGI_FORMAT_R8G8B8A8_UNORM;
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8A8_TYPELESS:
				return DXGI_FORMAT_B8G8R8A8_UNORM;
			case DXGI_FORMAT_R10G10B10A2_TYPELESS:
				return DXGI_FORMAT_R10G10B10A2_UNORM;
			default:
				return a_format;
			}
		}

		// ---- Hotkey parsing (matches NativeOverlay::ParseHotkeySpec) ----

		struct ParsedHotkey
		{
			UINT vk = 0;
			bool ctrl = false;
			bool shift = false;
			bool alt = false;
		};

		[[nodiscard]] bool KeyHeld(int a_vk) noexcept
		{
			return ((GetKeyState(a_vk) | GetAsyncKeyState(a_vk)) & 0x8000) != 0;
		}

		[[nodiscard]] ParsedHotkey ParseHotkey(std::string_view a_raw) noexcept
		{
			ParsedHotkey out{};
			std::size_t pos = 0;
			while (pos < a_raw.size()) {
				const std::size_t plus = a_raw.find('+', pos);
				std::string_view part = plus == std::string_view::npos ? a_raw.substr(pos) : a_raw.substr(pos, plus - pos);
				while (!part.empty() && std::isspace(static_cast<unsigned char>(part.front())))
					part.remove_prefix(1);
				while (!part.empty() && std::isspace(static_cast<unsigned char>(part.back())))
					part.remove_suffix(1);
				std::string tok;
				tok.reserve(part.size());
				for (char c : part)
					tok.push_back(to::AsciiLower(c));

				if (tok == "ctrl" || tok == "control") {
					out.ctrl = true;
				} else if (tok == "shift") {
					out.shift = true;
				} else if (tok == "alt") {
					out.alt = true;
				} else if (tok.size() == 1 && tok[0] >= 'a' && tok[0] <= 'z') {
					out.vk = static_cast<UINT>('A' + (tok[0] - 'a'));
				} else if (tok.size() == 1 && tok[0] >= '0' && tok[0] <= '9') {
					out.vk = static_cast<UINT>(tok[0]);
				} else if (tok.size() >= 2 && tok[0] == 'f') {
					int n = 0;
					bool ok = true;
					for (std::size_t i = 1; i < tok.size(); ++i) {
						if (tok[i] < '0' || tok[i] > '9') {
							ok = false;
							break;
						}
						n = n * 10 + (tok[i] - '0');
					}
					if (ok && n >= 1 && n <= 24)
						out.vk = static_cast<UINT>(VK_F1 + n - 1);
				} else if (tok == "insert") {
					out.vk = VK_INSERT;
				} else if (tok == "home") {
					out.vk = VK_HOME;
				} else if (tok == "end") {
					out.vk = VK_END;
				} else if (tok == "pageup") {
					out.vk = VK_PRIOR;
				} else if (tok == "pagedown") {
					out.vk = VK_NEXT;
				}

				if (plus == std::string_view::npos)
					break;
				pos = plus + 1;
			}
			return out;
		}

		[[nodiscard]] std::uint32_t PackHotkey(const ParsedHotkey& a_hk) noexcept
		{
			if (a_hk.vk == 0u || a_hk.vk > 0xFFFFu)
				return 0u;
			std::uint32_t packed = a_hk.vk & 0xFFFFu;
			if (a_hk.ctrl)
				packed |= (1u << 16u);
			if (a_hk.shift)
				packed |= (1u << 17u);
			if (a_hk.alt)
				packed |= (1u << 18u);
			return packed;
		}

		[[nodiscard]] bool MatchesPackedHotkey(std::uint32_t a_packed, WPARAM a_vk) noexcept
		{
			const UINT vk = a_packed & 0xFFFFu;
			if (vk == 0u || static_cast<UINT>(a_vk) != vk)
				return false;
			const bool ctrl = (a_packed & (1u << 16u)) != 0u;
			const bool shift = (a_packed & (1u << 17u)) != 0u;
			const bool alt = (a_packed & (1u << 18u)) != 0u;
			return KeyHeld(VK_CONTROL) == ctrl &&
			       KeyHeld(VK_SHIFT) == shift &&
			       KeyHeld(VK_MENU) == alt;
		}

		// ---- Cross-version (OG/NG/AE) ImageSpaceModifierInstanceForm::Apply interception ----

		using ApplyFn = void (*)(RE::ImageSpaceModifierInstanceForm*);
		ApplyFn g_origImadApply = nullptr;
		std::once_flag g_applyHookOnce;

		void ImadApplyDetour(RE::ImageSpaceModifierInstanceForm* a_this)
		{
			if (a_this && TacticalOptics::GetSingleton()->OnImadApply(a_this))
				return;
			if (g_origImadApply)
				g_origImadApply(a_this);
		}

		void EnsureApplyDetourInstalled(RE::ImageSpaceModifierInstanceForm* a_instance) noexcept
		{
			if (!a_instance)
				return;
			std::call_once(g_applyHookOnce, [a_instance]() noexcept {
				auto** vtable = *reinterpret_cast<void***>(a_instance);
				// Slot 0x29 = ImageSpaceModifierInstanceForm::Apply() (identical on OG/NG/AE).
				constexpr std::size_t kApplyVtableSlot = 0x29;
				if (!vtable || !vtable[kApplyVtableSlot])
					return;
				g_origImadApply = reinterpret_cast<ApplyFn>(vtable[kApplyVtableSlot]);
				DetourTransactionBegin();
				DetourUpdateThread(GetCurrentThread());
				DetourAttach(&reinterpret_cast<PVOID&>(g_origImadApply), reinterpret_cast<PVOID>(&ImadApplyDetour));
				const LONG err = DetourTransactionCommit();
				if (err == NO_ERROR) {
					L->info("Tactical Optics: hooked ImageSpaceModifierInstanceForm::Apply via runtime vtable.");
				} else {
					g_origImadApply = nullptr;
					L->warn("Tactical Optics: failed to detour ImageSpaceModifierInstanceForm::Apply (error {}).", err);
				}
			});
		}

		struct Trigger1Hook
		{
			static RE::ImageSpaceModifierInstanceForm* thunk(RE::TESImageSpaceModifier* a_mod, float a_strength, RE::NiAVObject* a_target)
			{
				auto* inst = func(a_mod, a_strength, a_target);
				EnsureApplyDetourInstalled(inst);
				return inst;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Trigger2Hook
		{
			static RE::ImageSpaceModifierInstanceForm* thunk(const RE::BSFixedString& a_name)
			{
				auto* inst = func(a_name);
				EnsureApplyDetourInstalled(inst);
				return inst;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// ---- Skeletal bone helpers for tight 3D actor thermal capsules ----

		struct BoneSegmentDef
		{
			const char* a;
			const char* b;
			float radiusUnits;
			float tempBias;  // relative modifier vs actor base temp
		};

		// Standard Fallout 4 bipedal skeleton bones (human, ghoul, synth, super mutant, power armor).
		// Tight anatomical segments (including neck/clavicle/shoulder and pelvis/hip bridges) prevent both
		// joint cold gaps and background proximity bleed.
		constexpr std::array<BoneSegmentDef, 18> kBipedSegments{ {
			{ "HEAD", "Neck", 9.5f, 0.05f },
			{ "Neck", "Chest", 9.5f, 0.03f },
			{ "Chest", "SPINE2", 15.5f, 0.02f },
			{ "SPINE2", "Pelvis", 13.5f, 0.01f },
			{ "Neck", "LArm_UpperArm", 8.2f, 0.01f },
			{ "Neck", "RArm_UpperArm", 8.2f, 0.01f },
			{ "Chest", "LArm_UpperArm", 9.2f, 0.00f },
			{ "Chest", "RArm_UpperArm", 9.2f, 0.00f },
			{ "LArm_UpperArm", "LArm_ForeArm1", 6.8f, -0.02f },
			{ "LArm_ForeArm1", "LArm_Hand", 5.8f, -0.03f },
			{ "RArm_UpperArm", "RArm_ForeArm1", 6.8f, -0.02f },
			{ "RArm_ForeArm1", "RArm_Hand", 5.8f, -0.03f },
			{ "Pelvis", "LLeg_Thigh", 10.5f, 0.00f },
			{ "Pelvis", "RLeg_Thigh", 10.5f, 0.00f },
			{ "LLeg_Thigh", "LLeg_Calf", 9.0f, -0.02f },
			{ "LLeg_Calf", "LLeg_Foot", 8.0f, -0.04f },
			{ "RLeg_Thigh", "RLeg_Calf", 9.0f, -0.02f },
			{ "RLeg_Calf", "RLeg_Foot", 8.0f, -0.04f },
		} };

		[[nodiscard]] bool ValidPoint(const RE::NiPoint3& a_p) noexcept
		{
			return std::isfinite(a_p.x) && std::isfinite(a_p.y) && std::isfinite(a_p.z);
		}

		[[nodiscard]] bool EqualsInsensitive(std::string_view a_a, std::string_view a_b) noexcept
		{
			if (a_a.size() != a_b.size())
				return false;
			for (std::size_t i = 0; i < a_a.size(); ++i) {
				if (to::AsciiLower(a_a[i]) != to::AsciiLower(a_b[i]))
					return false;
			}
			return true;
		}

		[[nodiscard]] bool IsExcludedBoneSubtree(std::string_view a_name) noexcept
		{
			constexpr std::array<std::string_view, 15> kSkipSubtree{ {
				"camera",
				"weapon",
				"attach",
				"fx",
				"emit",
				"light",
				"sound",
				"audio",
				"decal",
				"marker",
				"animobject",
				"muzzle",
				"projectile",
				"holster",
				"magic",
			} };
			for (auto tok : kSkipSubtree) {
				if (to::ContainsInsensitive(a_name, tok))
					return true;
			}
			return false;
		}

		[[nodiscard]] bool IsStructuralOrTinyBone(std::string_view a_name) noexcept
		{
			if (a_name.empty())
				return true;
			constexpr std::array<std::string_view, 14> kExactRoots{ {
				"root",
				"scene root",
				"skeleton",
				"skeletonexport",
				"npc",
				"npc root",
				"npc root [root]",
				"com",
				"npc com",
				"npc com [com]",
				"bip01",
				"origin",
				"characterbumper",
				"charactercontroller",
			} };
			for (auto exact : kExactRoots) {
				if (EqualsInsensitive(a_name, exact))
					return true;
			}
			constexpr std::array<std::string_view, 24> kTinyOrHelper{ {
				"finger",
				"thumb",
				"index",
				"middle",
				"ring",
				"pinky",
				"toe",
				"ear",
				"eyelid",
				"brow",
				"lip",
				"tongue",
				"nose",
				"antenna",
				"helper",
				"constraint",
				"ragdoll",
				"collision",
				"target",
				"twist",
				"lagbone",
				"bumper",
				"skin",
				"spit",
			} };
			for (auto tok : kTinyOrHelper) {
				if (to::ContainsInsensitive(a_name, tok))
					return true;
			}
			return false;
		}

		[[nodiscard]] bool IsCoreBodyBone(std::string_view a_name) noexcept
		{
			constexpr std::array<std::string_view, 17> kCoreTokens{ {
				"spine",
				"chest",
				"torso",
				"pelvis",
				"body",
				"head",
				"neck",
				"jaw",
				"clavicle",
				"shoulder",
				"abdomen",
				"thorax",
				"rib",
				"hull",
				"chassis",
				"carapace",
				"core",
			} };
			for (auto tok : kCoreTokens) {
				if (to::ContainsInsensitive(a_name, tok))
					return true;
			}
			return false;
		}

		[[nodiscard]] bool IsHeadBone(std::string_view a_name) noexcept
		{
			return to::ContainsInsensitive(a_name, "head") ||
			       to::ContainsInsensitive(a_name, "jaw") ||
			       to::ContainsInsensitive(a_name, "skull");
		}

		[[nodiscard]] bool IsTailBone(std::string_view a_name) noexcept
		{
			return to::ContainsInsensitive(a_name, "tail");
		}
	}

	void TacticalOptics::SyncCachedHotkeys(const Settings& a_settings) noexcept
	{
		_toggleHotkeyPacked.store(PackHotkey(ParseHotkey(a_settings.toggleHotkey)), std::memory_order_relaxed);
		_cycleModeHotkeyPacked.store(PackHotkey(ParseHotkey(a_settings.cycleModeHotkey)), std::memory_order_relaxed);
	}

	TacticalOptics* TacticalOptics::GetSingleton()
	{
		static TacticalOptics instance;
		return &instance;
	}

	bool TacticalOptics::Configure(const toml::table& a_config, std::string& a_error)
	{
		return _live.Configure(a_config, a_error);
	}

	void TacticalOptics::InstallImadHooks()
	{
		try {
			stl::detour_thunk<Trigger1Hook>(RE::ID::ImageSpaceModifierInstanceForm::Trigger1);
			stl::detour_thunk<Trigger2Hook>(RE::ID::ImageSpaceModifierInstanceForm::Trigger2);
		} catch (const std::exception& e) {
			L->warn("Tactical Optics: IMAD trigger hooks unavailable ({}); manual mode still works.", e.what());
		}
	}

	void TacticalOptics::Load()
	{
		SyncCachedHotkeys(_settings);
		InstallImadHooks();
		// Capture FO4's hardware 0x80 actor/creature stencil right after DeferredPrePass (before DeferredLights clears it).
		(void)cs::engine::RegisterPostDeferredPrePass(*this, [this] { OnPostDeferredPrePass(); }, cs::engine::HookPriority::Late);
		if (!cs::engine::RegisterPreImagespace(*this, [this] { OnPreImagespace(); }, cs::engine::HookPriority::Late)) {
			FailLoad("Tactical Optics needs the PreImagespace hook.");
			return;
		}
		// Run strictly BEFORE NativeOverlay::OnTonemapped (EnclosingPost) so the panel backdrop sees live optics too.
		if (!cs::engine::RegisterPostTonemap(*this, [this] { OnPostTonemap(); }, cs::engine::HookPriority::Early)) {
			FailLoad("Tactical Optics needs the PostTonemap hook.");
			return;
		}
	}

	void TacticalOptics::ResolveThermalKeywords()
	{
		_keywords.robot = RE::TESForm::GetFormByEditorID<RE::BGSKeyword>("ActorTypeRobot");
		_keywords.turret = RE::TESForm::GetFormByEditorID<RE::BGSKeyword>("ActorTypeTurret");
		_keywords.synth = RE::TESForm::GetFormByEditorID<RE::BGSKeyword>("ActorTypeSynth");
		_keywords.bug = RE::TESForm::GetFormByEditorID<RE::BGSKeyword>("ActorTypeBug");
		_keywords.mirelurk = RE::TESForm::GetFormByEditorID<RE::BGSKeyword>("ActorTypeMirelurk");
		_keywords.powerArmor = RE::TESForm::GetFormByEditorID<RE::BGSKeyword>("isPowerArmorFrame");
		_keywords.resolved = true;
	}

	void TacticalOptics::OnDataLoaded()
	{
		ResolveThermalKeywords();
	}

	bool TacticalOptics::CompileShaders()
	{
		auto analyze = cs::util::CompileShaderAs<ID3D11ComputeShader>(kAnalyzeShaderPath, {}, "CS_OpticsAnalyze");
		auto copyStencil = cs::util::CompileShaderAs<ID3D11ComputeShader>(kAnalyzeShaderPath, { { "COPY_STENCIL_CS", "1" } }, "CS_CopyStencil");
		auto composite = cs::util::CompileShaderAs<ID3D11PixelShader>(kCompositeShaderPath, {}, "main");
		if (!analyze || !copyStencil || !composite) {
			L->error("Tactical Optics: shader compilation failed (analyze={}, copyStencil={}, composite={}).",
				static_cast<bool>(analyze), static_cast<bool>(copyStencil), static_cast<bool>(composite));
			return false;
		}
		cs::util::detail::SetShaderName(analyze.get(), "TacticalOptics/Analyze.CS");
		cs::util::detail::SetShaderName(copyStencil.get(), "TacticalOptics/CopyStencil.CS");
		cs::util::detail::SetShaderName(composite.get(), "TacticalOptics/Composite.PS");
		_analyzeCS = std::move(analyze);
		_copyStencilCS = std::move(copyStencil);
		_compositePS = std::move(composite);
		return true;
	}

	void TacticalOptics::OnD3D11Ready(IDXGIAdapter*, ID3D11Device* a_device)
	{
		_device = a_device;
		if (!a_device)
			return;
		try {
			_fullscreenPass.Create(a_device);
			_analyzeCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<AnalyzeCB>());
			_analyzeCB->SetName("TacticalOptics/Analyze.CB");
			_compositeCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<CompositeCB>());
			_compositeCB->SetName("TacticalOptics/Composite.CB");
			_shadersReady = CompileShaders();
		} catch (const std::exception& e) {
			L->error("Tactical Optics: D3D11 setup failed: {}", e.what());
			_shadersReady = false;
		}
	}

	void TacticalOptics::OnEnabledChanged(bool a_enabled) noexcept
	{
		if (!a_enabled) {
			_envelope = 0.0f;
			_warmUpFlash = 0.0f;
			_releaseRequested.store(true, std::memory_order_release);
		}
	}

	bool TacticalOptics::ReloadShaders(std::string& a_error)
	{
		if (!CompileShaders()) {
			a_error = "Tactical Optics shader reload failed";
			return false;
		}
		_shadersReady = true;
		return true;
	}

	void TacticalOptics::ReleaseGpuResources() noexcept
	{
		_signalTex.reset();
		_prepassStencilTex.reset();
		_fallbackMainStencilSRV = nullptr;
		_cachedMainDepthTex = nullptr;
		_prepassStencilFrame = ~0ull;
		_capsuleBuffer.reset();
		_sceneCopySRV = nullptr;
		_sceneCopyTex = nullptr;
		_sceneCopyW = 0u;
		_sceneCopyH = 0u;
		_sceneCopyFormat = DXGI_FORMAT_UNKNOWN;
		_signalW = 0u;
		_signalH = 0u;
		_analyzedFrame = ~0ull;
	}

	bool TacticalOptics::EnsurePrepassStencilResources(UINT a_activeWidth, UINT a_activeHeight)
	{
		if (a_activeWidth == 0u || a_activeHeight == 0u)
			return false;
		if (!_prepassStencilTex || _prepassStencilTex->desc.Width != a_activeWidth || _prepassStencilTex->desc.Height != a_activeHeight) {
			_prepassStencilTex = cs::render::CreateComputeTexture(
				a_activeWidth, a_activeHeight, DXGI_FORMAT_R8_UINT, "TacticalOptics/PrepassStencil");
		}
		return _prepassStencilTex != nullptr;
	}

	ID3D11ShaderResourceView* TacticalOptics::ResolveMainStencilSRV(ID3D11Device* a_device)
	{
		if (auto* engineStencil = cs::engine::GetDepthStencilStencilSRV(RE::BSGraphics::DepthStencilTargetID::kMain))
			return engineStencil;
		auto* depthTex = cs::engine::GetDepthStencilTexture(RE::BSGraphics::DepthStencilTargetID::kMain);
		if (!depthTex || !a_device)
			return nullptr;
		if (depthTex != _cachedMainDepthTex) {
			_cachedMainDepthTex = depthTex;
			_fallbackMainStencilSRV = nullptr;
			D3D11_TEXTURE2D_DESC td{};
			depthTex->GetDesc(&td);
			DXGI_FORMAT stencilFmt = DXGI_FORMAT_UNKNOWN;
			if (td.Format == DXGI_FORMAT_R24G8_TYPELESS)
				stencilFmt = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
			else if (td.Format == DXGI_FORMAT_R32G8X24_TYPELESS)
				stencilFmt = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
			if (stencilFmt != DXGI_FORMAT_UNKNOWN) {
				D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
				sd.Format = stencilFmt;
				sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
				sd.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 };
				if (SUCCEEDED(a_device->CreateShaderResourceView(depthTex, &sd, _fallbackMainStencilSRV.put()))) {
					cs::render::annotation::SetName(_fallbackMainStencilSRV.get(), "TacticalOptics/MainStencil.SRV");
				}
			}
		}
		return _fallbackMainStencilSRV.get();
	}

	bool TacticalOptics::EnsureAnalyzeResources(UINT a_activeWidth, UINT a_activeHeight)
	{
		if (a_activeWidth == 0u || a_activeHeight == 0u)
			return false;
		if (!_signalTex || _signalTex->desc.Width != a_activeWidth || _signalTex->desc.Height != a_activeHeight) {
			_signalTex = cs::render::CreateComputeTexture(
				a_activeWidth, a_activeHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, "TacticalOptics/Signal");
			if (!_signalTex)
				return false;
			_signalW = a_activeWidth;
			_signalH = a_activeHeight;
		}
		if (!_capsuleBuffer) {
			_capsuleBuffer = std::make_unique<buffer::StructuredBuffer>(
				buffer::StructuredBufferDesc<ThermalCapsule>(kMaxThermalCapsules, false, true), kMaxThermalCapsules);
			_capsuleBuffer->CreateSRV();
			_capsuleBuffer->SetName("TacticalOptics/ThermalCapsules");
		}
		return _signalTex && _capsuleBuffer;
	}

	bool TacticalOptics::EnsureSceneCopy(ID3D11Device* a_device, UINT a_width, UINT a_height, DXGI_FORMAT a_format)
	{
		if (!a_device || a_width == 0u || a_height == 0u)
			return false;
		if (_sceneCopyTex && _sceneCopySRV && _sceneCopyW == a_width && _sceneCopyH == a_height && _sceneCopyFormat == a_format)
			return true;
		_sceneCopySRV = nullptr;
		_sceneCopyTex = nullptr;
		const D3D11_TEXTURE2D_DESC desc{
			.Width = a_width,
			.Height = a_height,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = ToTypelessFormat(a_format),
			.SampleDesc = { .Count = 1 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE
		};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = ToReadableFormat(a_format);
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;
		if (FAILED(a_device->CreateTexture2D(&desc, nullptr, _sceneCopyTex.put())) ||
			FAILED(a_device->CreateShaderResourceView(_sceneCopyTex.get(), &srvDesc, _sceneCopySRV.put()))) {
			_sceneCopySRV = nullptr;
			_sceneCopyTex = nullptr;
			return false;
		}
		cs::render::annotation::SetName(_sceneCopyTex.get(), "TacticalOptics/SceneCopy");
		_sceneCopyW = a_width;
		_sceneCopyH = a_height;
		_sceneCopyFormat = a_format;
		return true;
	}

	bool TacticalOptics::OnImadApply(RE::ImageSpaceModifierInstanceForm* a_instance) noexcept
	{
		if (!IsEnabled() || !_shadersReady || !_settings.replaceVanillaNightVision || !a_instance || !a_instance->imageSpaceMod)
			return false;
		const auto* mod = a_instance->imageSpaceMod;
		const std::string_view editorId = mod->formEditorID.c_str() ? std::string_view(mod->formEditorID.c_str()) : std::string_view{};
		const auto kind = to::ClassifyNightVisionImad(mod->GetFormID(), editorId, _settings.customImadTokens);
		if (kind == to::ImadMatchKind::kNone)
			return false;

		_imadInterceptCount.fetch_add(1u, std::memory_order_relaxed);
		if (kind != to::ImadMatchKind::kTransitionSuppressOnly) {
			const float s = std::clamp(a_instance->strength, 0.0f, 1.0f);
			if (s > 0.01f) {
				_imadLastFrame.store(cs::engine::GetFrameCount(), std::memory_order_release);
				_imadKind.store(static_cast<std::uint32_t>(kind), std::memory_order_release);
				_imadStrength.store(s, std::memory_order_release);
			}
		}
		// Suppress vanilla green tint/blur IMAD completely.
		return true;
	}

	bool TacticalOptics::OnKeyDown(WPARAM a_vk) noexcept
	{
		if (!IsEnabled())
			return false;
		const auto fs = cs::render::GetFrameState();
		if (fs.mainOrLoading)
			return false;
		if (const auto* ctrl = RE::ControlMap::GetSingleton(); ctrl && ctrl->byTextEntryCount > 0)
			return false;
		if (const auto* ui = RE::UI::GetSingleton()) {
			if (ui->GetMenuOpen("Console") || ui->GetMenuOpen("TerminalMenu") || ui->GetMenuOpen("PipboyMenu") || ui->GetMenuOpen("PauseMenu"))
				return false;
		}

		const bool isToggle = MatchesPackedHotkey(_toggleHotkeyPacked.load(std::memory_order_relaxed), a_vk);
		const bool isCycle = !isToggle && MatchesPackedHotkey(_cycleModeHotkeyPacked.load(std::memory_order_relaxed), a_vk);
		if (!isToggle && !isCycle)
			return false;

		try {
			cs::render::PostToFrame([this, isToggle] {
				const auto current = static_cast<OpticsMode>(_settings.mode);
				std::uint32_t nextMode = 0u;
				if (isToggle) {
					if (current == OpticsMode::kOff) {
						nextMode = std::clamp(
							_lastNonZeroMode.load(std::memory_order_relaxed),
							static_cast<std::uint32_t>(OpticsMode::kNvgGreen),
							static_cast<std::uint32_t>(OpticsMode::kEnvgFusion));
					} else {
						_lastNonZeroMode.store(static_cast<std::uint32_t>(current), std::memory_order_relaxed);
						nextMode = static_cast<std::uint32_t>(OpticsMode::kOff);
					}
				} else {
					const std::uint32_t cur = static_cast<std::uint32_t>(current);
					nextMode = (cur == 0u || cur >= static_cast<std::uint32_t>(OpticsMode::kEnvgFusion)) ?
					               static_cast<std::uint32_t>(OpticsMode::kNvgGreen) :
					               (cur + 1u);
					_lastNonZeroMode.store(nextMode, std::memory_order_relaxed);
				}
				toml::table patch;
				patch.insert("Mode", std::string(to::kModeChoices[nextMode].text));
				std::string err;
				(void)FeatureManager::Get().CommitLiveSettings(*this, patch, settings::Scope::kImmediate, settings::Persist::kNo, "TacticalOptics::Hotkey", err);
			});
		} catch (...) {
			return false;
		}
		return true;
	}

	void TacticalOptics::BuildThermalCapsules(
		std::array<ThermalCapsule, kMaxThermalCapsules>& a_out,
		std::uint32_t& a_outCount,
		std::uint32_t& a_outActors)
	{
		a_outCount = 0u;
		a_outActors = 0u;

		const auto camRecord = cs::engine::GetCapturedWorldCameraRecord(cs::engine::GetFrameCount());
		if (!camRecord)
			return;
		const float camX = camRecord->PosAdjust.x;
		const float camY = camRecord->PosAdjust.y;
		const float camZ = camRecord->PosAdjust.z;
		const auto basis = cs::engine::GetCameraWorldBasis(*camRecord);

		const float maxRangeUnits = std::clamp(_settings.thermalMaxRangeMeters, 30.0f, 250.0f) * kUnitsPerMeter;
		const float maxRangeSq = maxRangeUnits * maxRangeUnits;

		auto* player = RE::PlayerCharacter::GetSingleton();
		const auto* camera = RE::PlayerCamera::GetSingleton();
		const bool playerFirstPerson = camera && camera->currentState &&
		                               camera->currentState->id == RE::CameraStates::kFirstPerson;

		struct Candidate
		{
			RE::Actor* actor;
			float distSq;
		};
		std::array<Candidate, 64> candidates{};
		std::size_t candCount = 0u;

		auto consider = [&](RE::Actor* a_actor) {
			if (!a_actor || !a_actor->Is3DLoaded() || candCount >= candidates.size())
				return;
			if (a_actor == player && playerFirstPerson)
				return;
			const auto p = a_actor->GetPosition();
			if (!ValidPoint(p))
				return;
			const float dx = p.x - camX;
			const float dy = p.y - camY;
			const float dz = p.z - camZ;
			const float d2 = dx * dx + dy * dy + dz * dz;
			if (d2 > maxRangeSq)
				return;
			// Coarse forward-hemisphere cull (keeps close peripheral actors within 6 m).
			const float fwd = dx * basis.forward.x + dy * basis.forward.y + dz * basis.forward.z;
			if (fwd < -420.0f)
				return;
			candidates[candCount++] = { a_actor, d2 };
		};

		if (player)
			consider(player);
		if (const auto* lists = RE::ProcessLists::GetSingleton()) {
			for (const auto& handle : lists->highActorHandles) {
				const auto ptr = handle.get();
				if (ptr && ptr.get() != player)
					consider(ptr.get());
			}
		}

		if (candCount > 1u) {
			std::sort(candidates.begin(), candidates.begin() + static_cast<std::ptrdiff_t>(candCount),
				[](const Candidate& a, const Candidate& b) { return a.distSq < b.distSq; });
		}

		auto emitCapsule = [&](const RE::NiPoint3& a_p0, const RE::NiPoint3& a_p1, float a_radius, float a_temp, bool a_insulated) {
			if (a_outCount >= kMaxThermalCapsules || !ValidPoint(a_p0) || !ValidPoint(a_p1))
				return;
			ThermalCapsule& c = a_out[a_outCount++];
			c.p0[0] = a_p0.x - camX;
			c.p0[1] = a_p0.y - camY;
			c.p0[2] = a_p0.z - camZ;
			c.radius = std::clamp(a_radius, 3.0f, 180.0f);
			c.p1[0] = a_p1.x - camX;
			c.p1[1] = a_p1.y - camY;
			c.p1[2] = a_p1.z - camZ;
			const float t = std::clamp(a_temp, 0.05f, 1.0f);
			c.temperature = a_insulated ? -t : t;
		};

		for (std::size_t i = 0; i < candCount && a_outCount < kMaxThermalCapsules; ++i) {
			auto* actor = candidates[i].actor;
			auto* root = actor->Get3D(false);
			if (!root)
				continue;

			const auto life = actor->GetLifeState();
			const bool alive = (life == RE::ACTOR_LIFE_STATE::kAlive ||
								life == RE::ACTOR_LIFE_STATE::kUnconscious ||
								life == RE::ACTOR_LIFE_STATE::kBleedout ||
								life == RE::ACTOR_LIFE_STATE::kRestrained ||
								life == RE::ACTOR_LIFE_STATE::kEssentialDown);
			const auto* race = actor->GetRace();
			const bool isRobot = race && ((_keywords.robot && race->HasKeyword(_keywords.robot)) ||
											 (_keywords.turret && race->HasKeyword(_keywords.turret)));
			const bool isColdCreature = race && ((_keywords.bug && race->HasKeyword(_keywords.bug)) ||
													(_keywords.mirelurk && race->HasKeyword(_keywords.mirelurk)));
			const bool isSynth = race && _keywords.synth && race->HasKeyword(_keywords.synth);
			const bool isPowerArmor = race && _keywords.powerArmor && race->HasKeyword(_keywords.powerArmor);

			// Physical relative LWIR temperatures in [0..1]:
			//   Alive human / mammal / super mutant / ghoul : 0.90 (~37 C)
			//   Alive synth                                 : 0.80 (~33 C)
			//   Alive robot / turret                        : 0.78 (hot internal core, metal-insulated shell)
			//   Alive cold-blooded insect / mirelurk        : 0.44 (~ambient + 6 C)
			//   Dead body                                   : 0.36 (cooling residual warmth)
			float baseTemp = 0.90f;
			bool insulated = isRobot || isPowerArmor;
			if (!alive) {
				baseTemp = isRobot ? 0.34f : 0.36f;
			} else if (isRobot) {
				baseTemp = 0.78f;
			} else if (isColdCreature) {
				baseTemp = 0.44f;
			} else if (isSynth) {
				baseTemp = 0.80f;
			}

			++a_outActors;

			// Try tight anatomical skeletal bone capsules first (accurate humanoid/power-armor/mutant/ghoul silhouettes).
			// Require a complete humanoid core (>= 8 matched segments); partial matches on non-humanoid rigs
			// roll back cleanly to the generic creature skeletal traversal below.
			const std::uint32_t actorStartCapsule = a_outCount;
			std::uint32_t addedForActor = 0u;
			const float scale = std::clamp(root->world.scale, 0.5f, 3.0f);
			for (const auto& seg : kBipedSegments) {
				if (a_outCount >= kMaxThermalCapsules)
					break;
				auto* nodeA = root->GetObjectByName(RE::BSFixedString(seg.a));
				auto* nodeB = root->GetObjectByName(RE::BSFixedString(seg.b));
				if (nodeA && nodeB) {
					emitCapsule(nodeA->world.translate, nodeB->world.translate, seg.radiusUnits * scale, baseTemp + seg.tempBias, insulated);
					++addedForActor;
				}
			}
			if (addedForActor > 0u && addedForActor < 8u) {
				a_outCount = actorStartCapsule;
				addedForActor = 0u;
			}

			// Generic two-pass skeletal traversal for non-humanoid creatures and articulated robots (Deathclaws,
			// dogs, Yao Guai, Mirelurks, Radscorpions, Assaultrons, Sentry Bots, Behemoths, modded rigs):
			// measures actual skeletal span (world.scale is 1.0 even on 3.2 m Deathclaws!) so giant-creature
			// torsos/heads/arms get full anatomical surface coverage while keeping feet/pavement cold.
			if (addedForActor == 0u) {
				const auto actorPos = actor->GetPosition();
				struct BoneItem
				{
					RE::NiNode* node = nullptr;
					RE::NiNode* validParent = nullptr;
				};
				struct RawBoneSeg
				{
					RE::NiPoint3 p0;
					RE::NiPoint3 p1;
					float len = 0.0f;
					bool core = false;
					bool head = false;
					bool tail = false;
				};
				std::array<BoneItem, 160> queue{};
				std::array<RawBoneSeg, 48> segs{};
				std::size_t qHead = 0u;
				std::size_t qTail = 0u;
				std::size_t segCount = 0u;
				float minX = 1e9f, maxX = -1e9f;
				float minY = 1e9f, maxY = -1e9f;
				float minZ = 1e9f, maxZ = -1e9f;
				bool haveBounds = false;

				if (auto* rootNode = netimmerse_cast<RE::NiNode*>(root)) {
					queue[qTail++] = { rootNode, nullptr };
				}
				const float maxReach = 480.0f * scale;
				const float maxReachSq = maxReach * maxReach;
				while (qHead < qTail) {
					const BoneItem item = queue[qHead++];
					RE::NiNode* node = item.node;
					if (!node || node->GetAppCulled())
						continue;

					const std::string_view name = node->name.c_str() ? std::string_view(node->name.c_str()) : std::string_view{};
					if (node != root && !name.empty() && IsExcludedBoneSubtree(name))
						continue;

					const bool isBodyBone = (node != root) && !IsStructuralOrTinyBone(name);
					if (isBodyBone) {
						const auto p1 = node->world.translate;
						if (ValidPoint(p1)) {
							const float d1x = p1.x - actorPos.x;
							const float d1y = p1.y - actorPos.y;
							const float d1z = p1.z - actorPos.z;
							if ((d1x * d1x + d1y * d1y + d1z * d1z) <= maxReachSq) {
								minX = std::min(minX, p1.x);
								maxX = std::max(maxX, p1.x);
								minY = std::min(minY, p1.y);
								maxY = std::max(maxY, p1.y);
								minZ = std::min(minZ, p1.z);
								maxZ = std::max(maxZ, p1.z);
								haveBounds = true;

								if (item.validParent && segCount < segs.size()) {
									const auto p0 = item.validParent->world.translate;
									if (ValidPoint(p0)) {
										const float d0x = p0.x - actorPos.x;
										const float d0y = p0.y - actorPos.y;
										const float d0z = p0.z - actorPos.z;
										const float dx = p1.x - p0.x;
										const float dy = p1.y - p0.y;
										const float dz = p1.z - p0.z;
										const float segLen = std::sqrt(dx * dx + dy * dy + dz * dz);
										if (segLen >= 4.0f * scale && segLen <= 170.0f * scale &&
											(d0x * d0x + d0y * d0y + d0z * d0z) <= maxReachSq &&
											std::max(p0.z, p1.z) > actorPos.z + 4.0f) {
											const std::string_view parentName = item.validParent->name.c_str() ?
											                                        std::string_view(item.validParent->name.c_str()) :
											                                        std::string_view{};
											const bool tail = IsTailBone(name) || IsTailBone(parentName);
											const bool head = IsHeadBone(name) || IsHeadBone(parentName);
											const bool core = !tail && (IsCoreBodyBone(name) || IsCoreBodyBone(parentName));
											segs[segCount++] = { p0, p1, segLen, core, head, tail };
										}
									}
								}
							}
						}
					}

					RE::NiNode* nextParent = isBodyBone ? node : item.validParent;
					for (const auto& child : node->children) {
						if (!child || qTail >= queue.size())
							continue;
						if (auto* childNode = netimmerse_cast<RE::NiNode*>(child.get())) {
							queue[qTail++] = { childNode, nextParent };
						}
					}
				}

				if (segCount > 0u) {
					const float skelHeight = haveBounds ? std::max(0.0f, maxZ - minZ) : (115.0f * scale);
					const float skelHoriz = haveBounds ? std::hypot(maxX - minX, maxY - minY) : (80.0f * scale);
					const float skelSpan = std::max(skelHeight, skelHoriz * 0.72f);
					const float creatureScale = std::clamp(skelSpan / 115.0f, 0.55f * scale, 2.8f * scale);

					constexpr std::uint32_t kMaxCreatureCapsules = 40u;
					auto emitRawSeg = [&](const RawBoneSeg& s) {
						if (a_outCount >= kMaxThermalCapsules || addedForActor >= kMaxCreatureCapsules)
							return;
						float radius = 0.0f;
						float tempBias = -0.02f;
						if (s.head) {
							radius = std::clamp(std::max(s.len * 0.56f, 15.0f * creatureScale), 9.0f * creatureScale, 32.0f * creatureScale);
							tempBias = 0.04f;
						} else if (s.core) {
							radius = std::clamp(std::max(s.len * 0.62f, 21.0f * creatureScale), 11.0f * creatureScale, 48.0f * creatureScale);
							tempBias = 0.02f;
						} else if (s.tail) {
							radius = std::clamp(s.len * 0.30f, 5.0f * creatureScale, 14.0f * creatureScale);
							tempBias = -0.04f;
						} else {
							radius = std::clamp(std::max(s.len * 0.34f, 11.5f * creatureScale), 6.0f * creatureScale, 26.0f * creatureScale);
							tempBias = -0.02f;
						}
						RE::NiPoint3 p0 = s.p0;
						RE::NiPoint3 p1 = s.p1;
						const float minEndZ = std::min(p0.z, p1.z);
						if (minEndZ < actorPos.z + 18.0f) {
							radius = std::min(radius, 15.0f * std::min(creatureScale, 1.45f));
							p0.z = std::max(p0.z, actorPos.z + 6.0f);
							p1.z = std::max(p1.z, actorPos.z + 6.0f);
						}
						emitCapsule(p0, p1, radius, baseTemp + tempBias, insulated);
						++addedForActor;
					};

					// Emit head/core/limbs first so long multi-segment tails never starve torso or limbs.
					for (std::size_t sIdx = 0u; sIdx < segCount; ++sIdx) {
						if (!segs[sIdx].tail)
							emitRawSeg(segs[sIdx]);
					}
					for (std::size_t sIdx = 0u; sIdx < segCount; ++sIdx) {
						if (segs[sIdx].tail)
							emitRawSeg(segs[sIdx]);
					}
				}
			}

			// Last-resort fallback for unrigged mechanical actors (e.g., static turrets, Eyebots):
			// use tight BSGeometry spheres kept cleanly above ground level to avoid pavement bleed.
			if (addedForActor == 0u) {
				const auto actorPos = actor->GetPosition();
				std::array<RE::NiAVObject*, 32> stack{};
				std::size_t sp = 0u;
				stack[sp++] = root;
				std::uint32_t geomAdded = 0u;
				while (sp > 0u && a_outCount < kMaxThermalCapsules && geomAdded < 8u) {
					RE::NiAVObject* obj = stack[--sp];
					if (!obj || obj->GetAppCulled())
						continue;
					if (auto* geom = netimmerse_cast<RE::BSGeometry*>(obj)) {
						const float r = geom->worldBound.fRadius;
						if (std::isfinite(r) && r > 3.0f && r < 240.0f) {
							const float effR = std::clamp(r * 0.48f, 6.0f, 55.0f);
							auto center = geom->worldBound.center;
							if (center.z >= actorPos.z - 20.0f && center.z < actorPos.z + effR * 0.85f)
								center.z = actorPos.z + effR * 0.85f;
							emitCapsule(center, center, effR, baseTemp, insulated);
							++geomAdded;
							++addedForActor;
						}
					} else if (auto* node = netimmerse_cast<RE::NiNode*>(obj)) {
						for (const auto& child : node->children) {
							if (child && sp < stack.size())
								stack[sp++] = child.get();
						}
					}
				}
				if (addedForActor == 0u) {
					const float r = std::clamp(root->worldBound.fRadius * 0.45f, 14.0f, 60.0f);
					emitCapsule({ actorPos.x, actorPos.y, actorPos.z + r * 0.9f }, { actorPos.x, actorPos.y, actorPos.z + r * 1.5f }, r * 0.45f, baseTemp, insulated);
				}
			}
		}
	}

	void TacticalOptics::OnPostDeferredPrePass()
	{
		const auto fs = cs::render::GetFrameState();
		if (!IsEnabled() || !_shadersReady || !_copyStencilCS || !_device || fs.mainOrLoading)
			return;
		if (cs::engine::GetSkyReflectionCubeCapture().has_value() || cs::engine::IsInWaterUpdate())
			return;

		// Zero overhead when thermal optics are not active or selected.
		const auto manualMode = static_cast<OpticsMode>(_settings.mode);
		const bool wantThermal = to::ModeNeedsThermal(_activeMode) ||
		                         to::ModeNeedsThermal(_displayMode) ||
		                         to::ModeNeedsThermal(manualMode);
		if (!wantThermal) {
			if (_prepassStencilTex) {
				_prepassStencilTex.reset();
				_prepassStencilFrame = ~0ull;
			}
			return;
		}

		auto* context = cs::engine::GetImmediateContext();
		auto* depthTex = cs::engine::GetDepthStencilTexture(RE::BSGraphics::DepthStencilTargetID::kMain);
		auto* rawStencilSRV = ResolveMainStencilSRV(_device);
		if (!context || !depthTex || !rawStencilSRV)
			return;

		D3D11_TEXTURE2D_DESC dd{};
		depthTex->GetDesc(&dd);
		const auto renderRes = cs::render::GetRenderResolution().render;
		const UINT activeW = renderRes.width > 0u ? (std::min)(renderRes.width, dd.Width) : dd.Width;
		const UINT activeH = renderRes.height > 0u ? (std::min)(renderRes.height, dd.Height) : dd.Height;
		if (!EnsurePrepassStencilResources(activeW, activeH))
			return;

		cs::render::annotation::ScopedEvent event("TacticalOptics::CopyPrepassStencil");
		cs::engine::ComputeOMScope omScope(context, 1, 1, 0, 0);
		ID3D11ShaderResourceView* srv = rawStencilSRV;
		ID3D11UnorderedAccessView* uav = _prepassStencilTex->uav.get();
		context->CSSetShaderResources(0, 1, &srv);
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShader(_copyStencilCS.get(), nullptr, 0);
		context->Dispatch(Groups(activeW, 8u), Groups(activeH, 8u), 1u);

		ID3D11ShaderResourceView* noSRV = nullptr;
		ID3D11UnorderedAccessView* noUAV = nullptr;
		context->CSSetShaderResources(0, 1, &noSRV);
		context->CSSetUnorderedAccessViews(0, 1, &noUAV, nullptr);
		_prepassStencilFrame = cs::engine::GetFrameCount();
	}

	void TacticalOptics::OnPreImagespace()
	{
		if (_releaseRequested.exchange(false, std::memory_order_acq_rel))
			ReleaseGpuResources();

		const auto fs = cs::render::GetFrameState();
		if (!IsEnabled() || !_shadersReady || fs.mainOrLoading) {
			_activeMode = OpticsMode::kOff;
			_envelope = 0.0f;
			_telemetryMode.store(0u, std::memory_order_relaxed);
			_telemetryStrength.store(0.0f, std::memory_order_relaxed);
			_telemetryTriggerSource.store(0u, std::memory_order_relaxed);
			return;
		}

		// Determine active mode: manual override takes precedence; otherwise follow intercepted vanilla NV IMAD.
		const std::uint64_t frame = cs::engine::GetFrameCount();
		const std::uint64_t imadFrame = _imadLastFrame.load(std::memory_order_acquire);
		// Allow a 2-frame window (and preserve active IMAD while paused) so there is zero flicker.
		const bool imadActive = _settings.replaceVanillaNightVision &&
		                        imadFrame > 0u &&
		                        (fs.paused ? (frame >= imadFrame && frame - imadFrame <= 4u) : (frame >= imadFrame && frame - imadFrame <= 2u));

		OpticsMode targetMode = static_cast<OpticsMode>(_settings.mode);
		float targetStrength = (targetMode != OpticsMode::kOff) ? 1.0f : 0.0f;
		bool fromScope = false;
		std::uint32_t sourceCode = (targetMode != OpticsMode::kOff) ? 1u : 0u;

		if (targetMode != OpticsMode::kOff) {
			_lastNonZeroMode.store(static_cast<std::uint32_t>(targetMode), std::memory_order_relaxed);
		} else if (imadActive) {
			const auto kind = static_cast<to::ImadMatchKind>(_imadKind.load(std::memory_order_acquire));
			if (kind == to::ImadMatchKind::kScopeNightVision) {
				targetMode = static_cast<OpticsMode>(_settings.scopeNightVisionMode);
				fromScope = true;
				sourceCode = 2u;
			} else if (kind == to::ImadMatchKind::kFullScreenNightVision) {
				targetMode = static_cast<OpticsMode>(_settings.vanillaNightVisionMode);
				sourceCode = 3u;
			}
			targetStrength = std::clamp(_imadStrength.load(std::memory_order_acquire), 0.0f, 1.0f);
		}

		const auto* timer = RE::BSTimer::GetSingleton();
		const float dt = std::clamp(timer ? timer->realTimeDelta : (1.0f / 60.0f), 0.0f, 0.1f);
		_clockSec = std::fmod(_clockSec + dt, 10000.0f);

		const bool wasOff = (_envelope <= 0.001f);
		if (targetMode != OpticsMode::kOff && targetStrength > 0.001f) {
			_displayMode = targetMode;
			_activeFromScope = fromScope;
			const float rate = 1.0f - std::exp(-dt * 12.0f);
			_envelope = std::lerp(_envelope, targetStrength, rate);
			if (wasOff)
				_warmUpFlash = 1.0f;
		} else {
			const float rate = 1.0f - std::exp(-dt * 14.0f);
			_envelope = std::lerp(_envelope, 0.0f, rate);
			if (_envelope < 0.003f) {
				_envelope = 0.0f;
				_displayMode = OpticsMode::kOff;
			}
		}
		_warmUpFlash *= std::exp(-dt * 7.5f);
		if (_warmUpFlash < 0.002f)
			_warmUpFlash = 0.0f;

		_activeMode = (_envelope > 0.003f) ? _displayMode : OpticsMode::kOff;
		_telemetryMode.store(static_cast<std::uint32_t>(_activeMode), std::memory_order_relaxed);
		_telemetryStrength.store(_envelope, std::memory_order_relaxed);
		_telemetryTriggerSource.store(sourceCode, std::memory_order_relaxed);

		// Strict 0.00 ms / 0 MB overhead when inactive!
		if (_activeMode == OpticsMode::kOff) {
			_telemetryThermalActors.store(0u, std::memory_order_relaxed);
			_telemetryThermalCapsules.store(0u, std::memory_order_relaxed);
			return;
		}

		auto* context = cs::engine::GetImmediateContext();
		auto* sceneTex = cs::engine::GetRenderTargetTexture(RE::BSGraphics::RenderTargetID::kMain);
		auto* sceneSRV = cs::engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kMain);
		if (!context || !sceneTex || !sceneSRV)
			return;

		D3D11_TEXTURE2D_DESC sceneDesc{};
		sceneTex->GetDesc(&sceneDesc);
		const auto renderRes = cs::render::GetRenderResolution().render;
		const UINT activeW = renderRes.width > 0u ? (std::min)(renderRes.width, sceneDesc.Width) : sceneDesc.Width;
		const UINT activeH = renderRes.height > 0u ? (std::min)(renderRes.height, sceneDesc.Height) : sceneDesc.Height;

		if (!EnsureAnalyzeResources(activeW, activeH))
			return;

		// Build live 3D actor/creature/robot thermal capsules ONLY in Thermal / Fusion modes.
		std::uint32_t capsuleCount = 0u;
		std::uint32_t actorCount = 0u;
		if (to::ModeNeedsThermal(_activeMode)) {
			std::array<ThermalCapsule, kMaxThermalCapsules> capsules{};
			BuildThermalCapsules(capsules, capsuleCount, actorCount);
			if (capsuleCount > 0u) {
				_capsuleBuffer->Update(capsules.data(), static_cast<std::size_t>(capsuleCount) * sizeof(ThermalCapsule));
			}
		}
		_telemetryThermalActors.store(actorCount, std::memory_order_relaxed);
		_telemetryThermalCapsules.store(capsuleCount, std::memory_order_relaxed);

		// Gather weather & sun elevation for physically grounded LWIR ambient temperature.
		const auto moment = cs::weather::Current();
		const bool interior = moment.interior;
		float sunElev = 0.0f;
		float daylight = 0.0f;
		if (!interior) {
			const float hour = moment.hour;
			// Smooth daylight factor from solar cycle (0 at night, 1 at midday).
			const float rise = std::clamp((hour - 5.5f) / 2.5f, 0.0f, 1.0f);
			const float set = 1.0f - std::clamp((hour - 18.0f) / 2.5f, 0.0f, 1.0f);
			daylight = rise * set;
			sunElev = daylight;
		}
		const float ambientTemp = interior ? 0.23f : std::lerp(0.17f, 0.26f, daylight);

		auto* post = PostProcessing::GetSingleton();
		ID3D11ShaderResourceView* adaptSRV = (post && post->IsEnabled()) ? post->GetAdaptationSRV() : nullptr;
		ID3D11ShaderResourceView* bloomSRV = (post && post->IsEnabled()) ? post->GetBloomSRV() : nullptr;
		ID3D11ShaderResourceView* canonicalDepthSRV = cs::render::GetCanonicalSceneDepthSRV();
		ID3D11ShaderResourceView* rawDepthSRV = cs::engine::GetDepthStencilDepthSRV(RE::BSGraphics::DepthStencilTargetID::kMain);
		ID3D11ShaderResourceView* normalSRV = cs::engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kGBufferNormal);
		ID3D11ShaderResourceView* materialSRV = cs::engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kGBufferAmbient);
		ID3D11ShaderResourceView* envSRV = cs::engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kGBufferEnvironment);
		ID3D11ShaderResourceView* emissiveSRV = cs::engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kGBufferEmissive);

		const AnalyzeCB cb{
			.activeSize = { activeW, activeH },
			.mode = static_cast<std::uint32_t>(_activeMode),
			.capsuleCount = capsuleCount,
			.nvgGainLinear = std::exp2(std::clamp(_settings.nvgGainEV, 1.0f, 8.0f)),
			.nvgAutoGate = std::clamp(_settings.nvgAutoGate, 0.0f, 1.0f),
			.nvgBloom = std::clamp(_settings.nvgBloom, 0.0f, 2.0f),
			.nvgIrIlluminator = std::clamp(_settings.nvgIrIlluminator, 0.0f, 1.5f),
			.thermalSensitivity = std::clamp(_settings.thermalSensitivity, 0.4f, 2.0f),
			.thermalContrast = std::clamp(_settings.thermalContrast, 0.5f, 2.5f),
			.ambientTemp = ambientTemp,
			.daylightFactor = daylight,
			.hasAdaptation = adaptSRV ? 1u : 0u,
			.hasBloom = bloomSRV ? 1u : 0u,
			.isInterior = interior ? 1u : 0u,
			.sunElevation = sunElev
		};
		_analyzeCB->Update(cb);

		{
			cs::render::annotation::ScopedEvent event("TacticalOptics::Analyze");
			cs::engine::ComputeOMScope omScope(context, 11, 1, 2, 1);
			cs::render::BindSharedData(context, cs::engine::ShaderStage::kCompute);

			ID3D11Buffer* cbs[1]{ _analyzeCB->CB() };
			context->CSSetConstantBuffers(1, 1, cbs);
			ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
			context->CSSetSamplers(0, 1, &sampler);

			ID3D11ShaderResourceView* prepassStencilSRV =
				(_prepassStencilTex && _prepassStencilFrame == frame) ? _prepassStencilTex->srv.get() : nullptr;
			ID3D11ShaderResourceView* srvs[11]{
				sceneSRV,
				canonicalDepthSRV ? canonicalDepthSRV : rawDepthSRV,
				rawDepthSRV,
				normalSRV,
				materialSRV,
				envSRV,
				emissiveSRV,
				adaptSRV,
				bloomSRV,
				_capsuleBuffer->SRV(),
				prepassStencilSRV
			};
			context->CSSetShaderResources(0, 11, srvs);
			ID3D11UnorderedAccessView* uav = _signalTex->uav.get();
			context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			context->CSSetShader(_analyzeCS.get(), nullptr, 0);
			context->Dispatch(Groups(activeW, 8u), Groups(activeH, 8u), 1u);

			ID3D11ShaderResourceView* noSRVs[11]{};
			ID3D11UnorderedAccessView* noUAV = nullptr;
			ID3D11SamplerState* noSampler = nullptr;
			context->CSSetShaderResources(0, 11, noSRVs);
			context->CSSetUnorderedAccessViews(0, 1, &noUAV, nullptr);
			context->CSSetSamplers(0, 1, &noSampler);
		}
		_analyzedFrame = frame;
	}

	void TacticalOptics::OnPostTonemap()
	{
		if (!IsEnabled() || !_shadersReady || !_fullscreenPass.Ready() || _activeMode == OpticsMode::kOff || _envelope <= 0.003f || !_signalTex)
			return;
		const auto fs = cs::render::GetFrameState();
		if (fs.mainOrLoading)
			return;

		auto* context = cs::engine::GetImmediateContext();
		if (!context || !_device)
			return;

		// Capture active RT0 and viewport (identical pattern to UI::Backdrop::TakeScene; 100% Upscaling Custom safe).
		winrt::com_ptr<ID3D11RenderTargetView> targetRTV;
		context->OMGetRenderTargets(1, targetRTV.put(), nullptr);
		UINT numVP = 1u;
		D3D11_VIEWPORT vp{};
		context->RSGetViewports(&numVP, &vp);
		if (!targetRTV || numVP == 0u)
			return;

		winrt::com_ptr<ID3D11Resource> res;
		targetRTV->GetResource(res.put());
		const auto tex = res.try_as<ID3D11Texture2D>();
		if (!tex)
			return;

		D3D11_TEXTURE2D_DESC desc{};
		tex->GetDesc(&desc);
		const UINT outW = (std::min)(static_cast<UINT>(vp.Width), desc.Width);
		const UINT outH = (std::min)(static_cast<UINT>(vp.Height), desc.Height);
		if (desc.SampleDesc.Count != 1u || outW == 0u || outH == 0u)
			return;
		if (!EnsureSceneCopy(_device, outW, outH, desc.Format))
			return;

		cs::render::annotation::ScopedEvent event("TacticalOptics::Composite");
		const D3D11_BOX corner{ 0u, 0u, 0u, outW, outH, 1u };
		context->CopySubresourceRegion(_sceneCopyTex.get(), 0, 0, 0, 0, tex.get(), 0, &corner);

		const CompositeCB cb{
			.mode = static_cast<std::uint32_t>(_activeMode),
			.strength = std::clamp(_envelope, 0.0f, 1.0f),
			.warmUpFlash = _warmUpFlash,
			.timeSec = _clockSec,
			.nvgNoise = std::clamp(_settings.nvgNoise, 0.0f, 1.0f),
			.nvgVignette = std::clamp(_settings.nvgVignette, 0.0f, 1.0f),
			.nvgDistortion = std::clamp(_settings.nvgDistortion, 0.0f, 0.25f),
			.aspectRatio = static_cast<float>(outW) / static_cast<float>((std::max)(outH, 1u)),
			.thermalNoise = std::clamp(_settings.thermalNoise, 0.0f, 1.0f),
			.thermalScanlines = std::clamp(_settings.thermalScanlines, 0.0f, 1.0f),
			.thermalEdgeStrength = std::clamp(_settings.thermalEdgeStrength, 0.0f, 2.0f),
			.isScopeTrigger = _activeFromScope ? 1.0f : 0.0f,
			.invOutputSize = { 1.0f / static_cast<float>(outW), 1.0f / static_cast<float>(outH) },
			.invSignalSize = { 1.0f / static_cast<float>((std::max)(_signalW, 1u)), 1.0f / static_cast<float>((std::max)(_signalH, 1u)) }
		};
		_compositeCB->Update(cb);

		cs::render::FullscreenPass::Scope scope(_fullscreenPass, context, targetRTV.get(), outW, outH);
		if (!scope.IsActive())
			return;

		ID3D11Buffer* cbPtr = _compositeCB->CB();
		context->PSSetConstantBuffers(1, 1, &cbPtr);
		ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
		context->PSSetSamplers(0, 1, &sampler);
		ID3D11ShaderResourceView* srvs[2]{ _sceneCopySRV.get(), _signalTex->srv.get() };
		context->PSSetShaderResources(0, 2, srvs);

		scope.Draw(_compositePS.get());
	}

	void TacticalOptics::DrawSettings()
	{
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		constexpr ui::Collapsible closed{};

		if (const ui::Section section{ "tactical-optics-mode", i18n::Tr("Mode & Vanilla Replacement", "光学模式与原版夜视替换") }; section) {
			field.Choice(&Settings::mode);
			field(&Settings::replaceVanillaNightVision);
			if (_live.Draft().replaceVanillaNightVision) {
				field.Choice(&Settings::vanillaNightVisionMode);
				field.Choice(&Settings::scopeNightVisionMode);
				field(&Settings::customImadTokens);
			}
			field(&Settings::toggleHotkey);
			field(&Settings::cycleModeHotkey);
		}
		if (const ui::Section section{ "tactical-optics-nvg", i18n::Tr("Low-Light Night Vision (Gen 3+)", "微光夜视参数 (三代光电管)"), closed }; section) {
			field(&Settings::nvgGainEV, { .format = "%.1f EV" });
			field(&Settings::nvgAutoGate, { .format = "%.2f" });
			field(&Settings::nvgNoise, { .format = "%.2f" });
			field(&Settings::nvgBloom, { .format = "%.2f" });
			field(&Settings::nvgVignette, { .format = "%.2f" });
			field(&Settings::nvgDistortion, { .format = "%.3f" });
			field(&Settings::nvgIrIlluminator, { .format = "%.2f" });
		}
		if (const ui::Section section{ "tactical-optics-thermal", i18n::Tr("Thermal / IR Imaging (LWIR)", "红外热成像参数 (LWIR)"), closed }; section) {
			field(&Settings::thermalSensitivity, { .format = "%.2f" });
			field(&Settings::thermalContrast, { .format = "%.2f" });
			field(&Settings::thermalNoise, { .format = "%.2f" });
			field(&Settings::thermalScanlines, { .format = "%.2f" });
			field(&Settings::thermalEdgeStrength, { .format = "%.2f" });
			field(&Settings::thermalMaxRangeMeters, { .format = "%.0f m" });
		}
	}

	void TacticalOptics::CollectTelemetry(telemetry::Sink& a_sink) const
	{
		a_sink
			.Field("enabled", IsEnabled())
			.Field("shaders_ready", _shadersReady)
			.Field("active_mode", _telemetryMode.load(std::memory_order_relaxed))
			.Field("active_strength", _telemetryStrength.load(std::memory_order_relaxed))
			.Field("trigger_source", _telemetryTriggerSource.load(std::memory_order_relaxed))
			.Field("imad_intercept_count", _imadInterceptCount.load(std::memory_order_relaxed))
			.Field("thermal_actors", _telemetryThermalActors.load(std::memory_order_relaxed))
			.Field("thermal_capsules", _telemetryThermalCapsules.load(std::memory_order_relaxed));
		cs::render::profiling::CollectPassTimings(a_sink, *this);
	}

	namespace
	{
		struct AutoRegister
		{
			AutoRegister() { FeatureManager::Get().Register(TacticalOptics::GetSingleton()); }
		};
		static AutoRegister _autoRegister;
	}
}
