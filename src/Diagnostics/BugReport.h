#pragma once

#include <d3d11.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace cs::diagnostics
{
	struct BugReportRequest
	{
		std::string category;
		std::string description;
		std::string outputDirectory;  // Empty -> DefaultOutputDirectory()
		bool includeScreenshot{ true };
		bool includeConfigAndLog{ true };
		bool copyPathToClipboard{ true };
	};

	struct BugReportSceneSummary
	{
		bool worldLoaded{ false };
		bool isInterior{ false };
		std::string cellName;
		std::uint32_t cellFormId{ 0 };
		std::string worldName;
		std::uint32_t worldFormId{ 0 };
		float playerX{ 0.0f };
		float playerY{ 0.0f };
		float playerZ{ 0.0f };
		float pitchDeg{ 0.0f };
		float yawDeg{ 0.0f };
		std::string weatherName;
		std::uint32_t weatherFormId{ 0 };
		float gameHour{ 0.0f };
		bool hasGameHour{ false };
	};

	struct BugReportStatus
	{
		bool busy{ false };
		bool succeeded{ false };
		std::string lastFolder;
		std::string lastScreenshot;
		std::string lastError;
		std::string lastTimestamp;
	};

	// One-click in-game bug report bundler:
	//   - Zero overhead when idle (0.000 ms / 0 MiB persistent GPU memory).
	//   - Captures the clean pre-panel backbuffer inside NativeOverlay::OnPresent so the Shift+F2 drawer
	//     never obscures the visual bug, then writes screenshot.png + report.md + report.json +
	//     CommonwealthShaders.toml + CommonwealthShaders.log on a background thread.
	class BugReport
	{
	public:
		static BugReport& Get() noexcept;

		BugReport(const BugReport&) = delete;
		BugReport& operator=(const BugReport&) = delete;

		// Default root folder under Documents\My Games\Fallout4\F4SE\CommonwealthShaders_BugReports
		[[nodiscard]] static std::filesystem::path DefaultOutputDirectory();
		[[nodiscard]] static std::filesystem::path ResolveOutputDirectory(std::string_view a_override);

		// Lightweight live readout for the UI preview strip (safe on render/UI thread).
		[[nodiscard]] static BugReportSceneSummary CaptureLiveSummary() noexcept;

		// Arms a one-shot report; returns false if a report is already pending or saving.
		bool RequestReport(BugReportRequest a_request);

		[[nodiscard]] bool HasPendingRequest() const noexcept
		{
			return _pending.load(std::memory_order_acquire);
		}

		// Invoked from NativeOverlay::OnPresent right BEFORE ImGui draws the panel so the screenshot
		// is 100% unobstructed by the UI drawer. When an external upscaler (e.g. Upscaling.dll) leaves
		// the backbuffer with premultiplied HUD only, a_sceneFallback supplies this frame's tonemapped
		// world scene to composite underneath.
		void CaptureOnPresent(
			ID3D11Device* a_device,
			ID3D11DeviceContext* a_context,
			ID3D11Texture2D* a_backBuffer,
			std::uint32_t a_bbWidth,
			std::uint32_t a_bbHeight,
			ID3D11Texture2D* a_sceneFallback,
			DXGI_FORMAT a_sceneFormat,
			float a_fps,
			float a_frameMs,
			float a_vramUsedGB,
			float a_vramBudgetGB) noexcept;

		// Joins any in-flight background worker cleanly during plugin/overlay teardown.
		void Shutdown() noexcept;

		[[nodiscard]] BugReportStatus GetStatus() const;

		// Helpers for UI action buttons.
		static bool OpenDirectoryInExplorer(const std::filesystem::path& a_dir) noexcept;
		static bool CopyUtf8ToClipboard(std::string_view a_text) noexcept;

	private:
		BugReport() = default;
		~BugReport();

		mutable std::mutex _mutex;
		std::mutex _workerMutex;
		std::jthread _worker;
		std::atomic_bool _pending{ false };
		std::atomic_bool _saving{ false };
		std::optional<BugReportRequest> _pendingRequest;
		BugReportStatus _status{};
	};
}
