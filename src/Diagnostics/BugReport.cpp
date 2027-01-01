#include "Diagnostics/BugReport.h"

#include "BuildIdentity.h"
#include "Feature.h"
#include "Log.h"
#include "Menu/I18n.h"
#include "Render/D3D12/D3D12Backend.h"
#include "Render/FrameBuffer.h"
#include "Render/FrameProfiler.h"
#include "Render/SharedData.h"
#include "Settings/FeatureConfig.h"
#include "Telemetry/Telemetry.h"
#include "UI/NativeOverlay.h"
#include "Utils/F4SEUserDirectory.h"
#include "Utils/PathUtf8.h"
#include "World/EditorIDs.h"
#include "World/GameTime.h"
#include "World/Sky.h"
#include "World/Weather.h"
#include "World/Weather/Core.h"
#include "World/WeatherControl.h"

#include <DirectXTex.h>
#include <RE/P/PlayerCamera.h>
#include <RE/P/PlayerCharacter.h>
#include <RE/S/Sky.h>
#include <RE/T/TES.h>
#include <RE/T/TESObjectCELL.h>
#include <RE/T/TESWeather.h>
#include <RE/T/TESWorldSpace.h>
#include <dxgi1_4.h>
#include <objbase.h>
#include <shellapi.h>
#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <fstream>
#include <memory>
#include <sstream>
#include <thread>
#include <vector>

namespace cs::diagnostics
{
	namespace
	{
		auto* L = cs::log::Get("cs.diagnostics.bugreport");

		constexpr double kRadToDeg = 180.0 / 3.14159265358979323846;
		constexpr std::uint64_t kMaxCopiedLogBytes = 2ull * 1024ull * 1024ull;

		[[nodiscard]] std::wstring Utf8ToWide(std::string_view a_utf8)
		{
			if (a_utf8.empty())
				return {};
			const int needed = MultiByteToWideChar(
				CP_UTF8, 0, a_utf8.data(), static_cast<int>(a_utf8.size()), nullptr, 0);
			if (needed <= 0)
				return {};
			std::wstring wide(static_cast<std::size_t>(needed), L'\0');
			MultiByteToWideChar(
				CP_UTF8, 0, a_utf8.data(), static_cast<int>(a_utf8.size()), wide.data(), needed);
			return wide;
		}

		[[nodiscard]] std::filesystem::path Utf8ToPath(std::string_view a_utf8)
		{
			return std::filesystem::path(Utf8ToWide(a_utf8));
		}

		[[nodiscard]] std::string FormatWin32ErrorUtf8(DWORD a_errorCode)
		{
			wchar_t* msgBuf = nullptr;
			const DWORD len = FormatMessageW(
				FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
				nullptr,
				a_errorCode,
				0,
				reinterpret_cast<LPWSTR>(&msgBuf),
				0,
				nullptr);
			std::string result;
			if (len > 0 && msgBuf) {
				const int needed = WideCharToMultiByte(CP_UTF8, 0, msgBuf, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
				if (needed > 0) {
					result.resize(static_cast<std::size_t>(needed));
					WideCharToMultiByte(CP_UTF8, 0, msgBuf, static_cast<int>(len), result.data(), needed, nullptr, nullptr);
				}
				LocalFree(msgBuf);
			}
			while (!result.empty() && (result.back() == '\r' || result.back() == '\n' || result.back() == ' '))
				result.pop_back();
			if (result.empty())
				return std::format("Win32 error {}", a_errorCode);
			return result;
		}

		[[nodiscard]] std::string RedactUserProfilePaths(std::string_view a_text)
		{
			static const std::pair<std::string, std::string> kProfilePrefixes = [] {
				wchar_t envBuf[4096]{};
				const DWORD got = GetEnvironmentVariableW(L"USERPROFILE", envBuf, static_cast<DWORD>(std::size(envBuf)));
				if (got == 0 || got >= std::size(envBuf))
					return std::pair<std::string, std::string>{};
				std::string back = util::PathToUtf8(std::filesystem::path(std::wstring_view(envBuf, got)));
				while (back.size() > 3 && (back.back() == '\\' || back.back() == '/'))
					back.pop_back();
				std::string fwd = back;
				std::replace(fwd.begin(), fwd.end(), '\\', '/');
				return std::pair{ std::move(back), std::move(fwd) };
			}();

			if (a_text.empty() || kProfilePrefixes.first.empty())
				return std::string(a_text);

			auto replaceAllCaseInsensitive = [](std::string& a_str, std::string_view a_needle, std::string_view a_repl) {
				if (a_needle.empty() || a_str.size() < a_needle.size())
					return;
				auto lowerAscii = [](char c) noexcept -> char {
					return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
				};
				std::string out;
				out.reserve(a_str.size());
				std::size_t i = 0;
				while (i < a_str.size()) {
					bool match = false;
					if (i + a_needle.size() <= a_str.size()) {
						match = true;
						for (std::size_t j = 0; j < a_needle.size(); ++j) {
							if (lowerAscii(a_str[i + j]) != lowerAscii(a_needle[j])) {
								match = false;
								break;
							}
						}
					}
					if (match) {
						out.append(a_repl);
						i += a_needle.size();
					} else {
						out.push_back(a_str[i++]);
					}
				}
				a_str = std::move(out);
			};

			std::string redacted(a_text);
			replaceAllCaseInsensitive(redacted, kProfilePrefixes.first, "<USERPROFILE>");
			if (kProfilePrefixes.second != kProfilePrefixes.first)
				replaceAllCaseInsensitive(redacted, kProfilePrefixes.second, "<USERPROFILE>");
			return redacted;
		}

		[[nodiscard]] bool WriteTextFileChecked(const std::filesystem::path& a_path, std::string_view a_content) noexcept
		{
			try {
				std::ofstream out(a_path, std::ios::binary | std::ios::trunc);
				if (!out.is_open())
					return false;
				out.write(a_content.data(), static_cast<std::streamsize>(a_content.size()));
				out.flush();
				out.close();
				return !out.fail();
			} catch (...) {
				return false;
			}
		}

		[[nodiscard]] std::string TrimUtf8(std::string_view a_in)
		{
			std::size_t start = 0;
			while (start < a_in.size() && (a_in[start] == ' ' || a_in[start] == '\t' || a_in[start] == '\r' || a_in[start] == '\n'))
				++start;
			std::size_t end = a_in.size();
			while (end > start && (a_in[end - 1] == ' ' || a_in[end - 1] == '\t' || a_in[end - 1] == '\r' || a_in[end - 1] == '\n'))
				--end;
			return std::string(a_in.substr(start, end - start));
		}

		[[nodiscard]] std::filesystem::path GameRootDirectory()
		{
			wchar_t buffer[MAX_PATH]{};
			const DWORD length = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
			if (length > 0 && length < MAX_PATH)
				return std::filesystem::path(buffer).parent_path();
			std::error_code ec;
			return std::filesystem::current_path(ec);
		}

		[[nodiscard]] std::string CurrentRuntimeTag() noexcept
		{
			if (REX::FModule::IsRuntimeOG())
				return "OG";
			if (REX::FModule::IsRuntimeNG())
				return "NG";
			return "AE";
		}

		[[nodiscard]] std::string FormatClock(float a_hour)
		{
			const float wrapped = std::fmod(std::fmod(a_hour, 24.0f) + 24.0f, 24.0f);
			const int totalMin = static_cast<int>(std::lround(wrapped * 60.0f)) % (24 * 60);
			return std::format("{:02d}:{:02d}", totalMin / 60, totalMin % 60);
		}

		[[nodiscard]] std::string FormEditorIdOrHex(const RE::TESForm* a_form)
		{
			if (!a_form)
				return {};
			const auto edid = engine::GetEditorID(a_form);
			if (!edid.empty())
				return std::string(edid);
			return std::format("0x{:08X}", a_form->GetFormID());
		}

		[[nodiscard]] std::string QueryGpuDescription(ID3D11Device* a_device, std::uint32_t& a_vendorId, std::uint32_t& a_deviceId)
		{
			const auto caps = render::D3D12Backend::Get().Capabilities();
			if (!caps.adapterName.empty()) {
				a_vendorId = caps.vendorId;
				a_deviceId = caps.deviceId;
				return caps.adapterName;
			}
			if (!a_device)
				return "Unknown GPU";
			winrt::com_ptr<IDXGIDevice> dxgiDev;
			winrt::com_ptr<IDXGIAdapter> adapter;
			DXGI_ADAPTER_DESC desc{};
			if (SUCCEEDED(a_device->QueryInterface(IID_PPV_ARGS(dxgiDev.put()))) &&
				SUCCEEDED(dxgiDev->GetAdapter(adapter.put())) &&
				SUCCEEDED(adapter->GetDesc(&desc))) {
				a_vendorId = desc.VendorId;
				a_deviceId = desc.DeviceId;
				const int len = WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, nullptr, 0, nullptr, nullptr);
				if (len > 1) {
					std::string utf8(static_cast<std::size_t>(len - 1), '\0');
					WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, utf8.data(), len, nullptr, nullptr);
					return utf8;
				}
			}
			return "Unknown GPU";
		}

		[[nodiscard]] DXGI_FORMAT NormalizeCaptureFormat(DXGI_FORMAT a_format) noexcept
		{
			switch (a_format) {
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_R8G8B8A8_TYPELESS:
				return DXGI_FORMAT_R8G8B8A8_UNORM;
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8A8_TYPELESS:
				return DXGI_FORMAT_B8G8R8A8_UNORM;
			case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8X8_TYPELESS:
				return DXGI_FORMAT_B8G8R8X8_UNORM;
			case DXGI_FORMAT_R10G10B10A2_TYPELESS:
				return DXGI_FORMAT_R10G10B10A2_UNORM;
			case DXGI_FORMAT_R16G16B16A16_TYPELESS:
				return DXGI_FORMAT_R16G16B16A16_FLOAT;
			default:
				return a_format;
			}
		}

		[[nodiscard]] bool ReadTextureToScratchImage(
			ID3D11Device* a_device,
			ID3D11DeviceContext* a_context,
			ID3D11Texture2D* a_texture,
			DXGI_FORMAT a_formatOverride,
			DirectX::ScratchImage& a_outImage) noexcept
		{
			if (!a_device || !a_context || !a_texture)
				return false;

			D3D11_TEXTURE2D_DESC srcDesc{};
			a_texture->GetDesc(&srcDesc);
			if (srcDesc.Width == 0 || srcDesc.Height == 0)
				return false;

			const DXGI_FORMAT imageFormat = NormalizeCaptureFormat(
				a_formatOverride != DXGI_FORMAT_UNKNOWN ? a_formatOverride : srcDesc.Format);
			if (DirectX::IsTypeless(imageFormat) || DirectX::IsCompressed(imageFormat))
				return false;

			D3D11_TEXTURE2D_DESC stgDesc{};
			stgDesc.Width = srcDesc.Width;
			stgDesc.Height = srcDesc.Height;
			stgDesc.MipLevels = 1;
			stgDesc.ArraySize = 1;
			stgDesc.Format = srcDesc.Format;
			stgDesc.SampleDesc.Count = 1;
			stgDesc.SampleDesc.Quality = 0;
			stgDesc.Usage = D3D11_USAGE_STAGING;
			stgDesc.BindFlags = 0;
			stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			stgDesc.MiscFlags = 0;

			winrt::com_ptr<ID3D11Texture2D> staging;
			if (FAILED(a_device->CreateTexture2D(&stgDesc, nullptr, staging.put())) || !staging)
				return false;

			if (srcDesc.SampleDesc.Count > 1) {
				D3D11_TEXTURE2D_DESC resolvedDesc = stgDesc;
				resolvedDesc.Usage = D3D11_USAGE_DEFAULT;
				resolvedDesc.CPUAccessFlags = 0;
				winrt::com_ptr<ID3D11Texture2D> resolved;
				if (FAILED(a_device->CreateTexture2D(&resolvedDesc, nullptr, resolved.put())) || !resolved)
					return false;
				a_context->ResolveSubresource(resolved.get(), 0, a_texture, 0, imageFormat);
				a_context->CopyResource(staging.get(), resolved.get());
			} else {
				a_context->CopyResource(staging.get(), a_texture);
			}

			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(a_context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped)))
				return false;

			bool ok = false;
			if (mapped.pData && mapped.RowPitch > 0 &&
				SUCCEEDED(a_outImage.Initialize2D(imageFormat, srcDesc.Width, srcDesc.Height, 1, 1))) {
				if (const auto* dst = a_outImage.GetImage(0, 0, 0)) {
					const std::size_t rowBytes = (std::min)(dst->rowPitch, static_cast<std::size_t>(mapped.RowPitch));
					const std::size_t mappedRows = mapped.DepthPitch != 0 ? (mapped.DepthPitch / mapped.RowPitch) : dst->height;
					const std::size_t rows = (std::min)(dst->height, mappedRows);
					std::memset(a_outImage.GetPixels(), 0, a_outImage.GetPixelsSize());
					for (std::size_t row = 0; row < rows; ++row) {
						std::memcpy(
							a_outImage.GetPixels() + row * dst->rowPitch,
							static_cast<const std::uint8_t*>(mapped.pData) + row * mapped.RowPitch,
							rowBytes);
					}
					ok = true;
				}
			}
			a_context->Unmap(staging.get(), 0);
			return ok;
		}

		[[nodiscard]] bool SaveScratchImageAsPng(
			const DirectX::ScratchImage& a_image,
			const DirectX::ScratchImage* a_sceneFallback,
			const std::filesystem::path& a_pngPath) noexcept
		{
			const auto* source = a_image.GetImage(0, 0, 0);
			if (!source)
				return false;

			DirectX::ScratchImage composited;
			const DirectX::Image* toEncode = source;

			if (a_sceneFallback) {
				if (const auto* sceneSrc = a_sceneFallback->GetImage(0, 0, 0)) {
					DirectX::ScratchImage bbRgba;
					DirectX::ScratchImage sceneRgba;
					const DirectX::Image* bbImg = source;
					if (source->format != DXGI_FORMAT_R8G8B8A8_UNORM) {
						if (SUCCEEDED(DirectX::Convert(
								*source, DXGI_FORMAT_R8G8B8A8_UNORM, DirectX::TEX_FILTER_DEFAULT, 0.0f, bbRgba))) {
							bbImg = bbRgba.GetImage(0, 0, 0);
						} else {
							bbImg = nullptr;
						}
					}
					const DirectX::Image* sceneImg = sceneSrc;
					if (sceneSrc->format != DXGI_FORMAT_R8G8B8A8_UNORM) {
						if (SUCCEEDED(DirectX::Convert(
								*sceneSrc, DXGI_FORMAT_R8G8B8A8_UNORM, DirectX::TEX_FILTER_DEFAULT, 0.0f, sceneRgba))) {
							sceneImg = sceneRgba.GetImage(0, 0, 0);
						} else {
							sceneImg = nullptr;
						}
					}
					DirectX::ScratchImage sceneResized;
					if (bbImg && sceneImg && (sceneImg->width != bbImg->width || sceneImg->height != bbImg->height)) {
						if (SUCCEEDED(DirectX::Resize(
								*sceneImg, bbImg->width, bbImg->height, DirectX::TEX_FILTER_LINEAR, sceneResized))) {
							sceneImg = sceneResized.GetImage(0, 0, 0);
						} else {
							sceneImg = nullptr;
						}
					}
					if (bbImg && sceneImg &&
						SUCCEEDED(composited.Initialize2D(DXGI_FORMAT_R8G8B8A8_UNORM, bbImg->width, bbImg->height, 1, 1))) {
						if (const auto* dst = composited.GetImage(0, 0, 0)) {
							for (std::size_t y = 0; y < dst->height; ++y) {
								const auto* srcRow = bbImg->pixels + y * bbImg->rowPitch;
								const auto* scnRow = sceneImg->pixels + y * sceneImg->rowPitch;
								auto* dstRow = dst->pixels + y * dst->rowPitch;
								for (std::size_t x = 0; x < dst->width; ++x) {
									const std::uint32_t r = srcRow[x * 4 + 0];
									const std::uint32_t g = srcRow[x * 4 + 1];
									const std::uint32_t b = srcRow[x * 4 + 2];
									const std::uint32_t a = srcRow[x * 4 + 3];
									// Match BackdropCS.hlsl::Seen: an external upscaler (Upscaling.dll) leaves the
									// D3D11 backbuffer cleared to transparent black with premultiplied HUD (RGB <= A),
									// whereas a native opaque frame has A == 255 or RGB > A.
									if (a < 255u && r <= a + 2u && g <= a + 2u && b <= a + 2u) {
										const std::uint32_t invA = 255u - a;
										dstRow[x * 4 + 0] = static_cast<std::uint8_t>((std::min)(255u, r + (static_cast<std::uint32_t>(scnRow[x * 4 + 0]) * invA + 127u) / 255u));
										dstRow[x * 4 + 1] = static_cast<std::uint8_t>((std::min)(255u, g + (static_cast<std::uint32_t>(scnRow[x * 4 + 1]) * invA + 127u) / 255u));
										dstRow[x * 4 + 2] = static_cast<std::uint8_t>((std::min)(255u, b + (static_cast<std::uint32_t>(scnRow[x * 4 + 2]) * invA + 127u) / 255u));
									} else {
										dstRow[x * 4 + 0] = static_cast<std::uint8_t>(r);
										dstRow[x * 4 + 1] = static_cast<std::uint8_t>(g);
										dstRow[x * 4 + 2] = static_cast<std::uint8_t>(b);
									}
									dstRow[x * 4 + 3] = 255u;
								}
							}
							toEncode = dst;
						}
					}
				}
			}

			DirectX::ScratchImage converted;
			const DirectX::Image* imageToSave = toEncode;
			if (toEncode->format != DXGI_FORMAT_B8G8R8X8_UNORM) {
				if (FAILED(DirectX::Convert(
						*toEncode, DXGI_FORMAT_B8G8R8X8_UNORM, DirectX::TEX_FILTER_DEFAULT, 0.0f, converted))) {
					return false;
				}
				imageToSave = converted.GetImage(0, 0, 0);
				if (!imageToSave)
					return false;
			}
			return SUCCEEDED(DirectX::SaveToWICFile(
				*imageToSave,
				DirectX::WIC_FLAGS_FORCE_SRGB,
				DirectX::GetWICCodec(DirectX::WIC_CODEC_PNG),
				a_pngPath.c_str()));
		}

		struct FeatureSnapshot
		{
			std::string name;
			bool loaded{ false };
			bool active{ false };
			bool enabled{ false };
			bool defaultEnabled{ false };
			bool suspended{ false };
			bool modified{ false };
			std::string stateName;
			std::string stateDetail;
			std::string telemetryLine;
			toml::table telemetryTable;
		};

		struct GpuPassSnapshot
		{
			std::string name;
			float gpuMs{ 0.0f };
			float cpuMs{ 0.0f };
		};

		struct ReportJob
		{
			BugReportRequest request;
			std::filesystem::path reportDir;
			std::string timestamp;

			// Build & hardware
			std::string pluginVersion;
			std::string buildDescribe;
			std::string gitSha;
			std::string runtimeTag;
			std::uint64_t frameIndex{ 0 };
			std::uint32_t outputWidth{ 0 };
			std::uint32_t outputHeight{ 0 };
			std::uint32_t renderWidth{ 0 };
			std::uint32_t renderHeight{ 0 };
			float fps{ 0.0f };
			float frameMs{ 0.0f };
			float vramUsedGB{ 0.0f };
			float vramBudgetGB{ 0.0f };
			bool globalBypass{ false };
			std::string gpuName;
			std::uint32_t gpuVendorId{ 0 };
			std::uint32_t gpuDeviceId{ 0 };
			render::d3d12::D3D12Capabilities d3d12Caps{};

			// Scene & camera
			BugReportSceneSummary scene{};
			bool cameraValid{ false };
			float camX{ 0.0f };
			float camY{ 0.0f };
			float camZ{ 0.0f };
			float camFwdX{ 0.0f };
			float camFwdY{ 0.0f };
			float camFwdZ{ 0.0f };
			std::string povName{ "Unknown" };
			float weatherTransitionPct{ 100.0f };
			std::string lockedWeatherName;
			float timeScale{ 20.0f };

			// Features & passes
			std::vector<FeatureSnapshot> features;
			std::vector<GpuPassSnapshot> topPasses;

			// Screenshot pixels (empty if skipped or capture failed)
			DirectX::ScratchImage screenshot;
			bool hasScreenshot{ false };
			DirectX::ScratchImage sceneFallback;
			bool hasSceneFallback{ false };
		};

		[[nodiscard]] std::string BuildConsoleReproCommand(const BugReportSceneSummary& a_scene)
		{
			if (!a_scene.worldLoaded)
				return {};
			std::ostringstream ss;
			if (!a_scene.cellName.empty() && !a_scene.cellName.starts_with("0x")) {
				ss << "coc " << a_scene.cellName << "; ";
			}
			ss << std::format(
				"player.setpos x {:.1f}; player.setpos y {:.1f}; player.setpos z {:.1f}; "
				"player.setangle z {:.1f}; player.setangle x {:.1f}",
				a_scene.playerX, a_scene.playerY, a_scene.playerZ, a_scene.yawDeg, a_scene.pitchDeg);
			if (a_scene.weatherFormId != 0) {
				ss << std::format("; fw {:08x} 1", a_scene.weatherFormId);
			}
			if (a_scene.hasGameHour) {
				ss << std::format("; set gamehour to {:.2f}", a_scene.gameHour);
			}
			return ss.str();
		}

		struct LogSummary
		{
			std::size_t errorCount{ 0 };
			std::size_t warnCount{ 0 };
			std::vector<std::string> recentIssues;
			bool copied{ false };
			std::string sourcePath;
		};

		[[nodiscard]] LogSummary CopyAndSummarizeLog(
			const std::filesystem::path& a_dstLogPath,
			bool a_copyFile)
		{
			LogSummary summary{};
			const auto userDir = util::F4SEUserDirectory();
			if (userDir.empty())
				return summary;
			const auto srcLog = userDir / L"CommonwealthShaders.log";
			summary.sourcePath = util::PathToUtf8(srcLog);

			std::error_code ec;
			const auto fileSize = std::filesystem::file_size(srcLog, ec);
			if (ec || fileSize == 0)
				return summary;

			std::ifstream in(srcLog, std::ios::binary);
			if (!in)
				return summary;

			const std::uint64_t readOffset = (fileSize > kMaxCopiedLogBytes) ? (fileSize - kMaxCopiedLogBytes) : 0ull;
			if (readOffset > 0)
				in.seekg(static_cast<std::streamoff>(readOffset), std::ios::beg);

			std::string tail(static_cast<std::size_t>(fileSize - readOffset), '\0');
			in.read(tail.data(), static_cast<std::streamsize>(tail.size()));
			tail.resize(static_cast<std::size_t>(in.gcount()));
			tail = RedactUserProfilePaths(tail);

			if (a_copyFile) {
				std::string outContent;
				if (readOffset > 0) {
					outContent = std::format(
						"--- [Truncated: copied tail {:.2f} MiB of {:.2f} MiB total] ---\n",
						static_cast<double>(tail.size()) / (1024.0 * 1024.0),
						static_cast<double>(fileSize) / (1024.0 * 1024.0));
				}
				outContent.append(tail);
				summary.copied = WriteTextFileChecked(a_dstLogPath, outContent);
			}

			// Scan lines for [E]/[C]/[W] summary (keep last 30 warnings/errors).
			std::istringstream lines(tail);
			std::string line;
			while (std::getline(lines, line)) {
				if (!line.empty() && line.back() == '\r')
					line.pop_back();
				const bool isErr = (line.find("] [E] [") != std::string::npos) ||
				                   (line.find("] [C] [") != std::string::npos) ||
				                   (line.find("DrawSettings failed") != std::string::npos);
				const bool isWarn = !isErr && (line.find("] [W] [") != std::string::npos);
				if (isErr) {
					++summary.errorCount;
					summary.recentIssues.push_back(line);
				} else if (isWarn) {
					++summary.warnCount;
					summary.recentIssues.push_back(line);
				}
			}
			if (summary.recentIssues.size() > 30) {
				summary.recentIssues.erase(
					summary.recentIssues.begin(),
					summary.recentIssues.end() - 30);
			}
			return summary;
		}

		[[nodiscard]] std::string BuildMarkdownReport(
			const ReportJob& a_job,
			const std::string& a_consoleRepro,
			const LogSummary& a_logSummary,
			bool a_screenshotSaved,
			bool a_tomlCopied)
		{
			std::ostringstream md;
			md << "# Commonwealth Shaders Bug Report\n\n";
			md << "- **Timestamp**: `" << a_job.timestamp << "`\n";
			md << "- **Category / 分类**: `" << (a_job.request.category.empty() ? "General" : a_job.request.category) << "`\n";
			md << "- **Bundle Folder / 报障目录**: `" << RedactUserProfilePaths(util::PathToUtf8(a_job.reportDir)) << "`\n";
			md << "- **Attachments / 附件**: "
			   << (a_screenshotSaved ? "`screenshot.png` " : "(no screenshot) ")
			   << "`report.json` "
			   << (a_tomlCopied ? "`CommonwealthShaders.toml` " : "")
			   << (a_logSummary.copied ? "`CommonwealthShaders.log`" : "")
			   << "\n\n";

			md << "## 1. User Description / 问题描述\n\n";
			const std::string desc = TrimUtf8(a_job.request.description);
			if (desc.empty()) {
				md << "_(No description entered / 未填写文字描述)_\n\n";
			} else {
				md << desc << "\n\n";
			}

			md << "## 2. Reproducible Scene & Camera State / 场景与视角复现信息\n\n";
			if (!a_job.scene.worldLoaded) {
				md << "- **World State**: Not in loaded game world (Main Menu / Loading Screen)\n\n";
			} else {
				md << "| Field | Value |\n| :--- | :--- |\n";
				md << std::format("| **Cell** | `{}` (`0x{:08X}`) · {} |\n",
					a_job.scene.cellName.empty() ? "Unknown" : a_job.scene.cellName,
					a_job.scene.cellFormId,
					a_job.scene.isInterior ? "Interior (室内)" : "Exterior (室外)");
				if (!a_job.scene.worldName.empty() || a_job.scene.worldFormId != 0) {
					md << std::format("| **Worldspace** | `{}` (`0x{:08X}`) |\n",
						a_job.scene.worldName, a_job.scene.worldFormId);
				}
				md << std::format("| **Player Pos** | `({:.2f}, {:.2f}, {:.2f})` |\n",
					a_job.scene.playerX, a_job.scene.playerY, a_job.scene.playerZ);
				md << std::format("| **Player Angle** | `Pitch {:.2f}°` / `Yaw {:.2f}°` · POV `{}` |\n",
					a_job.scene.pitchDeg, a_job.scene.yawDeg, a_job.povName);
				if (a_job.cameraValid) {
					md << std::format("| **Camera World** | `({:.2f}, {:.2f}, {:.2f})` · Forward `({:.3f}, {:.3f}, {:.3f})` |\n",
						a_job.camX, a_job.camY, a_job.camZ, a_job.camFwdX, a_job.camFwdY, a_job.camFwdZ);
				}
				md << std::format("| **Weather** | `{}` (`0x{:08X}`, {:.0f}%){} |\n",
					a_job.scene.weatherName.empty() ? "None/Interior" : a_job.scene.weatherName,
					a_job.scene.weatherFormId,
					a_job.weatherTransitionPct,
					a_job.lockedWeatherName.empty() ? "" : std::format(" · Locked `{}`", a_job.lockedWeatherName));
				if (a_job.scene.hasGameHour) {
					md << std::format("| **Game Time** | `{}` (`{:.2f} h`, TimeScale `{:.1f}`) |\n",
						FormatClock(a_job.scene.gameHour), a_job.scene.gameHour, a_job.timeScale);
				}
				md << "\n";
				if (!a_consoleRepro.empty()) {
					md << "**One-Line Console Repro / 控制台一键复现**：\n```text\n"
					   << a_consoleRepro << "\n```\n\n";
				}
			}

			md << "## 3. System, Build & Performance / 系统与实时性能\n\n";
			md << "| Field | Value |\n| :--- | :--- |\n";
			md << std::format("| **Plugin Build** | `CommonwealthShaders v{}` · `{}` · commit `{}` |\n",
				a_job.pluginVersion, a_job.buildDescribe, a_job.gitSha);
			md << std::format("| **Runtime** | Fallout 4 `{}` · Frame `#{}` · Global Bypass `{}` |\n",
				a_job.runtimeTag, a_job.frameIndex, a_job.globalBypass ? "ON (Vanilla)" : "OFF (CS Active)");
			md << std::format("| **GPU** | `{}` (`{:04X}:{:04X}`) |\n",
				a_job.gpuName, a_job.gpuVendorId, a_job.gpuDeviceId);
			md << std::format("| **D3D12 / DXR** | D3D12=`{}` DXR1.1=`{}` SM6.6=`{}` FP16=`{}` BindTier3=`{}` Streamline=`{}` Agility=`{}` |\n",
				a_job.d3d12Caps.d3d12Available ? "yes" : "no",
				a_job.d3d12Caps.HasDxr11() ? "yes" : "no",
				a_job.d3d12Caps.sm66Available ? "yes" : "no",
				a_job.d3d12Caps.native16BitOps ? "yes" : "no",
				a_job.d3d12Caps.bindlessTier3 ? "yes" : "no",
				a_job.d3d12Caps.streamlinedDevice ? "yes" : "no",
				a_job.d3d12Caps.usedAgilitySdk ? "yes" : "system");
			md << std::format("| **Resolution** | Render `{}x{}` -> Output `{}x{}` |\n",
				a_job.renderWidth, a_job.renderHeight, a_job.outputWidth, a_job.outputHeight);
			md << std::format("| **Performance** | `{:.1f} FPS` (`{:.2f} ms`) · VRAM `{:.2f} / {:.2f} GB` |\n",
				a_job.fps, a_job.frameMs, a_job.vramUsedGB, a_job.vramBudgetGB);
			md << std::format("| **Log Health** | Errors `[E]/[C]`: `{}` · Warnings `[W]`: `{}` |\n\n",
				a_logSummary.errorCount, a_logSummary.warnCount);

			if (!a_job.topPasses.empty()) {
				md << "### Top GPU Passes / 最耗时 GPU 阶段\n\n";
				md << "| Pass | GPU (ms) | CPU (ms) |\n| :--- | :---: | :---: |\n";
				for (const auto& p : a_job.topPasses) {
					md << std::format("| `{}` | `{:.3f}` | `{:.3f}` |\n", p.name, p.gpuMs, p.cpuMs);
				}
				md << "\n";
			}

			md << "## 4. Feature States & Live Telemetry / 模块状态与实时遥测\n\n";
			md << "| Feature | Enabled (Default) | State | Modified |\n| :--- | :---: | :--- | :---: |\n";
			for (const auto& f : a_job.features) {
				md << std::format("| `{}` | `{}` (def `{}`){} | `{}`{} | `{}` |\n",
					f.name,
					f.enabled ? "ON" : "OFF",
					f.defaultEnabled ? "ON" : "OFF",
					f.suspended ? " [Suspended]" : "",
					f.stateName,
					f.stateDetail.empty() ? "" : (" - " + f.stateDetail),
					f.modified ? "Yes" : "No");
			}
			md << "\n";

			md << "### Key Telemetry Snapshot / 核心实时遥测\n\n```text\n";
			for (const auto& f : a_job.features) {
				if (!f.telemetryLine.empty()) {
					md << f.name << ": " << RedactUserProfilePaths(f.telemetryLine) << "\n";
				}
			}
			md << "```\n\n";

			if (!a_logSummary.recentIssues.empty()) {
				md << "## 5. Recent Warnings & Errors / 近期日志告警与错误\n\n```text\n";
				for (const auto& line : a_logSummary.recentIssues) {
					md << RedactUserProfilePaths(line) << "\n";
				}
				md << "```\n";
			}

			return md.str();
		}

		[[nodiscard]] std::string BuildJsonReport(
			const ReportJob& a_job,
			const std::string& a_consoleRepro,
			const LogSummary& a_logSummary,
			bool a_screenshotSaved,
			bool a_tomlCopied)
		{
			toml::table root;
			root.insert_or_assign("timestamp", a_job.timestamp);
			root.insert_or_assign("category", a_job.request.category.empty() ? std::string("General") : a_job.request.category);
			root.insert_or_assign("description", TrimUtf8(a_job.request.description));
			root.insert_or_assign("bundle_dir", RedactUserProfilePaths(util::PathToUtf8(a_job.reportDir)));
			root.insert_or_assign("screenshot_saved", a_screenshotSaved);
			root.insert_or_assign("toml_copied", a_tomlCopied);
			root.insert_or_assign("log_copied", a_logSummary.copied);

			toml::table build;
			build.insert_or_assign("plugin_version", a_job.pluginVersion);
			build.insert_or_assign("describe", a_job.buildDescribe);
			build.insert_or_assign("git_sha", a_job.gitSha);
			build.insert_or_assign("runtime", a_job.runtimeTag);
			build.insert_or_assign("frame", static_cast<std::int64_t>(a_job.frameIndex));
			build.insert_or_assign("global_bypass", a_job.globalBypass);
			root.insert_or_assign("build", std::move(build));

			toml::table hw;
			hw.insert_or_assign("gpu_name", a_job.gpuName);
			hw.insert_or_assign("vendor_id", static_cast<std::int64_t>(a_job.gpuVendorId));
			hw.insert_or_assign("device_id", static_cast<std::int64_t>(a_job.gpuDeviceId));
			hw.insert_or_assign("output_width", static_cast<std::int64_t>(a_job.outputWidth));
			hw.insert_or_assign("output_height", static_cast<std::int64_t>(a_job.outputHeight));
			hw.insert_or_assign("render_width", static_cast<std::int64_t>(a_job.renderWidth));
			hw.insert_or_assign("render_height", static_cast<std::int64_t>(a_job.renderHeight));
			hw.insert_or_assign("fps", static_cast<double>(a_job.fps));
			hw.insert_or_assign("frame_ms", static_cast<double>(a_job.frameMs));
			hw.insert_or_assign("vram_used_gb", static_cast<double>(a_job.vramUsedGB));
			hw.insert_or_assign("vram_budget_gb", static_cast<double>(a_job.vramBudgetGB));
			hw.insert_or_assign("d3d12_available", a_job.d3d12Caps.d3d12Available);
			hw.insert_or_assign("dxr11_available", a_job.d3d12Caps.HasDxr11());
			hw.insert_or_assign("sm66_available", a_job.d3d12Caps.sm66Available);
			hw.insert_or_assign("streamlined_device", a_job.d3d12Caps.streamlinedDevice);
			hw.insert_or_assign("used_agility_sdk", a_job.d3d12Caps.usedAgilitySdk);
			root.insert_or_assign("hardware", std::move(hw));

			toml::table scene;
			scene.insert_or_assign("world_loaded", a_job.scene.worldLoaded);
			scene.insert_or_assign("is_interior", a_job.scene.isInterior);
			scene.insert_or_assign("cell_name", a_job.scene.cellName);
			scene.insert_or_assign("cell_form_id", std::format("0x{:08X}", a_job.scene.cellFormId));
			scene.insert_or_assign("world_name", a_job.scene.worldName);
			scene.insert_or_assign("world_form_id", std::format("0x{:08X}", a_job.scene.worldFormId));
			scene.insert_or_assign("player_pos", toml::array{
													 static_cast<double>(a_job.scene.playerX),
													 static_cast<double>(a_job.scene.playerY),
													 static_cast<double>(a_job.scene.playerZ) });
			scene.insert_or_assign("player_pitch_deg", static_cast<double>(a_job.scene.pitchDeg));
			scene.insert_or_assign("player_yaw_deg", static_cast<double>(a_job.scene.yawDeg));
			scene.insert_or_assign("pov", a_job.povName);
			scene.insert_or_assign("camera_valid", a_job.cameraValid);
			if (a_job.cameraValid) {
				scene.insert_or_assign("camera_pos", toml::array{
														 static_cast<double>(a_job.camX),
														 static_cast<double>(a_job.camY),
														 static_cast<double>(a_job.camZ) });
				scene.insert_or_assign("camera_forward", toml::array{
															 static_cast<double>(a_job.camFwdX),
															 static_cast<double>(a_job.camFwdY),
															 static_cast<double>(a_job.camFwdZ) });
			}
			scene.insert_or_assign("weather_name", a_job.scene.weatherName);
			scene.insert_or_assign("weather_form_id", std::format("0x{:08X}", a_job.scene.weatherFormId));
			scene.insert_or_assign("weather_transition_pct", static_cast<double>(a_job.weatherTransitionPct));
			scene.insert_or_assign("locked_weather", a_job.lockedWeatherName);
			scene.insert_or_assign("game_hour", static_cast<double>(a_job.scene.gameHour));
			scene.insert_or_assign("time_scale", static_cast<double>(a_job.timeScale));
			scene.insert_or_assign("console_repro", a_consoleRepro);
			root.insert_or_assign("scene", std::move(scene));

			toml::array passes;
			for (const auto& p : a_job.topPasses) {
				toml::table pt;
				pt.insert_or_assign("name", p.name);
				pt.insert_or_assign("gpu_ms", static_cast<double>(p.gpuMs));
				pt.insert_or_assign("cpu_ms", static_cast<double>(p.cpuMs));
				passes.push_back(std::move(pt));
			}
			root.insert_or_assign("gpu_passes", std::move(passes));

			toml::table feats;
			for (const auto& f : a_job.features) {
				toml::table ft;
				ft.insert_or_assign("loaded", f.loaded);
				ft.insert_or_assign("active", f.active);
				ft.insert_or_assign("enabled", f.enabled);
				ft.insert_or_assign("default_enabled", f.defaultEnabled);
				ft.insert_or_assign("suspended", f.suspended);
				ft.insert_or_assign("modified", f.modified);
				ft.insert_or_assign("state", f.stateName);
				if (!f.stateDetail.empty())
					ft.insert_or_assign("detail", f.stateDetail);
				ft.insert_or_assign("telemetry", f.telemetryTable);
				feats.insert_or_assign(f.name, std::move(ft));
			}
			root.insert_or_assign("features", std::move(feats));

			toml::table logs;
			logs.insert_or_assign("error_count", static_cast<std::int64_t>(a_logSummary.errorCount));
			logs.insert_or_assign("warning_count", static_cast<std::int64_t>(a_logSummary.warnCount));
			toml::array issues;
			for (const auto& line : a_logSummary.recentIssues)
				issues.push_back(line);
			logs.insert_or_assign("recent_issues", std::move(issues));
			root.insert_or_assign("log_summary", std::move(logs));

			std::ostringstream out;
			out << toml::json_formatter{ root };
			return out.str();
		}

		[[nodiscard]] std::string ResolveCameraPovName() noexcept
		{
			const auto* cam = RE::PlayerCamera::GetSingleton();
			if (!cam || !cam->currentState)
				return "Unknown";
			switch (cam->currentState->id.get()) {
			case RE::CameraState::kFirstPerson:
				return "FirstPerson";
			case RE::CameraState::k3rdPerson:
				return "ThirdPerson";
			case RE::CameraState::kFree:
				return "FreeCam";
			case RE::CameraState::kVATS:
				return "VATS";
			case RE::CameraState::kPCTransition:
				return "Transition";
			default:
				return std::format("State_{}", static_cast<std::uint32_t>(cam->currentState->id.get()));
			}
		}
	}

	BugReport& BugReport::Get() noexcept
	{
		// Heap-allocated intentional leak-on-exit singleton: avoids joining a killed background
		// std::jthread under LdrpLoaderLock during ExitProcess / OG qqq.
		static auto* instance = new BugReport();
		return *instance;
	}

	std::filesystem::path BugReport::DefaultOutputDirectory()
	{
		const auto userDir = util::F4SEUserDirectory();
		if (!userDir.empty())
			return userDir / L"CommonwealthShaders_BugReports";
		return GameRootDirectory() / L"Data" / L"F4SE" / L"Plugins" / L"CommonwealthShaders" / L"BugReports";
	}

	std::filesystem::path BugReport::ResolveOutputDirectory(std::string_view a_override)
	{
		const std::string trimmed = TrimUtf8(a_override);
		if (trimmed.empty())
			return DefaultOutputDirectory();
		std::filesystem::path p = Utf8ToPath(trimmed);
		if (p.is_relative())
			p = GameRootDirectory() / p;
		return p;
	}

	BugReportSceneSummary BugReport::CaptureLiveSummary() noexcept
	{
		BugReportSceneSummary s{};
		try {
			const auto* player = RE::PlayerCharacter::GetSingleton();
			const auto* cell = player ? player->parentCell : nullptr;
			const auto* tes = RE::TES::GetSingleton();
			if (player && cell) {
				s.worldLoaded = true;
				s.isInterior = cell->IsInterior() || engine::IsInterior();
				s.cellFormId = cell->GetFormID();
				s.cellName = FormEditorIdOrHex(cell);

				const auto* ws = tes ? tes->worldSpace : nullptr;
				if (!s.isInterior && ws) {
					s.worldFormId = ws->GetFormID();
					s.worldName = FormEditorIdOrHex(ws);
				}

				const auto pos = player->GetPosition();
				if (std::isfinite(pos.x) && std::isfinite(pos.y) && std::isfinite(pos.z)) {
					s.playerX = pos.x;
					s.playerY = pos.y;
					s.playerZ = pos.z;
				}
				const auto ang = player->data.angle;
				if (std::isfinite(ang.x) && std::isfinite(ang.z)) {
					s.pitchDeg = static_cast<float>(ang.x * kRadToDeg);
					s.yawDeg = static_cast<float>(ang.z * kRadToDeg);
				}
			}

			const auto* sky = RE::Sky::GetSingleton();
			const auto moment = weather::Current();
			const bool outdoors = sky && sky->mode.get() == RE::Sky::Mode::kFull && !moment.interior;
			if (outdoors && sky->currentWeather) {
				s.weatherFormId = sky->currentWeather->GetFormID();
				s.weatherName = FormEditorIdOrHex(sky->currentWeather);
			}

			if (const auto hour = engine::GetGameHour()) {
				s.hasGameHour = true;
				s.gameHour = *hour;
			}
		} catch (...) {
		}
		return s;
	}

	bool BugReport::RequestReport(BugReportRequest a_request)
	{
		if (_saving.load(std::memory_order_acquire) || _pending.load(std::memory_order_acquire))
			return false;

		{
			std::scoped_lock lock(_mutex);
			_pendingRequest = std::move(a_request);
			_status.busy = true;
			_status.lastError.clear();
		}
		_pending.store(true, std::memory_order_release);
		return true;
	}

	void BugReport::CaptureOnPresent(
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
		float a_vramBudgetGB) noexcept
	{
		if (!_pending.exchange(false, std::memory_order_acq_rel))
			return;

		std::optional<BugReportRequest> req;
		{
			std::scoped_lock lock(_mutex);
			req = std::move(_pendingRequest);
			_pendingRequest.reset();
		}
		if (!req)
			return;

		_saving.store(true, std::memory_order_release);

		auto job = std::make_shared<ReportJob>();
		try {
			job->request = std::move(*req);

			SYSTEMTIME st{};
			GetLocalTime(&st);
			char stamp[40]{};
			std::snprintf(stamp, sizeof(stamp), "%04u-%02u-%02u_%02u-%02u-%02u",
				st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
			job->timestamp = stamp;
			const auto baseDir = ResolveOutputDirectory(job->request.outputDirectory);
			job->reportDir = baseDir / Utf8ToPath(std::format("CS_BugReport_{}", stamp));

			// 1. Clean pre-panel backbuffer readback (zero Shift+F2 overlay!).
			//    Also read this frame's post-tonemap scene when available so Upscaling.dll HUD-only
			//    backbuffers composite cleanly over the world scene on the worker thread.
			if (job->request.includeScreenshot && a_device && a_context && a_backBuffer) {
				job->hasScreenshot = ReadTextureToScratchImage(
					a_device, a_context, a_backBuffer, DXGI_FORMAT_UNKNOWN, job->screenshot);
				if (job->hasScreenshot && a_sceneFallback) {
					job->hasSceneFallback = ReadTextureToScratchImage(
						a_device, a_context, a_sceneFallback, a_sceneFormat, job->sceneFallback);
				}
			}

			// 2. Build, hardware & resolution metadata.
			job->pluginVersion = std::format("{}.{}.{}", Plugin::VERSION[0], Plugin::VERSION[1], Plugin::VERSION[2]);
			job->buildDescribe = CS_BUILD_DESCRIBE;
			job->gitSha = CS_BUILD_GIT_SHA;
			job->runtimeTag = CurrentRuntimeTag();
			job->frameIndex = telemetry::CurrentFrame();
			job->outputWidth = a_bbWidth;
			job->outputHeight = a_bbHeight;
			job->renderWidth = a_bbWidth;
			job->renderHeight = a_bbHeight;
			{
				render::FrameDataCB frameData{};
				render::SharedDataCB sharedData{};
				render::FO4SharedDataCB fo4Data{};
				render::GetLatestSharedDataSnapshot(frameData, sharedData, fo4Data);
				if (sharedData.BufferDim.x > 1.0f && sharedData.BufferDim.y > 1.0f) {
					const float sx = frameData.DynamicResolutionParams1.x > 0.05f ? frameData.DynamicResolutionParams1.x : 1.0f;
					const float sy = frameData.DynamicResolutionParams1.y > 0.05f ? frameData.DynamicResolutionParams1.y : 1.0f;
					job->renderWidth = static_cast<std::uint32_t>(std::lround(sharedData.BufferDim.x * sx));
					job->renderHeight = static_cast<std::uint32_t>(std::lround(sharedData.BufferDim.y * sy));
				}
			}
			job->fps = a_fps;
			job->frameMs = a_frameMs;
			job->vramUsedGB = a_vramUsedGB;
			job->vramBudgetGB = a_vramBudgetGB;
			job->globalBypass = FeatureManager::Get().IsGlobalBypassActive();
			job->d3d12Caps = render::D3D12Backend::Get().Capabilities();
			job->gpuName = QueryGpuDescription(a_device, job->gpuVendorId, job->gpuDeviceId);

			// 3. Scene, camera & weather snapshot.
			job->scene = CaptureLiveSummary();
			job->povName = ResolveCameraPovName();
			if (const auto cam = engine::GetCapturedWorldCameraRecord()) {
				job->cameraValid = true;
				const auto origin = engine::CameraWorldOrigin(*cam);
				job->camX = origin.x;
				job->camY = origin.y;
				job->camZ = origin.z;
				// World forward axis (+Z in view space mapped through ViewToWorld).
				job->camFwdX = cam->ViewToWorld[0].z;
				job->camFwdY = cam->ViewToWorld[1].z;
				job->camFwdZ = cam->ViewToWorld[2].z;
			}
			if (const auto* sky = RE::Sky::GetSingleton()) {
				job->weatherTransitionPct = std::clamp(sky->currentWeatherPct, 0.0f, 1.0f) * 100.0f;
			}
			if (const auto* locked = engine::GetLockedWeather()) {
				job->lockedWeatherName = FormEditorIdOrHex(locked);
			}
			if (const auto ts = engine::GetTimeScale()) {
				job->timeScale = *ts;
			}

			// 4. GPU profiler top passes.
			auto passes = render::profiling::GetProfiler().GetResults();
			std::erase_if(passes, [](const auto& r) { return !r.valid || r.gpuTimeMs <= 0.0005f; });
			std::ranges::sort(passes, [](const auto& a, const auto& b) { return a.gpuTimeMs > b.gpuTimeMs; });
			if (passes.size() > 20)
				passes.resize(20);
			job->topPasses.reserve(passes.size());
			for (const auto& r : passes) {
				job->topPasses.push_back({ r.name, r.gpuTimeMs, r.cpuTimeMs });
			}

			// 5. Feature states & live telemetry snapshot.
			for (const auto* feature : FeatureManager::Get().GetRegisteredFeatures()) {
				if (!feature)
					continue;
				FeatureSnapshot fs{};
				fs.name = std::string(feature->GetName());
				fs.loaded = feature->IsLoaded();
				fs.active = feature->IsActive();
				fs.enabled = feature->IsSwitchedOn();
				fs.defaultEnabled = feature->DefaultEnabled();
				fs.suspended = feature->IsSuspended();
				fs.modified = feature->HasModifiedSettings();
				const auto featureState = feature->GetState();
				fs.stateName = std::string(FeatureRuntimeStateName(featureState.runtimeState));
				fs.stateDetail = featureState.detail;
				try {
					telemetry::Sink sink;
					if (feature->SupportsEnableToggle())
						sink.Field("enabled", feature->IsSwitchedOn());
					if (feature->FollowsShaderOwnership())
						sink.Field("suspended", feature->IsSuspended());
					if (feature->ProducesTelemetry())
						feature->CollectTelemetry(sink);
					fs.telemetryLine = sink.ToLine();
					fs.telemetryTable = sink.AsTable();
				} catch (const std::exception& e) {
					fs.telemetryLine = std::format("telemetry_error=\"{}\"", e.what());
				} catch (...) {
				}
				job->features.push_back(std::move(fs));
			}
		} catch (const std::exception& e) {
			L->error("BugReport snapshot failed: {}", e.what());
			{
				std::scoped_lock lock(_mutex);
				_status.busy = false;
				_status.succeeded = false;
				_status.lastError = e.what();
			}
			_saving.store(false, std::memory_order_release);
			ui::NativeOverlay::Get().AddToast(
				std::format("{}{}", i18n::Tr("Bug report failed: ", "报障导出失败："), e.what()),
				4.0,
				ui::NativeOverlay::ToastTone::kError);
			return;
		} catch (...) {
			{
				std::scoped_lock lock(_mutex);
				_status.busy = false;
				_status.succeeded = false;
				_status.lastError = "Unknown error during snapshot";
			}
			_saving.store(false, std::memory_order_release);
			return;
		}

		// 6. Write PNG + Markdown + JSON + TOML + Log asynchronously on a managed worker thread.
		std::scoped_lock workerLock(_workerMutex);
		if (_worker.joinable())
			_worker.join();
		_worker = std::jthread([this, job = std::move(job)]() mutable {
			// WIC PNG encoding requires COM on this worker thread (matching Screenshot.cpp).
			const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
			const bool comInitialized = SUCCEEDED(comHr);
			struct ComGuard
			{
				bool active;
				~ComGuard()
				{
					if (active)
						CoUninitialize();
				}
			} comGuard{ comInitialized };

			std::string error;
			bool screenshotSaved = false;
			bool tomlCopied = false;
			bool logCopied = false;
			std::filesystem::path pngPath;
			try {
				std::error_code ec;
				std::filesystem::create_directories(job->reportDir, ec);
				if (ec) {
					error = std::format("Cannot create directory '{}': {}",
						util::PathToUtf8(job->reportDir), FormatWin32ErrorUtf8(static_cast<DWORD>(ec.value())));
				} else {
					if (job->hasScreenshot) {
						pngPath = job->reportDir / L"screenshot.png";
						screenshotSaved = SaveScratchImageAsPng(
							job->screenshot,
							job->hasSceneFallback ? &job->sceneFallback : nullptr,
							pngPath);
						if (!screenshotSaved)
							L->warn("BugReport PNG encode failed for '{}'", util::PathToUtf8(pngPath));
					}

					if (job->request.includeConfigAndLog) {
						const auto srcToml = GameRootDirectory() / Utf8ToPath(feature_config::kConfigPath);
						const auto dstToml = job->reportDir / L"CommonwealthShaders.toml";
						std::ifstream tomlIn(srcToml, std::ios::binary);
						if (tomlIn) {
							std::string tomlText{ std::istreambuf_iterator<char>{ tomlIn }, {} };
							if (!tomlIn.bad()) {
								tomlCopied = WriteTextFileChecked(dstToml, RedactUserProfilePaths(tomlText));
							}
						}
					}

					const auto logSummary = CopyAndSummarizeLog(
						job->reportDir / L"CommonwealthShaders.log",
						job->request.includeConfigAndLog);
					logCopied = logSummary.copied;

					const std::string consoleRepro = BuildConsoleReproCommand(job->scene);
					const std::string mdText = BuildMarkdownReport(*job, consoleRepro, logSummary, screenshotSaved, tomlCopied);
					const std::string jsonText = RedactUserProfilePaths(
						BuildJsonReport(*job, consoleRepro, logSummary, screenshotSaved, tomlCopied));

					if (!WriteTextFileChecked(job->reportDir / L"report.md", mdText))
						error = "Failed to write report.md";
					if (error.empty() && !WriteTextFileChecked(job->reportDir / L"report.json", jsonText))
						error = "Failed to write report.json";
				}
			} catch (const std::exception& e) {
				error = e.what();
			} catch (...) {
				error = "Unexpected error writing bug report bundle";
			}

			const std::string folderUtf8 = util::PathToUtf8(job->reportDir);
			const std::string pngUtf8 = screenshotSaved ? util::PathToUtf8(pngPath) : std::string{};
			if (error.empty()) {
				const bool copiedToClipboard = job->request.copyPathToClipboard && CopyUtf8ToClipboard(folderUtf8);
				std::string missingParts;
				auto appendMissing = [&](std::string_view a_part) {
					if (!missingParts.empty())
						missingParts += ", ";
					missingParts.append(a_part);
				};
				if (job->request.includeScreenshot && !screenshotSaved)
					appendMissing("screenshot.png");
				if (job->request.includeConfigAndLog && !tomlCopied)
					appendMissing("CommonwealthShaders.toml");
				if (job->request.includeConfigAndLog && !logCopied)
					appendMissing("CommonwealthShaders.log");

				L->info("BugReport saved: {} (screenshot={}, toml={}, log={}, clipboard={})",
					folderUtf8, screenshotSaved, tomlCopied, logCopied, copiedToClipboard);
				{
					std::scoped_lock lock(_mutex);
					_status.busy = false;
					_status.succeeded = true;
					_status.lastFolder = folderUtf8;
					_status.lastScreenshot = pngUtf8;
					_status.lastError = missingParts.empty() ? std::string{} : ("Omitted attachments: " + missingParts);
					_status.lastTimestamp = job->timestamp;
				}
				const std::string folderName = util::PathToUtf8(job->reportDir.filename());
				if (!missingParts.empty()) {
					ui::NativeOverlay::Get().AddToast(
						std::format("{}{} ({}: {})",
							i18n::Tr("Bug report saved with missing attachments: ", "报障包已生成但缺少部分附件："),
							folderName,
							i18n::Tr("missing", "缺失"),
							missingParts),
						5.0,
						ui::NativeOverlay::ToastTone::kWarning);
				} else if (copiedToClipboard) {
					ui::NativeOverlay::Get().AddToast(
						std::format("{}{}",
							i18n::Tr("Bug report saved (path copied): ", "报障包已生成（路径已复制）："),
							folderName),
						4.5,
						ui::NativeOverlay::ToastTone::kSuccess);
				} else {
					ui::NativeOverlay::Get().AddToast(
						std::format("{}{}",
							i18n::Tr("Bug report saved: ", "报障包已生成："),
							folderName),
						4.5,
						ui::NativeOverlay::ToastTone::kSuccess);
				}
			} else {
				L->error("BugReport write failed: {}", error);
				{
					std::scoped_lock lock(_mutex);
					_status.busy = false;
					_status.succeeded = false;
					_status.lastError = error;
				}
				ui::NativeOverlay::Get().AddToast(
					std::format("{}{}", i18n::Tr("Bug report failed: ", "报障包保存失败："), error),
					4.5,
					ui::NativeOverlay::ToastTone::kError);
			}
			_saving.store(false, std::memory_order_release);
		});
	}

	BugReport::~BugReport()
	{
		Shutdown();
	}

	void BugReport::Shutdown() noexcept
	{
		try {
			std::scoped_lock workerLock(_workerMutex);
			if (_worker.joinable())
				_worker.join();
		} catch (...) {
		}
	}

	BugReportStatus BugReport::GetStatus() const
	{
		std::scoped_lock lock(_mutex);
		return _status;
	}

	bool BugReport::OpenDirectoryInExplorer(const std::filesystem::path& a_dir) noexcept
	{
		try {
			std::error_code ec;
			if (!std::filesystem::exists(a_dir, ec))
				std::filesystem::create_directories(a_dir, ec);
			const auto res = reinterpret_cast<std::intptr_t>(
				ShellExecuteW(nullptr, L"open", a_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
			return res > 32;
		} catch (...) {
			return false;
		}
	}

	bool BugReport::CopyUtf8ToClipboard(std::string_view a_text) noexcept
	{
		try {
			const std::wstring wide = Utf8ToWide(a_text);
			const std::size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
			HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
			if (!mem)
				return false;
			void* dst = GlobalLock(mem);
			if (!dst) {
				GlobalFree(mem);
				return false;
			}
			std::memcpy(dst, wide.c_str(), bytes);
			GlobalUnlock(mem);

			for (int attempt = 0; attempt < 8; ++attempt) {
				if (attempt > 0)
					Sleep(1u << (attempt - 1));
				if (!OpenClipboard(nullptr))
					continue;
				EmptyClipboard();
				const bool ok = SetClipboardData(CF_UNICODETEXT, mem) != nullptr;
				CloseClipboard();
				if (ok)
					return true;
			}
			GlobalFree(mem);
			return false;
		} catch (...) {
			return false;
		}
	}
}
