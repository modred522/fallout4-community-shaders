// SPDX-License-Identifier: GPL-3.0-only
#include "VanillaVramGovernor.h"

#include "Log.h"
#include "Render/Engine.h"

#include <REL/Relocation.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace cs::features::scene_engine
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.sceneengine.vram");

		constexpr double kBytesPerMiB = 1024.0 * 1024.0;
		constexpr std::uint64_t kMiB = 1024ull * 1024ull;

		// Verified across all 12 Address Library databases:
		// OG 1.10.130-163 (f4_decomp byte-matched: 0x3850D10 / 0x6542B18 / 0x5AC65A8 / 0x1D35F40)
		// NG 1.10.980-984 & AE 1.11.137-240 (1.11.240 disassembly: 0x2F4E780 / 0x3D87DB8 / 0x32FF848 / 0x183DB20)
		inline constexpr REL::VariantID kIdMaxTextureUpgradeMemoryBytes{ 610992, 2666768 };
		inline constexpr REL::VariantID kIdCurrentTextureMemoryBytes{ 495855, 2704734 };
		inline constexpr REL::VariantID kIdLevelDistancesDegrade{ 306844, 2698341 };
		inline constexpr REL::VariantID kIdLoadUpgradeTextureDataFromStream{ 23557, 2277276 };

		constexpr std::chrono::milliseconds kPollInterval{ 500 };
		constexpr std::uint64_t kMinFloorBytes = 1024ull * kMiB;  // Never starve vanilla textures below 1 GiB.
		constexpr std::uint64_t kMinSafetyMarginBytes = 640ull * kMiB;
		constexpr std::uint64_t kMaxSafetyMarginBytes = 1152ull * kMiB;
		constexpr double kSafetyMarginFraction = 0.08;
		constexpr std::uint64_t kWriteHysteresisBytes = 64ull * kMiB;

		// Far-ring-only degrade assist thresholds (fLevelDistancesDegrade[0] / Upgrade[0] are NEVER modified!).
		constexpr double kFarTightenEnterRatio = 0.88;
		constexpr double kFarTightenExitRatio = 0.82;
		constexpr float kFarTightenScale = 0.72f;
		constexpr float kFarDegradeMinUnits = 2200.0f;     // >= ~31.4 m minimum radius for mip-2 degrade.
		constexpr float kFarNearSeparationUnits = 600.0f;  // Keep at least ~8.6 m separation past near ring.

		[[nodiscard]] bool VerifyLoadUpgradeInstructionTargets(
			std::uintptr_t a_fnAddr,
			std::uintptr_t a_expectedMax,
			std::uintptr_t a_expectedCur) noexcept
		{
			if (!a_fnAddr)
				return false;
			const auto* code = reinterpret_cast<const std::uint8_t*>(a_fnAddr);
			// Pattern in BSGraphics::Renderer::LoadUpgradeTextureDataFromStream:
			//   48 8B 05 <disp32>  (mov rax, [rip + maxTexMem])
			//   48 39 05 <disp32>  (cmp [rip + curTexMem], rax)
			bool matchedMax = false;
			bool matchedCur = false;
			for (std::size_t i = 0; i + 7u <= 128u; ++i) {
				if (code[i] == 0x48u && (code[i + 1] == 0x8Bu || code[i + 1] == 0x39u || code[i + 1] == 0x3Bu) &&
					(code[i + 2] & 0xC7u) == 0x05u) {
					std::int32_t disp = 0;
					std::memcpy(&disp, code + i + 3u, sizeof(disp));
					const std::uintptr_t target = a_fnAddr + i + 7u + static_cast<std::intptr_t>(disp);
					if (target == a_expectedMax)
						matchedMax = true;
					if (target == a_expectedCur)
						matchedCur = true;
				}
			}
			return matchedMax && matchedCur;
		}
	}  // namespace

	bool VanillaVramGovernor::ResolveAddresses() noexcept
	{
		try {
			const auto maxAddr = REL::Relocation<std::uintptr_t>{ kIdMaxTextureUpgradeMemoryBytes }.address();
			const auto curAddr = REL::Relocation<std::uintptr_t>{ kIdCurrentTextureMemoryBytes }.address();
			if (!maxAddr || !curAddr)
				return false;

			// Cross-verify against LoadUpgradeTextureDataFromStream instructions when available.
			const auto fnAddr = REL::Relocation<std::uintptr_t>{ kIdLoadUpgradeTextureDataFromStream }.address();
			const bool instrVerified = VerifyLoadUpgradeInstructionTargets(fnAddr, maxAddr, curAddr);
			if (!instrVerified) {
				L->warn(
					"VanillaVramGovernor: instruction cross-check did not match LoadUpgradeTextureDataFromStream "
					"(fn=0x{:X}, max=0x{:X}, cur=0x{:X}); refusing to mutate vanilla texture budget.",
					fnAddr,
					maxAddr,
					curAddr);
				return false;
			}

			_maxTexMemPtr = reinterpret_cast<std::size_t*>(maxAddr);
			_curTexMemPtr = reinterpret_cast<std::size_t*>(curAddr);

			try {
				const auto distAddr = REL::Relocation<std::uintptr_t>{ kIdLevelDistancesDegrade }.address();
				if (distAddr) {
					_levelDistancesPtr = reinterpret_cast<float*>(distAddr);
				}
			} catch (...) {
				_levelDistancesPtr = nullptr;
			}

			return true;
		} catch (const std::exception& e) {
			L->warn("VanillaVramGovernor: Address Library resolution failed ({}); staying inactive.", e.what());
			return false;
		} catch (...) {
			L->warn("VanillaVramGovernor: Address Library resolution failed; staying inactive.");
			return false;
		}
	}

	void VanillaVramGovernor::Initialize(IDXGIAdapter* a_adapter) noexcept
	{
		_adapter3.Reset();
		_dedicatedBytes = 0u;
		_resolved = false;
		_initialCaptured = false;
		_farTightened = false;
		_externalCapCeiling = 0u;
		_lastWrittenCap = 0u;
		_hasSmoothedOther = false;
		_capAdjustments = 0u;
		_lastPollTime = {};

		if (!a_adapter) {
			_tSupported.store(false, std::memory_order_release);
			return;
		}

		DXGI_ADAPTER_DESC desc{};
		if (SUCCEEDED(a_adapter->GetDesc(&desc))) {
			_dedicatedBytes = static_cast<std::uint64_t>(desc.DedicatedVideoMemory);
		}
		if (FAILED(a_adapter->QueryInterface(IID_PPV_ARGS(&_adapter3))) || !_adapter3 || _dedicatedBytes < kMinFloorBytes) {
			L->info("VanillaVramGovernor: IDXGIAdapter3 unavailable or dedicated VRAM < 1 GiB; disabled.");
			_tSupported.store(false, std::memory_order_release);
			return;
		}

		if (!ResolveAddresses()) {
			_tSupported.store(false, std::memory_order_release);
			return;
		}

		// Note: BSGraphics::Renderer::CreateDevice sets maxTextureUpgradeMemoryBytes AFTER
		// D3D11CreateDeviceAndSwapChain returns (and external upscalers adjust it even later).
		// Runtime value sanity checks therefore run in CaptureInitialState() on frame >= 30.
		_resolved = true;
		_tSupported.store(true, std::memory_order_release);
		L->info(
			"VanillaVramGovernor ready (verified via LoadUpgradeTextureDataFromStream; dedicated={:.0f} MiB, farDist={}).",
			static_cast<double>(_dedicatedBytes) / kBytesPerMiB,
			_levelDistancesPtr != nullptr ? "bound" : "unavailable");
	}

	void VanillaVramGovernor::CaptureInitialState() noexcept
	{
		if (_initialCaptured || !_resolved || !_maxTexMemPtr || !_curTexMemPtr)
			return;

		const std::size_t curMax = *_maxTexMemPtr;
		const std::size_t curUsed = *_curTexMemPtr;
		if (curMax < 512ull * kMiB || curMax > _dedicatedBytes + 512ull * kMiB || curUsed > _dedicatedBytes * 2ull) {
			L->warn(
				"VanillaVramGovernor: runtime sanity check failed (max={:.1f} MiB, cur={:.1f} MiB, dedicated={:.1f} MiB); staying read-only.",
				static_cast<double>(curMax) / kBytesPerMiB,
				static_cast<double>(curUsed) / kBytesPerMiB,
				static_cast<double>(_dedicatedBytes) / kBytesPerMiB);
			_resolved = false;
			_maxTexMemPtr = nullptr;
			_curTexMemPtr = nullptr;
			_levelDistancesPtr = nullptr;
			_tSupported.store(false, std::memory_order_release);
			return;
		}

		_externalCapCeiling = curMax;
		_lastWrittenCap = curMax;

		if (_levelDistancesPtr) {
			const float d0 = _levelDistancesPtr[0];
			const float d1 = _levelDistancesPtr[1];
			const float u1 = _levelDistancesPtr[3];
			if (std::isfinite(d0) && std::isfinite(d1) && std::isfinite(u1) &&
				d0 >= 200.0f && d0 <= 25000.0f && d1 > d0 && d1 <= 40000.0f && u1 >= 200.0f && u1 <= 40000.0f) {
				_origDegradeNear = d0;
				_origDegradeFar = d1;
				_origUpgradeFar = u1;
			} else {
				// Unexpected distance table values -> leave distances untouched forever.
				_levelDistancesPtr = nullptr;
			}
		}

		_initialCaptured = true;
		L->info(
			"VanillaVramGovernor captured baseline ceiling={:.0f} MiB (far degrade={:.0f} u, far upgrade={:.0f} u).",
			static_cast<double>(_externalCapCeiling) / kBytesPerMiB,
			_origDegradeFar,
			_origUpgradeFar);
	}

	void VanillaVramGovernor::RestoreLocked() noexcept
	{
		if (_resolved && _initialCaptured && _maxTexMemPtr && _externalCapCeiling >= 512ull * kMiB) {
			if (*_maxTexMemPtr == _lastWrittenCap && _lastWrittenCap != _externalCapCeiling) {
				*_maxTexMemPtr = _externalCapCeiling;
			}
			_lastWrittenCap = *_maxTexMemPtr;
		}
		if (_farTightened && _levelDistancesPtr && _origDegradeFar > 0.0f) {
			_levelDistancesPtr[1] = _origDegradeFar;
			_levelDistancesPtr[3] = _origUpgradeFar;
			_farTightened = false;
		}
		_tActive.store(false, std::memory_order_relaxed);
		_tFarTightened.store(false, std::memory_order_relaxed);
		_tFarScale.store(1.0f, std::memory_order_relaxed);
	}

	void VanillaVramGovernor::Restore() noexcept
	{
		RestoreLocked();
	}

	void VanillaVramGovernor::Update(bool a_enabled) noexcept
	{
		if (!_resolved || !_adapter3 || !_maxTexMemPtr || !_curTexMemPtr) {
			_tActive.store(false, std::memory_order_relaxed);
			return;
		}

		if (!a_enabled) {
			if (_tActive.load(std::memory_order_relaxed)) {
				RestoreLocked();
			}
			return;
		}

		const auto now = std::chrono::steady_clock::now();
		if (_lastPollTime.time_since_epoch().count() != 0 && (now - _lastPollTime) < kPollInterval) {
			return;
		}
		_lastPollTime = now;

		// Wait until after early startup frames so Main::InitTextureUpdate and external upscalers
		// (e.g. Upscaling Custom's VRAM reservation) have already applied their initial cap.
		if (!_initialCaptured) {
			if (cs::engine::GetFrameCount() < 30u) {
				return;
			}
			CaptureInitialState();
			if (!_initialCaptured) {
				return;
			}
		}

		DXGI_QUERY_VIDEO_MEMORY_INFO memInfo{};
		if (FAILED(_adapter3->QueryVideoMemoryInfo(0u, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memInfo)) ||
			memInfo.Budget < kMinFloorBytes) {
			return;
		}

		const std::size_t liveCap = *_maxTexMemPtr;
		const std::size_t curTex = *_curTexMemPtr;

		// Cooperate strictly downward with external mods (e.g. Upscaling Custom reserving DLSS/FG VRAM).
		if (liveCap != _lastWrittenCap && liveCap >= 512ull * kMiB && liveCap <= _dedicatedBytes + 512ull * kMiB) {
			if (liveCap < _lastWrittenCap) {
				// External mod lowered the cap (e.g., DLSS-G enabled); absorb its downward reduction.
				const std::size_t delta = _lastWrittenCap - liveCap;
				_externalCapCeiling = (_externalCapCeiling > delta + kMinFloorBytes) ? (_externalCapCeiling - delta) : kMinFloorBytes;
			} else {
				// External mod restored or raised its own cap; track up to sane dedicated ceiling.
				_externalCapCeiling = (std::min)(liveCap, static_cast<std::size_t>(_dedicatedBytes));
			}
			_lastWrittenCap = liveCap;
			L->info(
				"VanillaVramGovernor synced external cap change -> ceiling={:.0f} MiB (observed={:.0f} MiB).",
				static_cast<double>(_externalCapCeiling) / kBytesPerMiB,
				static_cast<double>(liveCap) / kBytesPerMiB);
		}

		const double usageBytes = static_cast<double>(memInfo.CurrentUsage);
		const double budgetBytes = static_cast<double>(memInfo.Budget);
		const double rawOtherBytes = (memInfo.CurrentUsage > curTex) ? static_cast<double>(memInfo.CurrentUsage - curTex) : 0.0;

		if (!_hasSmoothedOther) {
			_smoothedOtherBytes = rawOtherBytes;
			_hasSmoothedOther = true;
		} else if (rawOtherBytes > _smoothedOtherBytes) {
			// Respond immediately to sudden non-texture spikes (DXR toggle, DLSS-G, scene load).
			_smoothedOtherBytes = rawOtherBytes;
		} else {
			// Decay smoothly when non-texture allocations shrink to avoid thrashing the streamer.
			_smoothedOtherBytes = _smoothedOtherBytes * 0.75 + rawOtherBytes * 0.25;
		}

		const double safetyMarginBytes = std::clamp(
			budgetBytes * kSafetyMarginFraction,
			static_cast<double>(kMinSafetyMarginBytes),
			static_cast<double>(kMaxSafetyMarginBytes));

		const double rawTarget = budgetBytes - _smoothedOtherBytes - safetyMarginBytes;
		const std::size_t minFloor = (std::min)(static_cast<std::size_t>(kMinFloorBytes), _externalCapCeiling);
		std::size_t targetCap = minFloor;
		if (rawTarget > static_cast<double>(minFloor)) {
			targetCap = static_cast<std::size_t>(rawTarget);
		}
		// Never exceed external/vanilla cap ceiling.
		targetCap = (std::min)(targetCap, _externalCapCeiling);

		const std::size_t diff = (targetCap > liveCap) ? (targetCap - liveCap) : (liveCap - targetCap);
		if (diff >= kWriteHysteresisBytes) {
			*_maxTexMemPtr = targetCap;
			_lastWrittenCap = targetCap;
			++_capAdjustments;
			if (_capAdjustments <= 3u || (_capAdjustments % 20u) == 0u) {
				L->info(
					"VanillaVramGovernor: cap {:.0f} -> {:.0f} MiB (DXGI {:.0f}/{:.0f} MiB, vanillaTex={:.0f} MiB, other={:.0f} MiB, ceiling={:.0f} MiB).",
					static_cast<double>(liveCap) / kBytesPerMiB,
					static_cast<double>(targetCap) / kBytesPerMiB,
					usageBytes / kBytesPerMiB,
					budgetBytes / kBytesPerMiB,
					static_cast<double>(curTex) / kBytesPerMiB,
					_smoothedOtherBytes / kBytesPerMiB,
					static_cast<double>(_externalCapCeiling) / kBytesPerMiB);
			}
		}

		// Gentle far-ring-only degrade assist under genuine high VRAM pressure (NEVER modifies near ring [0]/[2]).
		const double ratio = usageBytes / budgetBytes;
		if (_levelDistancesPtr && _origDegradeFar > 0.0f) {
			if (!_farTightened && ratio >= kFarTightenEnterRatio) {
				const float minFarDegrade = (std::max)(kFarDegradeMinUnits, _origDegradeNear + kFarNearSeparationUnits);
				const float newFarDegrade = (std::max)(minFarDegrade, _origDegradeFar * kFarTightenScale);
				const float newFarUpgrade = (std::max)(minFarDegrade * 0.85f, _origUpgradeFar * kFarTightenScale);
				if (newFarDegrade < _origDegradeFar - 10.0f) {
					_levelDistancesPtr[1] = newFarDegrade;
					_levelDistancesPtr[3] = newFarUpgrade;
					_farTightened = true;
					L->info(
						"VanillaVramGovernor: VRAM pressure {:.1f}% -> tightened far mip-2 ring ({:.0f} -> {:.0f} u; near ring {:.0f} u untouched).",
						ratio * 100.0,
						_origDegradeFar,
						newFarDegrade,
						_origDegradeNear);
				}
			} else if (_farTightened && ratio <= kFarTightenExitRatio) {
				_levelDistancesPtr[1] = _origDegradeFar;
				_levelDistancesPtr[3] = _origUpgradeFar;
				_farTightened = false;
				L->info(
					"VanillaVramGovernor: VRAM pressure eased ({:.1f}%) -> restored far mip-2 ring ({:.0f} u).",
					ratio * 100.0,
					_origDegradeFar);
			}
		}

		_tActive.store(true, std::memory_order_relaxed);
		_tFarTightened.store(_farTightened, std::memory_order_relaxed);
		_tDxgiUsageMiB.store(usageBytes / kBytesPerMiB, std::memory_order_relaxed);
		_tDxgiBudgetMiB.store(budgetBytes / kBytesPerMiB, std::memory_order_relaxed);
		_tVanillaUsedMiB.store(static_cast<double>(curTex) / kBytesPerMiB, std::memory_order_relaxed);
		_tVanillaCapMiB.store(static_cast<double>(*_maxTexMemPtr) / kBytesPerMiB, std::memory_order_relaxed);
		_tVanillaCeilingMiB.store(static_cast<double>(_externalCapCeiling) / kBytesPerMiB, std::memory_order_relaxed);
		_tOtherMiB.store(_smoothedOtherBytes / kBytesPerMiB, std::memory_order_relaxed);
		_tFarScale.store(_farTightened ? kFarTightenScale : 1.0f, std::memory_order_relaxed);
		_tCapAdjustments.store(_capAdjustments, std::memory_order_relaxed);
	}

	VanillaVramGovernor::Stats VanillaVramGovernor::GetStats() const noexcept
	{
		return Stats{
			.supported = _tSupported.load(std::memory_order_acquire),
			.active = _tActive.load(std::memory_order_relaxed),
			.farDegradeTightened = _tFarTightened.load(std::memory_order_relaxed),
			.dxgiUsageMiB = _tDxgiUsageMiB.load(std::memory_order_relaxed),
			.dxgiBudgetMiB = _tDxgiBudgetMiB.load(std::memory_order_relaxed),
			.vanillaTexUsedMiB = _tVanillaUsedMiB.load(std::memory_order_relaxed),
			.vanillaTexCapMiB = _tVanillaCapMiB.load(std::memory_order_relaxed),
			.vanillaTexCeilingMiB = _tVanillaCeilingMiB.load(std::memory_order_relaxed),
			.otherProcessMiB = _tOtherMiB.load(std::memory_order_relaxed),
			.farDegradeScale = _tFarScale.load(std::memory_order_relaxed),
			.capAdjustments = _tCapAdjustments.load(std::memory_order_relaxed)
		};
	}
}  // namespace cs::features::scene_engine
