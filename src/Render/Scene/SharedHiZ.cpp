#include "Render/Scene/SharedHiZ.h"

#include "Log.h"
#include "LogThrottle.h"
#include "Render/Annotation.h"
#include "Render/CanonicalDepth.h"
#include "Render/ComputePasses.h"
#include "Render/D3D12/D3D12Backend.h"
#include "Render/Engine.h"
#include "Render/FrameState.h"
#include "Render/RenderExtents.h"
#include "Render/RendererContext.h"
#include "Utils/CSBuffer.h"
#include "Utils/CSUtil.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <format>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

namespace cs::render
{
	namespace
	{
		auto* L = cs::log::Get("cs.render.sharedhiz");

		constexpr const wchar_t* kShaderPath = L"Data\\Shaders\\FO4\\Scene\\SharedHiZCS.hlsl";

		struct alignas(16) SharedHiZCB
		{
			std::uint32_t renderDim[2]{};
			std::uint32_t allocDim[2]{};
			std::uint32_t passDim[2]{};
			std::uint32_t flags = 0;  // bit 0 = input is raw FO4 segmented depth (apply ProjectionDepth), bit 1 = write MinDepth
			std::uint32_t pad0 = 0;
		};
		static_assert(sizeof(SharedHiZCB) == 32);

		constexpr std::uint32_t kFlagRawSegmentedDepth = 1u << 0;
		constexpr std::uint32_t kFlagWriteMin = 1u << 1;

		struct MipChain
		{
			std::unique_ptr<buffer::Texture2D> texture;
			std::unique_ptr<d3d12::SharedChannelTexture> sharedChannel;
			std::vector<winrt::com_ptr<ID3D11UnorderedAccessView>> uavs;
			std::uint32_t width = 0;
			std::uint32_t height = 0;
			std::uint32_t mipCount = 0;

			[[nodiscard]] ID3D11Texture2D* Resource() const noexcept
			{
				return sharedChannel ? sharedChannel->texture11.get() : (texture ? texture->resource.get() : nullptr);
			}

			[[nodiscard]] ID3D11ShaderResourceView* SRV() const noexcept
			{
				return sharedChannel ? sharedChannel->srv11.get() : (texture ? texture->srv.get() : nullptr);
			}

			void Reset() noexcept
			{
				uavs.clear();
				if (sharedChannel) {
					auto& backend = D3D12Backend::Get();
					if (backend.IsReady() && !backend.IsFaulted()) {
						sharedChannel->RetireDeferred(
							backend.DeferredRelease(), &backend.Descriptors(), backend.NextRetireFenceValue());
					} else {
						sharedChannel->AbandonOnFault();
					}
					sharedChannel.reset();
				}
				texture.reset();
				width = 0;
				height = 0;
				mipCount = 0;
			}
		};

		struct StagingMeta
		{
			DirectX::XMFLOAT4X4 viewProj{};
			DirectX::XMFLOAT4 posAdjust{};
			DirectX::XMFLOAT3 camOrigin{};
			float activeHalfW = 0.0f;
			float activeHalfH = 0.0f;
			std::uint32_t frameCount = 0;
			std::uint32_t mipShift = 0;
			bool hasData = false;
		};

		struct State
		{
			std::atomic<bool> enabled{ false };
			std::atomic<bool> cpuReadbackEnabled{ false };
			ID3D11Device* device = nullptr;

			winrt::com_ptr<ID3D11ComputeShader> buildDual03;
			winrt::com_ptr<ID3D11ComputeShader> buildMin46;
			winrt::com_ptr<ID3D11ComputeShader> buildMax37;
			winrt::com_ptr<ID3D11ComputeShader> buildMaxOnly02;
			std::unique_ptr<buffer::ConstantBuffer> cb;

			MipChain minDepth;
			std::unique_ptr<buffer::Texture2D> minMip3Staging;

			std::array<MipChain, 2> maxDepth;
			std::unique_ptr<buffer::Texture2D> maxMip2Staging;
			std::uint32_t currMaxIdx = 0;

			// Phase O4-1: 4-slot async CPU staging ring (~40 KB total, DO_NOT_WAIT -> 0.000 ms GPU stall).
			// Fixes the 2-slot ping-pong deadlock where DXGI Flip (2-3 frames) and DLSS-G (3-4 frames)
			// always returned DXGI_ERROR_WAS_STILL_DRAWING on the 1-frame-old slot!
			static constexpr std::uint32_t kCpuStagingSlots = 4u;
			std::array<winrt::com_ptr<ID3D11Texture2D>, kCpuStagingSlots> cpuStaging;
			std::array<StagingMeta, kCpuStagingSlots> cpuStagingMeta{};
			std::uint32_t cpuStagingWriteIdx = 0;
			std::uint32_t cpuStagingW = 0;
			std::uint32_t cpuStagingH = 0;
			std::uint32_t cpuStagingMip = 0;
			std::mutex cpuSnapshotMutex;
			std::shared_ptr<const CpuHiZSnapshot> publishedCpuSnapshot;

			std::uint32_t allocWidth = 0;
			std::uint32_t allocHeight = 0;
			std::uint32_t activeWidth = 0;
			std::uint32_t activeHeight = 0;
			std::uint32_t activeMax0W = 0;
			std::uint32_t activeMax0H = 0;
			std::uint32_t minBuiltFrame = UINT32_MAX;
			std::uint32_t maxBuiltFrame = UINT32_MAX;
			std::uint32_t prevMaxFrame = UINT32_MAX;
			bool hasPrevMax = false;
			bool shadersReady = false;
		};

		// Heap-allocated intentional leak-on-exit singleton: prevents ~MipChain() from releasing
		// SharedChannelTexture D3D12/D3D11 COM resources under LdrpLoaderLock during ExitProcess / OG qqq.
		State& g_state = *new State{};

		[[nodiscard]] std::uint32_t AlignUp(std::uint32_t a_value, std::uint32_t a_align) noexcept
		{
			return (a_value + a_align - 1u) & ~(a_align - 1u);
		}

		[[nodiscard]] winrt::com_ptr<ID3D11ComputeShader> CompileEntry(
			std::string_view a_name, const char* a_entry, std::string* a_error)
		{
			auto shader = util::CompileShaderAs<ID3D11ComputeShader>(kShaderPath, {}, a_entry);
			if (shader) {
				annotation::SetName(shader.get(), a_name);
			} else if (a_error && a_error->empty()) {
				*a_error = std::format("failed to compile {} ({})", a_name, a_entry);
			}
			return shader;
		}

		bool CompileShadersInternal(std::string* a_error)
		{
			auto dual03 = CompileEntry("SharedHiZ/BuildDual03.CS", "CS_SharedHiZDual03", a_error);
			auto min46 = CompileEntry("SharedHiZ/BuildMin46.CS", "CS_SharedHiZMin46", a_error);
			auto max37 = CompileEntry("SharedHiZ/BuildMax37.CS", "CS_SharedHiZMax37", a_error);
			auto maxOnly02 = CompileEntry("SharedHiZ/BuildMaxOnly02.CS", "CS_SharedHiZMaxOnly02", a_error);
			if (!dual03 || !min46 || !max37 || !maxOnly02)
				return false;
			g_state.buildDual03 = std::move(dual03);
			g_state.buildMin46 = std::move(min46);
			g_state.buildMax37 = std::move(max37);
			g_state.buildMaxOnly02 = std::move(maxOnly02);
			g_state.shadersReady = true;
			return true;
		}

		void CreateMipChain(
			ID3D11Device* a_device,
			std::uint32_t a_width,
			std::uint32_t a_height,
			std::uint32_t a_mipCount,
			std::string_view a_name,
			MipChain& a_out,
			bool a_shareWithD3D12 = false)
		{
			a_out.Reset();
			ID3D11Texture2D* rawTex = nullptr;
			if (a_shareWithD3D12) {
				auto& backend = D3D12Backend::Get();
				if (backend.IsReady() && !backend.IsFaulted()) {
					D3D11_TEXTURE2D_DESC desc{};
					desc.Width = a_width;
					desc.Height = a_height;
					desc.MipLevels = a_mipCount;
					desc.ArraySize = 1u;
					desc.Format = DXGI_FORMAT_R32_FLOAT;
					desc.SampleDesc.Count = 1u;
					desc.Usage = D3D11_USAGE_DEFAULT;
					desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
					a_out.sharedChannel = backend.CreateSharedChannelTexture(
						desc, a_name, d3d12::SharedOrigin::kD3D11, /*a_allocateBindlessDescriptors=*/true);
					if (a_out.sharedChannel && a_out.sharedChannel->texture11) {
						rawTex = a_out.sharedChannel->texture11.get();
					}
				}
			}
			if (!rawTex) {
				a_out.texture = CreateComputeTexture(a_width, a_height, DXGI_FORMAT_R32_FLOAT, a_name, a_mipCount);
				rawTex = a_out.texture->resource.get();
			}
			a_out.uavs.resize(a_mipCount);
			for (std::uint32_t mip = 0; mip < a_mipCount; ++mip) {
				D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
				uavDesc.Format = DXGI_FORMAT_R32_FLOAT;
				uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
				uavDesc.Texture2D.MipSlice = mip;
				DX::ThrowIfFailed(a_device->CreateUnorderedAccessView(
					rawTex, &uavDesc, a_out.uavs[mip].put()));
				annotation::SetName(a_out.uavs[mip].get(), std::format("{}[{}].UAV", a_name, mip));
			}
			a_out.width = a_width;
			a_out.height = a_height;
			a_out.mipCount = a_mipCount;
		}

		void ClearCpuReadbackState(bool a_releaseTextures) noexcept
		{
			if (a_releaseTextures) {
				for (auto& st : g_state.cpuStaging)
					st = nullptr;
				g_state.cpuStagingW = 0;
				g_state.cpuStagingH = 0;
				g_state.cpuStagingMip = 0;
			}
			for (auto& meta : g_state.cpuStagingMeta)
				meta.hasData = false;
			g_state.cpuStagingWriteIdx = 0u;
			std::scoped_lock lock(g_state.cpuSnapshotMutex);
			g_state.publishedCpuSnapshot.reset();
		}

		bool EnsureCpuStaging(std::uint32_t a_max0W, std::uint32_t a_max0H) noexcept
		{
			if (!g_state.device || !a_max0W || !a_max0H)
				return false;
			std::uint32_t mip = 3u;
			while (mip < (SharedHiZ::kMaxMipCount - 1u) &&
				   ((a_max0W >> mip) > 96u || (a_max0H >> mip) > 64u)) {
				++mip;
			}
			const std::uint32_t w = (std::max)(1u, a_max0W >> mip);
			const std::uint32_t h = (std::max)(1u, a_max0H >> mip);
			bool allReady = (g_state.cpuStagingW == w && g_state.cpuStagingH == h && g_state.cpuStagingMip == mip);
			for (std::uint32_t i = 0u; allReady && i < State::kCpuStagingSlots; ++i) {
				if (!g_state.cpuStaging[i])
					allReady = false;
			}
			if (allReady) {
				return true;
			}
			ClearCpuReadbackState(/*a_releaseTextures=*/true);
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = w;
			desc.Height = h;
			desc.MipLevels = 1u;
			desc.ArraySize = 1u;
			desc.Format = DXGI_FORMAT_R32_FLOAT;
			desc.SampleDesc.Count = 1u;
			desc.Usage = D3D11_USAGE_STAGING;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			for (std::uint32_t i = 0u; i < State::kCpuStagingSlots; ++i) {
				if (FAILED(g_state.device->CreateTexture2D(&desc, nullptr, g_state.cpuStaging[i].put()))) {
					ClearCpuReadbackState(/*a_releaseTextures=*/true);
					return false;
				}
			}
			g_state.cpuStagingW = w;
			g_state.cpuStagingH = h;
			g_state.cpuStagingMip = mip;
			return true;
		}

		void UpdateCpuReadback(
			ID3D11DeviceContext* a_context,
			ID3D11Texture2D* a_currMaxTex,
			std::uint32_t a_max0W,
			std::uint32_t a_max0H,
			std::uint32_t a_renderW,
			std::uint32_t a_renderH,
			const engine::WorldCameraRecord& a_camera) noexcept
		{
			if (!g_state.cpuReadbackEnabled.load(std::memory_order_acquire)) {
				if (g_state.cpuStaging[0])
					ClearCpuReadbackState(/*a_releaseTextures=*/true);
				return;
			}
			if (!a_context || !a_currMaxTex || GetFrameState().HasReset()) {
				ClearCpuReadbackState(/*a_releaseTextures=*/false);
				return;
			}
			if (!EnsureCpuStaging(a_max0W, a_max0H))
				return;

			// Step 1: Non-blocking Map(DO_NOT_WAIT) newest-to-oldest across the 4-slot ring -> 0.000 ms GPU stall!
			// Always publishes the freshest GPU-completed Hi-Z frame (age 1 on low-latency, age 2-3 on Flip/DLSS-G).
			constexpr std::uint32_t kSlots = State::kCpuStagingSlots;
			const std::uint32_t writeIdx = g_state.cpuStagingWriteIdx;
			for (std::uint32_t age = 1u; age < kSlots; ++age) {
				const std::uint32_t readIdx = (writeIdx + kSlots - age) % kSlots;
				auto& readMeta = g_state.cpuStagingMeta[readIdx];
				if (!readMeta.hasData || !g_state.cpuStaging[readIdx])
					continue;
				D3D11_MAPPED_SUBRESOURCE mapped{};
				const HRESULT hr = a_context->Map(g_state.cpuStaging[readIdx].get(), 0u, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
				if (FAILED(hr))
					continue;

				auto snap = std::make_shared<CpuHiZSnapshot>();
				const std::uint32_t w0 = g_state.cpuStagingW;
				const std::uint32_t h0 = g_state.cpuStagingH;
				snap->width = w0;
				snap->height = h0;
				snap->mipShift = readMeta.mipShift;
				snap->activeHalfW = readMeta.activeHalfW;
				snap->activeHalfH = readMeta.activeHalfH;
				snap->viewProj = readMeta.viewProj;
				snap->posAdjust = readMeta.posAdjust;
				snap->camOrigin = readMeta.camOrigin;
				snap->frameCount = readMeta.frameCount;
				snap->level0.resize(static_cast<std::size_t>(w0) * h0);
				const auto* srcBytes = static_cast<const std::uint8_t*>(mapped.pData);
				for (std::uint32_t y = 0u; y < h0; ++y) {
					std::memcpy(
						snap->level0.data() + static_cast<std::size_t>(y) * w0,
						srcBytes + static_cast<std::size_t>(y) * mapped.RowPitch,
						static_cast<std::size_t>(w0) * sizeof(float));
				}
				a_context->Unmap(g_state.cpuStaging[readIdx].get(), 0u);
				// Mark this slot and all strictly older slots consumed so older frames never overwrite newer ones.
				for (std::uint32_t clearAge = age; clearAge < kSlots; ++clearAge) {
					g_state.cpuStagingMeta[(writeIdx + kSlots - clearAge) % kSlots].hasData = false;
				}

				const auto buildMaxLevel = [](const std::vector<float>& a_src, std::uint32_t a_sw, std::uint32_t a_sh,
											   std::vector<float>& a_dst, std::uint32_t& a_dw, std::uint32_t& a_dh) {
					a_dw = (a_sw + 1u) >> 1u;
					a_dh = (a_sh + 1u) >> 1u;
					a_dst.resize(static_cast<std::size_t>(a_dw) * a_dh);
					for (std::uint32_t y = 0u; y < a_dh; ++y) {
						const std::uint32_t sy0 = y << 1u;
						const std::uint32_t sy1 = (std::min)(sy0 + 1u, a_sh - 1u);
						for (std::uint32_t x = 0u; x < a_dw; ++x) {
							const std::uint32_t sx0 = x << 1u;
							const std::uint32_t sx1 = (std::min)(sx0 + 1u, a_sw - 1u);
							const float v00 = a_src[static_cast<std::size_t>(sy0) * a_sw + sx0];
							const float v10 = a_src[static_cast<std::size_t>(sy0) * a_sw + sx1];
							const float v01 = a_src[static_cast<std::size_t>(sy1) * a_sw + sx0];
							const float v11 = a_src[static_cast<std::size_t>(sy1) * a_sw + sx1];
							a_dst[static_cast<std::size_t>(y) * a_dw + x] = (std::max)({ v00, v10, v01, v11 });
						}
					}
				};
				buildMaxLevel(snap->level0, w0, h0, snap->level1, snap->w1, snap->h1);
				buildMaxLevel(snap->level1, snap->w1, snap->h1, snap->level2, snap->w2, snap->h2);
				snap->valid = true;

				std::scoped_lock lock(g_state.cpuSnapshotMutex);
				g_state.publishedCpuSnapshot = std::move(snap);
				break;
			}

			// Step 2: Queue async copy of current frame's coarse MaxDepth mip (~10 KB) into oldest slot writeIdx.
			a_context->CopySubresourceRegion(
				g_state.cpuStaging[writeIdx].get(), 0u, 0u, 0u, 0u,
				a_currMaxTex, g_state.cpuStagingMip, nullptr);
			auto& wm = g_state.cpuStagingMeta[writeIdx];
			wm.viewProj = a_camera.ViewProjectionUnjittered;
			wm.posAdjust = a_camera.PosAdjust;
			wm.camOrigin = engine::CameraWorldOrigin(a_camera);
			wm.activeHalfW = static_cast<float>(a_renderW) * 0.5f;
			wm.activeHalfH = static_cast<float>(a_renderH) * 0.5f;
			wm.frameCount = a_camera.frameCount;
			wm.mipShift = g_state.cpuStagingMip;
			wm.hasData = true;
			g_state.cpuStagingWriteIdx = (writeIdx + 1u) % kSlots;
		}

		void ReleaseTextures() noexcept
		{
			ClearCpuReadbackState(/*a_releaseTextures=*/true);
			g_state.minDepth.Reset();
			g_state.minMip3Staging.reset();
			g_state.maxDepth[0].Reset();
			g_state.maxDepth[1].Reset();
			g_state.maxMip2Staging.reset();
			g_state.allocWidth = 0;
			g_state.allocHeight = 0;
			g_state.activeWidth = 0;
			g_state.activeHeight = 0;
			g_state.activeMax0W = 0;
			g_state.activeMax0H = 0;
			g_state.minBuiltFrame = UINT32_MAX;
			g_state.maxBuiltFrame = UINT32_MAX;
			g_state.prevMaxFrame = UINT32_MAX;
			g_state.hasPrevMax = false;
		}

		bool EnsureResources(std::uint32_t a_outputW, std::uint32_t a_outputH)
		{
			if (!g_state.device || !a_outputW || !a_outputH)
				return false;
			if (!g_state.shadersReady) {
				std::string err;
				if (!CompileShadersInternal(&err)) {
					CS_LOG_EVERY_MS(L, 5000, spdlog::level::err, "SharedHiZ shader compilation failed: {}", err);
					return false;
				}
			}
			if (!g_state.cb) {
				g_state.cb = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<SharedHiZCB>());
				g_state.cb->SetName("SharedHiZ/Constants.CB");
			}

			// Align to 256 so MaxDepth mip 0..7 (half-res 2px .. 256px) has exact power-of-two downsampling.
			const std::uint32_t allocW = AlignUp(a_outputW, SharedHiZ::kAlignment);
			const std::uint32_t allocH = AlignUp(a_outputH, SharedHiZ::kAlignment);
			const std::uint32_t maxAllocW = AlignUp(a_outputW, 256u) >> 1u;
			const std::uint32_t maxAllocH = AlignUp(a_outputH, 256u) >> 1u;

			if (g_state.minDepth.texture && g_state.allocWidth == allocW && g_state.allocHeight == allocH &&
				g_state.maxDepth[0].width == maxAllocW && g_state.maxDepth[0].height == maxAllocH) {
				return true;
			}

			try {
				CreateMipChain(g_state.device, allocW, allocH, SharedHiZ::kMinMipCount, "SharedHiZ/MinDepth", g_state.minDepth);
				g_state.minMip3Staging = CreateComputeTexture(allocW >> 3u, allocH >> 3u, DXGI_FORMAT_R32_FLOAT, "SharedHiZ/MinMip3Staging");

				CreateMipChain(g_state.device, maxAllocW, maxAllocH, SharedHiZ::kMaxMipCount, "SharedHiZ/MaxDepth0", g_state.maxDepth[0], /*a_shareWithD3D12=*/true);
				CreateMipChain(g_state.device, maxAllocW, maxAllocH, SharedHiZ::kMaxMipCount, "SharedHiZ/MaxDepth1", g_state.maxDepth[1], /*a_shareWithD3D12=*/true);
				g_state.maxMip2Staging = CreateComputeTexture(maxAllocW >> 2u, maxAllocH >> 2u, DXGI_FORMAT_R32_FLOAT, "SharedHiZ/MaxMip2Staging");

				g_state.allocWidth = allocW;
				g_state.allocHeight = allocH;
				g_state.currMaxIdx = 0;
				g_state.minBuiltFrame = UINT32_MAX;
				g_state.maxBuiltFrame = UINT32_MAX;
				g_state.prevMaxFrame = UINT32_MAX;
				g_state.hasPrevMax = false;
				L->info("SharedHiZ ready: MinDepth {}x{} (7 mips), MaxDepth {}x{}x2 (8 mips).",
					allocW, allocH, maxAllocW, maxAllocH);
				return true;
			} catch (const std::exception& e) {
				ReleaseTextures();
				CS_LOG_EVERY_MS(L, 5000, spdlog::level::err, "SharedHiZ allocation failed: {}", e.what());
				return false;
			}
		}
	}

	void SharedHiZ::Initialize(ID3D11Device* a_device)
	{
		g_state.device = a_device;
		// Lazy allocation: shaders & textures are created only once enabled.
	}

	void SharedHiZ::Shutdown() noexcept
	{
		g_state.enabled.store(false, std::memory_order_release);
		ReleaseTextures();
		g_state.cb.reset();
		g_state.buildDual03 = nullptr;
		g_state.buildMin46 = nullptr;
		g_state.buildMax37 = nullptr;
		g_state.buildMaxOnly02 = nullptr;
		g_state.shadersReady = false;
		g_state.device = nullptr;
	}

	void SharedHiZ::SetEnabled(bool a_enabled) noexcept
	{
		const bool prev = g_state.enabled.exchange(a_enabled, std::memory_order_acq_rel);
		if (prev && !a_enabled) {
			// Reclaim VRAM immediately when disabled.
			ReleaseTextures();
		}
	}

	bool SharedHiZ::IsEnabled() noexcept
	{
		return g_state.enabled.load(std::memory_order_acquire);
	}

	bool SharedHiZ::ReloadShaders(std::string* a_error)
	{
		if (!g_state.device) {
			if (a_error)
				*a_error = "SharedHiZ device unavailable";
			return false;
		}
		return CompileShadersInternal(a_error);
	}

	void SharedHiZ::UpdateFromCanonicalDepth(
		ID3D11DeviceContext* a_context,
		const engine::WorldCameraRecord& a_camera)
	{
		if (!IsEnabled()) {
			if (g_state.minDepth.texture)
				ReleaseTextures();
			return;
		}
		if (!a_context)
			return;
		if (g_state.minBuiltFrame == a_camera.frameCount)
			return;

		auto* canonicalDepth = GetCanonicalSceneDepthSRV();
		auto* graphicsState = engine::GetGraphicsState();
		if (!canonicalDepth || !graphicsState || !graphicsState->screenWidth || !graphicsState->screenHeight)
			return;

		const auto res = GetRenderResolution();
		const std::uint32_t renderW = res.render.width;
		const std::uint32_t renderH = res.render.height;
		if (!renderW || !renderH)
			return;

		if (!EnsureResources(renderW, renderH))
			return;

		// Rotate MaxDepth ping-pong ring once per frame so previous-frame MaxDepth stays intact until next frame's Phase 1.
		if (g_state.maxBuiltFrame != a_camera.frameCount) {
			const bool reset = GetFrameState().HasReset() ||
			                   (g_state.maxBuiltFrame == UINT32_MAX) ||
			                   (g_state.activeWidth != renderW || g_state.activeHeight != renderH);
			if (!reset) {
				g_state.prevMaxFrame = g_state.maxBuiltFrame;
				g_state.hasPrevMax = true;
				g_state.currMaxIdx = 1u - g_state.currMaxIdx;
			} else {
				g_state.hasPrevMax = false;
				g_state.prevMaxFrame = UINT32_MAX;
			}
		}

		auto& currMax = g_state.maxDepth[g_state.currMaxIdx];
		const std::uint32_t activeMinW = (std::min)(AlignUp(renderW, kAlignment), g_state.allocWidth);
		const std::uint32_t activeMinH = (std::min)(AlignUp(renderH, kAlignment), g_state.allocHeight);
		const std::uint32_t activeMax0W = (std::min)(AlignUp(renderW, 256u) >> 1u, currMax.width);
		const std::uint32_t activeMax0H = (std::min)(AlignUp(renderH, 256u) >> 1u, currMax.height);

		try {
			engine::ComputeOMScope scope(a_context, 2, 8, 1, 0);
			auto* cb = g_state.cb->CB();
			a_context->CSSetConstantBuffers(0, 1, &cb);
			ComputePasses pass(a_context);

			// Dispatch 1: Single read of CanonicalDepth -> MinDepth mip 0..3 + MaxDepth mip 0..2 + staging mips.
			SharedHiZCB data{};
			data.renderDim[0] = renderW;
			data.renderDim[1] = renderH;
			data.allocDim[0] = activeMinW;
			data.allocDim[1] = activeMinH;
			data.passDim[0] = activeMax0W;
			data.passDim[1] = activeMax0H;
			data.flags = kFlagWriteMin;
			g_state.cb->Update(data);

			const std::uint32_t dispatch0W = (std::max)(activeMinW, activeMax0W << 1u);
			const std::uint32_t dispatch0H = (std::max)(activeMinH, activeMax0H << 1u);
			pass.Run(
				g_state.buildDual03.get(),
				{ canonicalDepth },
				{ g_state.minDepth.uavs[0].get(), g_state.minDepth.uavs[1].get(),
					g_state.minDepth.uavs[2].get(), g_state.minDepth.uavs[3].get(),
					g_state.minMip3Staging->uav.get(),
					currMax.uavs[0].get(), currMax.uavs[1].get(), currMax.uavs[2].get() },
				dispatch0W, dispatch0H, 8, "SharedHiZ::Dual03");

			// Copy MaxDepth mip 2 to staging so Max37 reads cleanly with zero D3D11 SRV/UAV hazard.
			a_context->CopySubresourceRegion(
				g_state.maxMip2Staging->resource.get(), 0, 0, 0, 0,
				currMax.Resource(), 2, nullptr);

			// Dispatch 2: MinDepth mip 4..6 (for SSR 1:1 reuse).
			data.passDim[0] = activeMinW >> 3u;
			data.passDim[1] = activeMinH >> 3u;
			g_state.cb->Update(data);
			pass.Run(
				g_state.buildMin46.get(),
				{ g_state.minMip3Staging->srv.get() },
				{ g_state.minDepth.uavs[4].get(), g_state.minDepth.uavs[5].get(), g_state.minDepth.uavs[6].get() },
				activeMinW >> 3u, activeMinH >> 3u, 8, "SharedHiZ::Min46");

			// Dispatch 3: MaxDepth mip 3..7 (16px..256px blocks for Cluster + LLF light occlusion culling).
			data.passDim[0] = activeMax0W >> 2u;
			data.passDim[1] = activeMax0H >> 2u;
			g_state.cb->Update(data);
			pass.Run(
				g_state.buildMax37.get(),
				{ g_state.maxMip2Staging->srv.get() },
				{ currMax.uavs[3].get(), currMax.uavs[4].get(), currMax.uavs[5].get(),
					currMax.uavs[6].get(), currMax.uavs[7].get() },
				activeMax0W >> 2u, activeMax0H >> 2u, 32, "SharedHiZ::Max37");

			g_state.activeWidth = renderW;
			g_state.activeHeight = renderH;
			g_state.activeMax0W = activeMax0W;
			g_state.activeMax0H = activeMax0H;
			g_state.minBuiltFrame = a_camera.frameCount;
			g_state.maxBuiltFrame = a_camera.frameCount;

			UpdateCpuReadback(
				a_context,
				currMax.Resource(),
				currMax.width,
				currMax.height,
				renderW,
				renderH,
				a_camera);
		} catch (const std::exception& e) {
			CS_LOG_EVERY_MS(L, 2000, spdlog::level::err, "SharedHiZ update failed: {}", e.what());
		}
	}

	bool SharedHiZ::BuildMidFrameMaxFromSceneDepth(
		ID3D11DeviceContext* a_context,
		ID3D11ShaderResourceView* a_rawSceneDepthSRV,
		std::uint32_t a_renderWidth,
		std::uint32_t a_renderHeight)
	{
		if (!IsEnabled() || !a_context || !a_rawSceneDepthSRV || !a_renderWidth || !a_renderHeight)
			return false;
		auto* graphicsState = engine::GetGraphicsState();
		if (!graphicsState || !graphicsState->screenWidth || !graphicsState->screenHeight)
			return false;
		if (!EnsureResources(a_renderWidth, a_renderHeight))
			return false;

		// Rotate MaxDepth ring on the first build of this frame so previous-frame MaxDepth stays untouched for Phase 1.
		const std::uint32_t frame = graphicsState->frameCount;
		if (g_state.maxBuiltFrame != frame) {
			const bool reset = GetFrameState().HasReset() ||
			                   (g_state.maxBuiltFrame == UINT32_MAX) ||
			                   (g_state.activeWidth != a_renderWidth || g_state.activeHeight != a_renderHeight);
			if (!reset) {
				g_state.prevMaxFrame = g_state.maxBuiltFrame;
				g_state.hasPrevMax = true;
				g_state.currMaxIdx = 1u - g_state.currMaxIdx;
			} else {
				g_state.hasPrevMax = false;
				g_state.prevMaxFrame = UINT32_MAX;
			}
		}

		auto& currMax = g_state.maxDepth[g_state.currMaxIdx];
		const std::uint32_t activeMax0W = (std::min)(AlignUp(a_renderWidth, 256u) >> 1u, currMax.width);
		const std::uint32_t activeMax0H = (std::min)(AlignUp(a_renderHeight, 256u) >> 1u, currMax.height);

		try {
			engine::ComputeOMScope scope(a_context, 2, 6, 1, 0);
			auto* cb = g_state.cb->CB();
			a_context->CSSetConstantBuffers(0, 1, &cb);
			ComputePasses pass(a_context);

			SharedHiZCB data{};
			data.renderDim[0] = a_renderWidth;
			data.renderDim[1] = a_renderHeight;
			data.allocDim[0] = activeMax0W << 1u;
			data.allocDim[1] = activeMax0H << 1u;
			data.passDim[0] = activeMax0W;
			data.passDim[1] = activeMax0H;
			data.flags = kFlagRawSegmentedDepth;
			g_state.cb->Update(data);

			pass.Run(
				g_state.buildMaxOnly02.get(),
				{ a_rawSceneDepthSRV },
				{ currMax.uavs[0].get(), currMax.uavs[1].get(), currMax.uavs[2].get(),
					g_state.maxMip2Staging->uav.get() },
				activeMax0W << 1u, activeMax0H << 1u, 8, "SharedHiZ::MidMax02");

			data.passDim[0] = activeMax0W >> 2u;
			data.passDim[1] = activeMax0H >> 2u;
			g_state.cb->Update(data);
			pass.Run(
				g_state.buildMax37.get(),
				{ g_state.maxMip2Staging->srv.get() },
				{ currMax.uavs[3].get(), currMax.uavs[4].get(), currMax.uavs[5].get(),
					currMax.uavs[6].get(), currMax.uavs[7].get() },
				activeMax0W >> 2u, activeMax0H >> 2u, 32, "SharedHiZ::MidMax37");

			g_state.activeWidth = a_renderWidth;
			g_state.activeHeight = a_renderHeight;
			g_state.activeMax0W = activeMax0W;
			g_state.activeMax0H = activeMax0H;
			g_state.maxBuiltFrame = frame;
			return true;
		} catch (const std::exception& e) {
			CS_LOG_EVERY_MS(L, 2000, spdlog::level::err, "SharedHiZ mid-frame build failed: {}", e.what());
			return false;
		}
	}

	ID3D11ShaderResourceView* SharedHiZ::GetMinDepthSRV(std::uint32_t a_frameCount) noexcept
	{
		if (!IsEnabled() || !g_state.minDepth.texture || g_state.minBuiltFrame != a_frameCount)
			return nullptr;
		return g_state.minDepth.texture->srv.get();
	}

	ID3D11ShaderResourceView* SharedHiZ::GetCurrentMaxDepthSRV() noexcept
	{
		if (!IsEnabled() || g_state.maxBuiltFrame == UINT32_MAX)
			return nullptr;
		return g_state.maxDepth[g_state.currMaxIdx].SRV();
	}

	d3d12::SharedChannelTexture* SharedHiZ::GetCurrentMaxDepthChannel() noexcept
	{
		if (!IsEnabled() || g_state.maxBuiltFrame == UINT32_MAX)
			return nullptr;
		return g_state.maxDepth[g_state.currMaxIdx].sharedChannel.get();
	}

	ID3D11ShaderResourceView* SharedHiZ::GetPreviousMaxDepthSRV() noexcept
	{
		if (!IsEnabled() || !g_state.hasPrevMax)
			return nullptr;
		const std::uint32_t prevIdx = 1u - g_state.currMaxIdx;
		return g_state.maxDepth[prevIdx].SRV();
	}

	bool SharedHiZ::HasPreviousMaxDepth() noexcept
	{
		return GetPreviousMaxDepthSRV() != nullptr;
	}

	void SharedHiZ::SetCpuReadbackEnabled(bool a_enabled) noexcept
	{
		const bool prev = g_state.cpuReadbackEnabled.exchange(a_enabled, std::memory_order_acq_rel);
		if (prev && !a_enabled) {
			ClearCpuReadbackState(/*a_releaseTextures=*/false);
		}
	}

	std::shared_ptr<const CpuHiZSnapshot> SharedHiZ::GetCpuHiZSnapshot() noexcept
	{
		std::scoped_lock lock(g_state.cpuSnapshotMutex);
		return g_state.publishedCpuSnapshot;
	}

	SharedHiZ::Info SharedHiZ::GetInfo() noexcept
	{
		return {
			.allocWidth = g_state.allocWidth,
			.allocHeight = g_state.allocHeight,
			.activeWidth = g_state.activeWidth,
			.activeHeight = g_state.activeHeight,
			.maxMip0Width = g_state.activeMax0W ? g_state.activeMax0W : g_state.maxDepth[0].width,
			.maxMip0Height = g_state.activeMax0H ? g_state.activeMax0H : g_state.maxDepth[0].height,
			.minBuiltFrame = g_state.minBuiltFrame,
			.maxBuiltFrame = g_state.maxBuiltFrame,
			.prevMaxFrame = g_state.prevMaxFrame,
			.hasPrevMax = g_state.hasPrevMax
		};
	}
}
