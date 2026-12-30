// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <dxgi1_4.h>
#include <wrl/client.h>

namespace cs::features::scene_engine
{
	// Dynamic DXGI VRAM budget coordinator for Fallout 4's native BSTextureStreamer.
	//
	// Vanilla initializes `maxTextureUpgradeMemoryBytes` once at startup to
	// `DedicatedVideoMemory - 640 MiB` without tracking live DXGI Budget or non-texture
	// GPU allocations (Commonwealth Shaders, DXR BLAS/TLAS, DLSS/DLSS-G, desktop apps).
	// This governor polls IDXGIAdapter3::QueryVideoMemoryInfo and strictly converges the
	// vanilla upgrade cap downward so Fallout 4 stays below DXGI Budget without blurring
	// near-field textures, while cooperating strictly downward with external upscalers.
	class VanillaVramGovernor
	{
	public:
		struct Stats
		{
			bool supported = false;
			bool active = false;
			bool farDegradeTightened = false;
			double dxgiUsageMiB = 0.0;
			double dxgiBudgetMiB = 0.0;
			double vanillaTexUsedMiB = 0.0;
			double vanillaTexCapMiB = 0.0;
			double vanillaTexCeilingMiB = 0.0;
			double otherProcessMiB = 0.0;
			float farDegradeScale = 1.0f;
			std::uint32_t capAdjustments = 0u;
		};

		void Initialize(IDXGIAdapter* a_adapter) noexcept;
		void Update(bool a_enabled) noexcept;
		void Restore() noexcept;

		[[nodiscard]] Stats GetStats() const noexcept;

	private:
		bool ResolveAddresses() noexcept;
		void CaptureInitialState() noexcept;
		void RestoreLocked() noexcept;

		Microsoft::WRL::ComPtr<IDXGIAdapter3> _adapter3;
		std::uint64_t _dedicatedBytes = 0u;

		std::size_t* _maxTexMemPtr = nullptr;
		std::size_t* _curTexMemPtr = nullptr;
		float* _levelDistancesPtr = nullptr;  // [0..1] degrade, [2..3] upgrade

		bool _resolved = false;
		bool _initialCaptured = false;
		bool _farTightened = false;
		std::size_t _externalCapCeiling = 0u;
		std::size_t _lastWrittenCap = 0u;
		float _origDegradeFar = 0.0f;
		float _origUpgradeFar = 0.0f;
		float _origDegradeNear = 0.0f;
		double _smoothedOtherBytes = 0.0;
		bool _hasSmoothedOther = false;
		std::uint32_t _capAdjustments = 0u;

		std::chrono::steady_clock::time_point _lastPollTime{};

		// Lock-free telemetry snapshot updated on the render thread.
		std::atomic_bool _tSupported{ false };
		std::atomic_bool _tActive{ false };
		std::atomic_bool _tFarTightened{ false };
		std::atomic<double> _tDxgiUsageMiB{ 0.0 };
		std::atomic<double> _tDxgiBudgetMiB{ 0.0 };
		std::atomic<double> _tVanillaUsedMiB{ 0.0 };
		std::atomic<double> _tVanillaCapMiB{ 0.0 };
		std::atomic<double> _tVanillaCeilingMiB{ 0.0 };
		std::atomic<double> _tOtherMiB{ 0.0 };
		std::atomic<float> _tFarScale{ 1.0f };
		std::atomic<std::uint32_t> _tCapAdjustments{ 0u };
	};
}  // namespace cs::features::scene_engine
