#include "Render/Scene/ClusterGeometryPool.h"

#include "Log.h"
#include "LogThrottle.h"
#include "Render/Annotation.h"
#include "Render/Engine.h"
#include "Render/Occlusion/OccluderBatch.h"
#include "Render/Occlusion/OccluderRecordTable.h"
#include "Render/Occlusion/OccluderScene.h"
#include "Render/Scene/SharedHiZ.h"
#include "Render/ScopedContextState.h"
#include "Utils/CSBuffer.h"
#include "Utils/CSUtil.h"
#include "Utils/ShaderCompile.h"

#include <d3d11.h>
#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <vector>

namespace cs::engine
{
	namespace
	{
		auto* L = cs::log::Get("cs.render.scene.clusterpool");

		constexpr const wchar_t* kBuildBoundsPath = L"Data\\Shaders\\FO4\\Scene\\ClusterBuildBoundsCS.hlsl";
		constexpr const wchar_t* kCullPath = L"Data\\Shaders\\FO4\\Scene\\ClusterCullCS.hlsl";
		constexpr const wchar_t* kGeomVSPath = L"Data\\Shaders\\FO4\\Scene\\ClusterGeometryVS.hlsl";
		constexpr const wchar_t* kGeomAlphaPSPath = L"Data\\Shaders\\FO4\\Scene\\ClusterGeometryAlphaPS.hlsl";

		constexpr std::uint32_t kArgsHeaderWords = 4u;
		constexpr std::uint32_t kArgsWords = kArgsHeaderWords + kMaxBatchGroups * 4u;
		constexpr std::uint32_t kHeapCount = 8u;
		constexpr std::uint32_t kAlphaRecordSlot = 11u;
		constexpr std::uint32_t kHeapColorSlot = 20u;
		constexpr std::uint32_t kVsSrvCount = kHeapColorSlot + kHeapCount;
		constexpr auto kAlphaFilter = RE::BSGraphics::TextureFilterMode::kAniso;

		struct alignas(16) BuildParamsCB
		{
			std::uint32_t dirtyCount = 0;
			std::uint32_t jobOffset = 0;
			std::uint32_t pad[2]{};
		};
		static_assert(sizeof(BuildParamsCB) == 16);

		struct BuildJob
		{
			std::uint32_t clusterIndex = 0;
			std::uint32_t recordSlot = 0;
			std::uint32_t firstIndexAndCount = 0;
			std::uint32_t groupAndFlags = 0;
		};
		static_assert(sizeof(BuildJob) == 16);

		struct alignas(16) ClusterMetaGpu
		{
			float boundSphere[4]{};
			std::uint32_t packedCone = 0;
			std::uint32_t recordSlot = 0;
			std::uint32_t firstIndexAndCount = 0;
			std::uint32_t groupAndFlags = 0;
		};
		static_assert(sizeof(ClusterMetaGpu) == 32);

		struct alignas(16) ClusterCullCB
		{
			DirectX::XMFLOAT4X4 cullViewProj{};
			DirectX::XMFLOAT4 frustumPlanes[6]{};
			DirectX::XMFLOAT4 cameraPos{};
			DirectX::XMFLOAT4 hiZParams{};
			std::uint32_t counts[4]{};
			float shadowParams[4]{};
			DirectX::XMFLOAT4 eyeWorldPos{};
		};
		static_assert(sizeof(ClusterCullCB) == 240);

		struct alignas(16) PassCameraCB
		{
			DirectX::XMFLOAT4X4 cameraMatrix{};
			DirectX::XMFLOAT4 cameraPosAdjust{};
		};
		static_assert(sizeof(PassCameraCB) == 80);

		struct SlotSpan
		{
			std::uint32_t firstCluster = 0;
			std::uint32_t clusterCount = 0;
			std::uint32_t group = 0;
			std::uint32_t alphaBoundIndex = UINT32_MAX;
			std::uint8_t flags = 0;
		};

		struct AlphaLeafBound
		{
			std::uint32_t slot = 0;
			std::uint32_t group = 0;
			RE::NiBound bound{};
		};

		struct GpuResources
		{
			winrt::com_ptr<ID3DDeviceContextState> state;

			winrt::com_ptr<ID3D11ComputeShader> buildBoundsCS;
			winrt::com_ptr<ID3D11ComputeShader> cullPhase1CS;
			winrt::com_ptr<ID3D11ComputeShader> finalizePhase2CS;
			winrt::com_ptr<ID3D11ComputeShader> cullPhase2CS;
			winrt::com_ptr<ID3D11ComputeShader> cullOrthoShadowCS;

			// [shadowProj][merge][alpha]
			std::array<std::array<std::array<winrt::com_ptr<ID3D11VertexShader>, 2>, 2>, 2> vs;
			winrt::com_ptr<ID3D11PixelShader> alphaPS;

			winrt::com_ptr<ID3D11RasterizerState> zCullBackRS;
			winrt::com_ptr<ID3D11RasterizerState> zCullNoneRS;
			winrt::com_ptr<ID3D11RasterizerState> shadowCullBackRS;
			winrt::com_ptr<ID3D11RasterizerState> shadowCullNoneRS;
			winrt::com_ptr<ID3D11DepthStencilState> depthLessEqual;

			std::unique_ptr<buffer::ConstantBuffer> buildCB;
			std::unique_ptr<buffer::ConstantBuffer> cullCB;
			std::unique_ptr<buffer::ConstantBuffer> drawCB;
			std::unique_ptr<buffer::ConstantBuffer> cameraCB;

			std::unique_ptr<buffer::StructuredBuffer> clusterBuffer;
			std::uint32_t clusterCapacity = 0;

			std::unique_ptr<buffer::StructuredBuffer> jobBuffer;
			std::uint32_t jobCapacity = 0;

			std::unique_ptr<buffer::StructuredBuffer> groupBase;
			std::unique_ptr<buffer::StructuredBuffer> visibleChunks;
			std::uint32_t chunkCapacity = 0;

			std::unique_ptr<buffer::StructuredBuffer> candidates;
			std::uint32_t candidateCapacity = 0;

			winrt::com_ptr<ID3D11Buffer> drawArgs;
			winrt::com_ptr<ID3D11UnorderedAccessView> drawArgsUAV;

			winrt::com_ptr<ID3D11Buffer> phase2DispatchArgs;
			winrt::com_ptr<ID3D11UnorderedAccessView> phase2DispatchArgsUAV;

			// Separate 1-uint StructuredBuffer holding Phase 2 candidate count so phase2DispatchArgs is NEVER
			// simultaneously bound as UAV while used by DispatchIndirect (eliminates D3D11 resource hazard).
			std::unique_ptr<buffer::StructuredBuffer> phase2Meta;
		};

		struct PoolState
		{
			ID3D11Device* device = nullptr;
			std::unique_ptr<GpuResources> gpu;

			// CPU cluster span allocator (1 span per OccluderRecordTable slot).
			std::vector<SlotSpan> slotSpans;
			std::map<std::uint32_t, std::uint32_t> freeSpans;
			std::uint32_t highWater = 0;
			std::uint32_t allocated = 0;
			std::vector<std::uint32_t> groupClusterCounts;
			// Compact per-leaf bounds for alpha-test shadow casters so empty alpha groups issue 0 indirect draws.
			std::vector<AlphaLeafBound> alphaLeafBounds;

			std::vector<BuildJob> pendingJobs;
			std::uint32_t boundsBuiltTotal = 0;
			std::atomic<std::uint32_t> zPrepassDraws{ 0 };
			std::atomic<std::uint32_t> sunShadowDraws{ 0 };
			std::atomic<std::uint32_t> lastZPrepassDraws{ 0 };
			std::atomic<std::uint32_t> lastSunShadowDraws{ 0 };
			bool acceptingUpdates = false;
			bool shadersFailed = false;
		};

		void RemoveAlphaLeafBound(PoolState& a_st, SlotSpan& a_span) noexcept
		{
			const std::uint32_t idx = a_span.alphaBoundIndex;
			if (idx == UINT32_MAX || idx >= a_st.alphaLeafBounds.size()) {
				a_span.alphaBoundIndex = UINT32_MAX;
				return;
			}
			const std::uint32_t lastIdx = static_cast<std::uint32_t>(a_st.alphaLeafBounds.size() - 1u);
			if (idx != lastIdx) {
				const auto moved = a_st.alphaLeafBounds[lastIdx];
				a_st.alphaLeafBounds[idx] = moved;
				if (moved.slot < a_st.slotSpans.size())
					a_st.slotSpans[moved.slot].alphaBoundIndex = idx;
			}
			a_st.alphaLeafBounds.pop_back();
			a_span.alphaBoundIndex = UINT32_MAX;
		}

		PoolState& GetState()
		{
			static auto* st = new PoolState;
			return *st;
		}

		[[nodiscard]] std::uint32_t AllocateClusters(PoolState& a_st, std::uint32_t a_count)
		{
			if (a_count == 0u)
				return 0u;
			for (auto it = a_st.freeSpans.begin(); it != a_st.freeSpans.end(); ++it) {
				if (it->second < a_count)
					continue;
				const std::uint32_t first = it->first;
				const std::uint32_t rem = it->second - a_count;
				a_st.freeSpans.erase(it);
				if (rem)
					a_st.freeSpans.emplace(first + a_count, rem);
				a_st.allocated += a_count;
				a_st.highWater = (std::max)(a_st.highWater, first + a_count);
				return first;
			}
			if (a_st.highWater + a_count > ClusterGeometryPool::kMaxClusterCapacity)
				return UINT32_MAX;
			const std::uint32_t first = a_st.highWater;
			a_st.highWater += a_count;
			a_st.allocated += a_count;
			return first;
		}

		void FreeClusters(PoolState& a_st, std::uint32_t a_first, std::uint32_t a_count)
		{
			if (a_count == 0u)
				return;
			a_st.allocated = (a_st.allocated >= a_count) ? (a_st.allocated - a_count) : 0u;
			auto next = a_st.freeSpans.lower_bound(a_first);
			if (next != a_st.freeSpans.begin()) {
				auto prev = std::prev(next);
				if (prev->first + prev->second == a_first) {
					a_first = prev->first;
					a_count += prev->second;
					a_st.freeSpans.erase(prev);
				}
			}
			if (next != a_st.freeSpans.end() && a_first + a_count == next->first) {
				a_count += next->second;
				a_st.freeSpans.erase(next);
			}
			a_st.freeSpans.emplace(a_first, a_count);
		}

		[[nodiscard]] bool CompileShaders(GpuResources& a_gpu, std::string* a_error)
		{
			auto build = util::CompileShaderAs<ID3D11ComputeShader>(kBuildBoundsPath, {}, "main");
			auto p1 = util::CompileShaderAs<ID3D11ComputeShader>(kCullPath, {}, "CS_CullPerspectivePhase1");
			auto fin = util::CompileShaderAs<ID3D11ComputeShader>(kCullPath, {}, "CS_FinalizePhase2Args");
			auto p2 = util::CompileShaderAs<ID3D11ComputeShader>(kCullPath, {}, "CS_CullPerspectivePhase2");
			auto sh = util::CompileShaderAs<ID3D11ComputeShader>(kCullPath, {}, "CS_CullOrthoShadow");
			auto alphaPS = util::CompileShaderAs<ID3D11PixelShader>(kGeomAlphaPSPath, {}, "main");
			if (!build || !p1 || !fin || !p2 || !sh || !alphaPS) {
				if (a_error)
					*a_error = "ClusterGeometryPool compute/alpha shader compilation failed";
				return false;
			}
			std::array<std::array<std::array<winrt::com_ptr<ID3D11VertexShader>, 2>, 2>, 2> vs{};
			for (std::size_t shadow = 0; shadow < 2; ++shadow) {
				for (std::size_t merge = 0; merge < 2; ++merge) {
					for (std::size_t alpha = 0; alpha < 2; ++alpha) {
						util::ShaderDefines defs;
						if (shadow)
							defs.emplace_back("SHADOW_PROJECTION", "1");
						if (merge)
							defs.emplace_back("MERGE_INSTANCED", "1");
						if (alpha)
							defs.emplace_back("ALPHA_TEST", "1");
						vs[shadow][merge][alpha] = util::CompileShaderAs<ID3D11VertexShader>(kGeomVSPath, defs, "main");
						if (!vs[shadow][merge][alpha]) {
							if (a_error)
								*a_error = "ClusterGeometryVS compilation failed";
							return false;
						}
					}
				}
			}

			a_gpu.buildBoundsCS = std::move(build);
			a_gpu.cullPhase1CS = std::move(p1);
			a_gpu.finalizePhase2CS = std::move(fin);
			a_gpu.cullPhase2CS = std::move(p2);
			a_gpu.cullOrthoShadowCS = std::move(sh);
			a_gpu.alphaPS = std::move(alphaPS);
			a_gpu.vs = std::move(vs);
			return true;
		}

		[[nodiscard]] bool EnsureGpuResources(PoolState& a_st)
		{
			if (a_st.gpu)
				return true;
			if (a_st.shadersFailed || !a_st.device)
				return false;

			auto gpu = std::make_unique<GpuResources>();
			std::string err;
			if (!CompileShaders(*gpu, &err)) {
				a_st.shadersFailed = true;
				L->error("ClusterGeometryPool shader init failed: {}", err);
				return false;
			}

			try {
				gpu->state = render::CreateContextState(a_st.device);

				D3D11_RASTERIZER_DESC rs{};
				rs.FillMode = D3D11_FILL_SOLID;
				rs.FrontCounterClockwise = TRUE;
				rs.DepthClipEnable = TRUE;
				rs.CullMode = D3D11_CULL_BACK;
				DX::ThrowIfFailed(a_st.device->CreateRasterizerState(&rs, gpu->zCullBackRS.put()));
				rs.CullMode = D3D11_CULL_NONE;
				DX::ThrowIfFailed(a_st.device->CreateRasterizerState(&rs, gpu->zCullNoneRS.put()));

				// Sun shadows: match FO4 Utility shadow pancaking (DepthClipEnable = FALSE) + mild slope bias + scissor clipping.
				rs.DepthClipEnable = FALSE;
				rs.ScissorEnable = TRUE;
				rs.DepthBias = 2;
				rs.SlopeScaledDepthBias = 1.5f;
				rs.DepthBiasClamp = 0.0f;
				rs.CullMode = D3D11_CULL_BACK;
				DX::ThrowIfFailed(a_st.device->CreateRasterizerState(&rs, gpu->shadowCullBackRS.put()));
				rs.CullMode = D3D11_CULL_NONE;
				DX::ThrowIfFailed(a_st.device->CreateRasterizerState(&rs, gpu->shadowCullNoneRS.put()));

				D3D11_DEPTH_STENCIL_DESC ds{};
				ds.DepthEnable = TRUE;
				ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
				ds.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
				DX::ThrowIfFailed(a_st.device->CreateDepthStencilState(&ds, gpu->depthLessEqual.put()));

				gpu->buildCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<BuildParamsCB>(false));
				gpu->cullCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<ClusterCullCB>(false));
				gpu->drawCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc(16, false));
				gpu->cameraCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<PassCameraCB>(false));
				gpu->buildCB->SetName("ClusterPool/Build.CB");
				gpu->cullCB->SetName("ClusterPool/Cull.CB");
				gpu->drawCB->SetName("ClusterPool/Draw.CB");
				gpu->cameraCB->SetName("ClusterPool/Camera.CB");

				// Persistent ClusterMeta StructuredBuffer (initial 262,144 * 32 B = 8 MiB).
				D3D11_BUFFER_DESC cDesc{};
				cDesc.ByteWidth = ClusterGeometryPool::kInitialClusterCapacity * sizeof(ClusterMetaGpu);
				cDesc.Usage = D3D11_USAGE_DEFAULT;
				cDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				cDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
				cDesc.StructureByteStride = sizeof(ClusterMetaGpu);
				gpu->clusterBuffer = std::make_unique<buffer::StructuredBuffer>(cDesc, ClusterGeometryPool::kInitialClusterCapacity);
				gpu->clusterBuffer->CreateSRV();
				gpu->clusterBuffer->CreateUAV();
				gpu->clusterBuffer->SetName("ClusterPool/ClusterMeta");
				gpu->clusterCapacity = ClusterGeometryPool::kInitialClusterCapacity;

				D3D11_BUFFER_DESC gDesc{};
				gDesc.ByteWidth = kMaxBatchGroups * sizeof(std::uint32_t);
				gDesc.Usage = D3D11_USAGE_DEFAULT;
				gDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				gDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
				gDesc.StructureByteStride = sizeof(std::uint32_t);
				gpu->groupBase = std::make_unique<buffer::StructuredBuffer>(gDesc, kMaxBatchGroups);
				gpu->groupBase->CreateSRV();
				gpu->groupBase->SetName("ClusterPool/GroupBase");

				D3D11_BUFFER_DESC argsDesc{};
				argsDesc.ByteWidth = kArgsWords * sizeof(std::uint32_t);
				argsDesc.Usage = D3D11_USAGE_DEFAULT;
				argsDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
				argsDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
				DX::ThrowIfFailed(a_st.device->CreateBuffer(&argsDesc, nullptr, gpu->drawArgs.put()));
				render::annotation::SetName(gpu->drawArgs.get(), "ClusterPool/DrawArgs");
				D3D11_UNORDERED_ACCESS_VIEW_DESC argsUav{};
				argsUav.Format = DXGI_FORMAT_R32_TYPELESS;
				argsUav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				argsUav.Buffer = { .FirstElement = 0, .NumElements = kArgsWords, .Flags = D3D11_BUFFER_UAV_FLAG_RAW };
				DX::ThrowIfFailed(a_st.device->CreateUnorderedAccessView(gpu->drawArgs.get(), &argsUav, gpu->drawArgsUAV.put()));

				D3D11_BUFFER_DESC p2Desc{};
				p2Desc.ByteWidth = 16u;  // uint3 dispatchArgs (12 B) + 4 B pad
				p2Desc.Usage = D3D11_USAGE_DEFAULT;
				p2Desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
				p2Desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
				DX::ThrowIfFailed(a_st.device->CreateBuffer(&p2Desc, nullptr, gpu->phase2DispatchArgs.put()));
				render::annotation::SetName(gpu->phase2DispatchArgs.get(), "ClusterPool/Phase2DispatchArgs");
				D3D11_UNORDERED_ACCESS_VIEW_DESC p2Uav{};
				p2Uav.Format = DXGI_FORMAT_R32_TYPELESS;
				p2Uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				p2Uav.Buffer = { .FirstElement = 0, .NumElements = 4, .Flags = D3D11_BUFFER_UAV_FLAG_RAW };
				DX::ThrowIfFailed(a_st.device->CreateUnorderedAccessView(gpu->phase2DispatchArgs.get(), &p2Uav, gpu->phase2DispatchArgsUAV.put()));

				D3D11_BUFFER_DESC metaDesc{};
				metaDesc.ByteWidth = sizeof(std::uint32_t);
				metaDesc.Usage = D3D11_USAGE_DEFAULT;
				metaDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				metaDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
				metaDesc.StructureByteStride = sizeof(std::uint32_t);
				gpu->phase2Meta = std::make_unique<buffer::StructuredBuffer>(metaDesc, 1u);
				gpu->phase2Meta->CreateSRV();
				gpu->phase2Meta->CreateUAV();
				gpu->phase2Meta->SetName("ClusterPool/Phase2Meta");

				a_st.gpu = std::move(gpu);
				L->info("ClusterGeometryPool ready: initial capacity {} clusters ({} MiB).",
					ClusterGeometryPool::kInitialClusterCapacity,
					(ClusterGeometryPool::kInitialClusterCapacity * sizeof(ClusterMetaGpu)) >> 20);
				return true;
			} catch (const std::exception& e) {
				L->error("ClusterGeometryPool GPU init failed: {}", e.what());
				return false;
			}
		}

		void EnsureClusterCapacity(PoolState& a_st, ID3D11DeviceContext* a_context, std::uint32_t a_needed)
		{
			auto& gpu = *a_st.gpu;
			if (a_needed <= gpu.clusterCapacity)
				return;
			const std::uint32_t nextCap = (std::min)(ClusterGeometryPool::kMaxClusterCapacity,
				(std::max)(gpu.clusterCapacity * 2u, std::bit_ceil(a_needed)));
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = nextCap * sizeof(ClusterMetaGpu);
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			desc.StructureByteStride = sizeof(ClusterMetaGpu);
			auto nextBuf = std::make_unique<buffer::StructuredBuffer>(desc, nextCap);
			nextBuf->CreateSRV();
			nextBuf->CreateUAV();
			nextBuf->SetName("ClusterPool/ClusterMeta");
			if (gpu.clusterBuffer && a_context) {
				const D3D11_BOX box{ 0, 0, 0, gpu.clusterCapacity * static_cast<UINT>(sizeof(ClusterMetaGpu)), 1, 1 };
				a_context->CopySubresourceRegion(nextBuf->Resource(), 0, 0, 0, 0, gpu.clusterBuffer->Resource(), 0, &box);
			}
			gpu.clusterBuffer = std::move(nextBuf);
			gpu.clusterCapacity = nextCap;
		}

		void EnsureDynamicScratch(GpuResources& a_gpu, std::uint32_t a_chunks, std::uint32_t a_candidates)
		{
			if (!a_gpu.visibleChunks || a_gpu.chunkCapacity < a_chunks) {
				const std::uint32_t cap = (std::max)(4096u, std::bit_ceil(a_chunks));
				D3D11_BUFFER_DESC desc{};
				desc.ByteWidth = cap * sizeof(std::uint32_t) * 2u;
				desc.Usage = D3D11_USAGE_DEFAULT;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
				desc.StructureByteStride = sizeof(std::uint32_t) * 2u;
				a_gpu.visibleChunks = std::make_unique<buffer::StructuredBuffer>(desc, cap);
				a_gpu.visibleChunks->CreateSRV();
				a_gpu.visibleChunks->CreateUAV();
				a_gpu.visibleChunks->SetName("ClusterPool/VisibleChunks");
				a_gpu.chunkCapacity = cap;
			}
			if (a_candidates > 0u && (!a_gpu.candidates || a_gpu.candidateCapacity < a_candidates)) {
				const std::uint32_t cap = (std::max)(4096u, std::bit_ceil(a_candidates));
				D3D11_BUFFER_DESC desc{};
				desc.ByteWidth = cap * sizeof(std::uint32_t);
				desc.Usage = D3D11_USAGE_DEFAULT;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
				desc.StructureByteStride = sizeof(std::uint32_t);
				a_gpu.candidates = std::make_unique<buffer::StructuredBuffer>(desc, cap);
				a_gpu.candidates->CreateSRV();
				a_gpu.candidates->CreateUAV();
				a_gpu.candidates->SetName("ClusterPool/Candidates");
				a_gpu.candidateCapacity = cap;
			}
		}

		// Extracts 6 inward-pointing normalized world-space frustum planes from a transposed (row-vector-on-right)
		// view-projection matrix relative to a_origin.
		void ExtractWorldFrustumPlanes(
			const DirectX::XMFLOAT4X4& a_viewProjT,
			const DirectX::XMFLOAT4& a_origin,
			DirectX::XMFLOAT4 (&a_planes)[6]) noexcept
		{
			// Clip = M * relWorld => row 0..3 of a_viewProjT produce x, y, z, w.
			const auto& m = a_viewProjT.m;
			auto makePlane = [&](float a, float b, float c, float d) -> DirectX::XMFLOAT4 {
				const float len = std::sqrt(a * a + b * b + c * c);
				const float inv = len > 1e-8f ? (1.0f / len) : 1.0f;
				const float nx = a * inv;
				const float ny = b * inv;
				const float nz = c * inv;
				// Shift from camera-relative to absolute world space: dot(n, p - origin) + d*inv = dot(n, p) + (d*inv - dot(n, origin)).
				const float nw = d * inv - (nx * a_origin.x + ny * a_origin.y + nz * a_origin.z);
				return { nx, ny, nz, nw };
			};
			// Left:  w + x >= 0
			a_planes[0] = makePlane(m[3][0] + m[0][0], m[3][1] + m[0][1], m[3][2] + m[0][2], m[3][3] + m[0][3]);
			// Right: w - x >= 0
			a_planes[1] = makePlane(m[3][0] - m[0][0], m[3][1] - m[0][1], m[3][2] - m[0][2], m[3][3] - m[0][3]);
			// Bottom: w + y >= 0
			a_planes[2] = makePlane(m[3][0] + m[1][0], m[3][1] + m[1][1], m[3][2] + m[1][2], m[3][3] + m[1][3]);
			// Top:   w - y >= 0
			a_planes[3] = makePlane(m[3][0] - m[1][0], m[3][1] - m[1][1], m[3][2] - m[1][2], m[3][3] - m[1][3]);
			// Near (D3D11 Standard-Z z >= 0): z >= 0
			a_planes[4] = makePlane(m[2][0], m[2][1], m[2][2], m[2][3]);
			// Far (D3D11 Standard-Z z <= w): w - z >= 0
			a_planes[5] = makePlane(m[3][0] - m[2][0], m[3][1] - m[2][1], m[3][2] - m[2][2], m[3][3] - m[2][3]);
		}

		void BindCommonVsViews(
			ID3D11DeviceContext* a_context,
			GpuResources& a_gpu,
			OccluderRecordTable& a_table)
		{
			ID3D11ShaderResourceView* rawHeaps[8]{};
			ID3D11ShaderResourceView* colorHeaps[8]{};
			BindOccluderHeaps(rawHeaps, colorHeaps);

			std::array<ID3D11ShaderResourceView*, kVsSrvCount> views{};
			for (std::uint32_t i = 0; i < kHeapCount; ++i) {
				views[i] = rawHeaps[i];
				views[kHeapColorSlot + i] = colorHeaps[i];
			}
			views[8] = GetOccluderInstancePoolSRV();
			views[9] = a_gpu.visibleChunks->SRV();
			views[10] = a_table.RecordView();
			views[kAlphaRecordSlot] = a_table.AlphaView();
			a_context->VSSetShaderResources(0u, static_cast<UINT>(views.size()), views.data());
		}
	}

	void ClusterGeometryPool::Initialize(ID3D11Device* a_device)
	{
		GetState().device = a_device;
		StaticSceneRegistry::SetCallbacks(
			&ClusterGeometryPool::OnSlotUpsert,
			&ClusterGeometryPool::OnSlotRelease,
			&ClusterGeometryPool::OnSceneClear);
	}

	void ClusterGeometryPool::Shutdown() noexcept
	{
		StaticSceneRegistry::SetCallbacks({}, {}, {});
		ReleaseGpuResources();
		GetState().device = nullptr;
	}

	void ClusterGeometryPool::SetAcceptingUpdates(bool a_accept) noexcept
	{
		GetState().acceptingUpdates = a_accept;
	}

	void ClusterGeometryPool::ReleaseGpuResources() noexcept
	{
		auto& st = GetState();
		st.acceptingUpdates = false;
		st.gpu.reset();
		st.shadersFailed = false;
		OnSceneClear();
	}

	bool ClusterGeometryPool::ReloadShaders(std::string* a_error)
	{
		auto& st = GetState();
		st.shadersFailed = false;
		if (!st.gpu)
			return EnsureGpuResources(st);
		return CompileShaders(*st.gpu, a_error);
	}

	void ClusterGeometryPool::OnSlotUpsert(const StaticSlotNotification& a_info)
	{
		auto& st = GetState();
		if (!st.acceptingUpdates)
			return;
		if (a_info.slot >= st.slotSpans.size())
			st.slotSpans.resize(static_cast<std::size_t>(a_info.slot) + 1u);

		auto& span = st.slotSpans[a_info.slot];
		const std::uint32_t needed = (a_info.indexCount + kIndicesPerCluster - 1u) / kIndicesPerCluster;
		if (needed == 0u) {
			OnSlotRelease(a_info.slot);
			return;
		}

		// Reuse existing cluster span if count matches; otherwise emit clear jobs for old span, free and reallocate.
		if (span.clusterCount != needed) {
			if (span.clusterCount > 0u) {
				for (std::uint32_t c = 0u; c < span.clusterCount; ++c) {
					st.pendingJobs.push_back({ .clusterIndex = span.firstCluster + c,
						.recordSlot = 0u,
						.firstIndexAndCount = 0u,
						.groupAndFlags = 0u });
				}
				if (span.group < st.groupClusterCounts.size())
					st.groupClusterCounts[span.group] -= span.clusterCount;
				FreeClusters(st, span.firstCluster, span.clusterCount);
			}
			const std::uint32_t first = AllocateClusters(st, needed);
			if (first == UINT32_MAX) {
				RemoveAlphaLeafBound(st, span);
				span = {};
				return;
			}
			span.firstCluster = first;
			span.clusterCount = needed;
			if (a_info.group >= st.groupClusterCounts.size())
				st.groupClusterCounts.resize(a_info.group + 1u, 0u);
			st.groupClusterCounts[a_info.group] += needed;
		} else if (span.group != a_info.group) {
			if (span.group < st.groupClusterCounts.size())
				st.groupClusterCounts[span.group] -= span.clusterCount;
			if (a_info.group >= st.groupClusterCounts.size())
				st.groupClusterCounts.resize(a_info.group + 1u, 0u);
			st.groupClusterCounts[a_info.group] += needed;
		}
		span.group = a_info.group;
		span.flags = a_info.flags;
		if ((a_info.flags & (kStaticFlagAlphaTest | kStaticFlagCastShadows)) == (kStaticFlagAlphaTest | kStaticFlagCastShadows)) {
			if (span.alphaBoundIndex != UINT32_MAX && span.alphaBoundIndex < st.alphaLeafBounds.size()) {
				st.alphaLeafBounds[span.alphaBoundIndex] = { a_info.slot, a_info.group, a_info.worldBound };
			} else {
				span.alphaBoundIndex = static_cast<std::uint32_t>(st.alphaLeafBounds.size());
				st.alphaLeafBounds.push_back({ a_info.slot, a_info.group, a_info.worldBound });
			}
		} else {
			RemoveAlphaLeafBound(st, span);
		}

		const std::uint32_t groupAndFlags = (a_info.group & 0xFFFu) | (static_cast<std::uint32_t>(a_info.flags) << 12u);
		for (std::uint32_t c = 0u; c < needed; ++c) {
			const std::uint32_t firstIdx = c * kIndicesPerCluster;
			const std::uint32_t rem = (std::min)(kIndicesPerCluster, a_info.indexCount - firstIdx);
			st.pendingJobs.push_back({ .clusterIndex = span.firstCluster + c,
				.recordSlot = a_info.slot,
				.firstIndexAndCount = (firstIdx & 0xFFFFFFu) | ((rem & 0xFFu) << 24u),
				.groupAndFlags = groupAndFlags });
		}
	}

	void ClusterGeometryPool::OnSlotRelease(std::uint32_t a_slot)
	{
		auto& st = GetState();
		if (!st.acceptingUpdates)
			return;
		if (a_slot >= st.slotSpans.size())
			return;
		auto& span = st.slotSpans[a_slot];
		if (span.clusterCount == 0u)
			return;
		for (std::uint32_t c = 0u; c < span.clusterCount; ++c) {
			st.pendingJobs.push_back({ .clusterIndex = span.firstCluster + c,
				.recordSlot = 0u,
				.firstIndexAndCount = 0u,
				.groupAndFlags = 0u });
		}
		if (span.group < st.groupClusterCounts.size())
			st.groupClusterCounts[span.group] -= span.clusterCount;
		RemoveAlphaLeafBound(st, span);
		FreeClusters(st, span.firstCluster, span.clusterCount);
		span = {};
	}

	void ClusterGeometryPool::OnSceneClear()
	{
		auto& st = GetState();
		st.slotSpans.clear();
		st.freeSpans.clear();
		st.groupClusterCounts.clear();
		st.alphaLeafBounds.clear();
		st.pendingJobs.clear();
		st.highWater = 0;
		st.allocated = 0;
	}

	bool ClusterGeometryPool::FlushDirtyClusters(ID3D11DeviceContext* a_context)
	{
		auto& st = GetState();
		if (!a_context || !OccluderBatchReady())
			return false;
		auto* table = GetOccluderSceneRecordTable();
		if (!table || !table->Used())
			return false;
		if (!EnsureGpuResources(st))
			return false;

		FlushOccluderInstancePool(a_context);
		table->Flush(a_context);
		StaticSceneRegistry::FlushActiveMask(a_context);

		if (st.highWater == 0u)
			return false;

		EnsureClusterCapacity(st, a_context, st.highWater);

		if (!st.pendingJobs.empty()) {
			// Deduplicate by clusterIndex (last write wins) so release+reuse in the same frame has zero GPU UAV race.
			std::vector<BuildJob> uniqueJobs;
			uniqueJobs.reserve(st.pendingJobs.size());
			std::vector<std::uint64_t> seen((static_cast<std::size_t>(st.highWater) + 63u) / 64u, 0ull);
			for (std::size_t i = st.pendingJobs.size(); i-- > 0u;) {
				const auto& job = st.pendingJobs[i];
				if (job.clusterIndex >= st.highWater)
					continue;
				const std::size_t word = job.clusterIndex >> 6u;
				const std::uint64_t bit = 1ull << (job.clusterIndex & 63u);
				if ((seen[word] & bit) != 0ull)
					continue;
				seen[word] |= bit;
				uniqueJobs.push_back(job);
			}
			st.pendingJobs.clear();

			if (!uniqueJobs.empty()) {
				auto& gpu = *st.gpu;
				const auto jobCount = static_cast<std::uint32_t>(uniqueJobs.size());
				if (!gpu.jobBuffer || gpu.jobCapacity < jobCount) {
					const std::uint32_t cap = (std::max)(4096u, std::bit_ceil(jobCount));
					D3D11_BUFFER_DESC desc{};
					desc.ByteWidth = cap * sizeof(BuildJob);
					desc.Usage = D3D11_USAGE_DYNAMIC;
					desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
					desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
					desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
					desc.StructureByteStride = sizeof(BuildJob);
					gpu.jobBuffer = std::make_unique<buffer::StructuredBuffer>(desc, cap);
					gpu.jobBuffer->CreateSRV();
					gpu.jobBuffer->SetName("ClusterPool/BuildJobs");
					gpu.jobCapacity = cap;
				}
				gpu.jobBuffer->Update(uniqueJobs.data(), uniqueJobs.size() * sizeof(BuildJob));

				const render::annotation::ScopedEvent ev("ClusterPool::BuildBounds");
				const render::ScopedContextState scope(a_context, gpu.state.get());
				if (scope.IsActive()) {
					ID3D11ShaderResourceView* rawHeaps[8]{};
					ID3D11ShaderResourceView* colorHeaps[8]{};
					BindOccluderHeaps(rawHeaps, colorHeaps);
					ID3D11ShaderResourceView* srvs[11]{
						rawHeaps[0], rawHeaps[1], rawHeaps[2], rawHeaps[3],
						rawHeaps[4], rawHeaps[5], rawHeaps[6], rawHeaps[7],
						GetOccluderInstancePoolSRV(), table->RecordView(), gpu.jobBuffer->SRV()
					};
					auto* uav = gpu.clusterBuffer->UAV();
					auto* cbuf = gpu.buildCB->CB();
					a_context->CSSetShader(gpu.buildBoundsCS.get(), nullptr, 0);
					a_context->CSSetConstantBuffers(0, 1, &cbuf);
					a_context->CSSetShaderResources(0, 11, srvs);
					a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
					// Dispatch in chunks of <= 65,535 groups so cold Boston loads (>65k clusters) never truncate.
					for (std::uint32_t offset = 0u; offset < jobCount; offset += 65535u) {
						const std::uint32_t chunk = (std::min)(jobCount - offset, 65535u);
						const BuildParamsCB cb{ .dirtyCount = jobCount, .jobOffset = offset };
						gpu.buildCB->Update(cb);
						a_context->Dispatch(chunk, 1u, 1u);
					}
					ID3D11UnorderedAccessView* none = nullptr;
					a_context->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
				}
				st.boundsBuiltTotal += jobCount;
			}
		}
		return true;
	}

	void ClusterGeometryPool::DrawZPrepassTwoPhase(
		ID3D11DeviceContext* a_context,
		const WorldCameraRecord& a_camera,
		ID3D11DepthStencilView* a_sceneDSV,
		ID3D11ShaderResourceView* a_rawSceneDepthSRV,
		std::uint32_t a_renderWidth,
		std::uint32_t a_renderHeight,
		bool a_useTwoPhaseHiZ)
	{
		if (!a_context || !a_sceneDSV || !a_renderWidth || !a_renderHeight)
			return;
		if (!FlushDirtyClusters(a_context))
			return;

		auto& st = GetState();
		auto* table = GetOccluderSceneRecordTable();
		auto* maskSRV = StaticSceneRegistry::ActiveMaskSRV();
		if (!table || !maskSRV || !st.gpu || st.highWater == 0u)
			return;

		// Z-Prepass draws plain opaque single/two-sided groups 0 and 1.
		constexpr std::uint32_t kZGroups = 2u;
		std::array<std::uint32_t, kZGroups> groupBase{};
		std::uint32_t totalChunks = 0u;
		for (std::uint32_t g = 0u; g < kZGroups; ++g) {
			groupBase[g] = totalChunks;
			if (g < st.groupClusterCounts.size())
				totalChunks += st.groupClusterCounts[g];
		}
		if (totalChunks == 0u)
			return;

		auto& gpu = *st.gpu;
		EnsureDynamicScratch(gpu, totalChunks, totalChunks);

		const D3D11_BOX baseBox{ 0u, 0u, 0u, kZGroups * static_cast<UINT>(sizeof(std::uint32_t)), 1u, 1u };
		a_context->UpdateSubresource(gpu.groupBase->Resource(), 0u, &baseBox, groupBase.data(), 0u, 0u);

		auto clearDrawArgs = [&]() {
			std::array<std::uint32_t, kArgsHeaderWords + kZGroups * 4u> args{};
			for (std::uint32_t g = 0u; g < kZGroups; ++g)
				args[kArgsHeaderWords + g * 4u] = kIndicesPerCluster;
			const D3D11_BOX box{ 0u, 0u, 0u, static_cast<UINT>(args.size() * sizeof(std::uint32_t)), 1u, 1u };
			a_context->UpdateSubresource(gpu.drawArgs.get(), 0u, &box, args.data(), 0u, 0u);
		};

		// Transpose ViewProjection for HLSL mul(M, relWorld).
		DirectX::XMFLOAT4X4 currVPT{};
		DirectX::XMStoreFloat4x4(&currVPT, DirectX::XMMatrixTranspose(DirectX::XMLoadFloat4x4(&a_camera.ViewProjection)));
		DirectX::XMFLOAT4X4 prevVPT{};
		DirectX::XMStoreFloat4x4(&prevVPT, DirectX::XMMatrixTranspose(DirectX::XMLoadFloat4x4(&a_camera.PreviousViewProjectionUnjittered)));

		const auto depthParams = GetCameraDepthParameters(a_camera);
		auto* prevHiZ = a_useTwoPhaseHiZ ? render::SharedHiZ::GetPreviousMaxDepthSRV() : nullptr;
		const auto hizInfo = render::SharedHiZ::GetInfo();
		const bool doTwoPhase = (prevHiZ != nullptr && a_rawSceneDepthSRV != nullptr && hizInfo.maxMip0Width > 0u && hizInfo.maxMip0Height > 0u);

		const render::annotation::ScopedEvent ev("SceneEngine::ZPrepassTwoPhase");
		const render::ScopedContextState scope(a_context, gpu.state.get());
		if (!scope.IsActive())
			return;

		// --- Phase 1 Cull (against previous-frame SharedHiZMax if available) ---
		clearDrawArgs();
		ClusterCullCB cull{};
		cull.cullViewProj = doTwoPhase ? prevVPT : currVPT;
		ExtractWorldFrustumPlanes(currVPT, a_camera.PosAdjust, cull.frustumPlanes);
		cull.cameraPos = doTwoPhase ?
		                     DirectX::XMFLOAT4{ a_camera.PreviousPosAdjust.x, a_camera.PreviousPosAdjust.y, a_camera.PreviousPosAdjust.z, depthParams.y } :
		                     DirectX::XMFLOAT4{ a_camera.PosAdjust.x, a_camera.PosAdjust.y, a_camera.PosAdjust.z, depthParams.y };
		cull.hiZParams = {
			static_cast<float>(a_renderWidth) * 0.5f,
			static_cast<float>(a_renderHeight) * 0.5f,
			static_cast<float>(hizInfo.maxMip0Width),
			static_cast<float>(hizInfo.maxMip0Height)
		};
		cull.counts[0] = st.highWater;
		const auto eyeOrigin = CameraWorldOrigin(a_camera);
		cull.counts[1] = kStaticFlagZPrepassEligible;
		cull.counts[2] = kStaticFlagAlphaTest | kStaticFlagMergeInstanced;
		cull.counts[3] = (doTwoPhase ? 1u : 0u) | 2u;  // bit 1 = exact backface normal-cone culling
		cull.shadowParams[0] = 0.0f;
		cull.shadowParams[1] = 2e-4f;
		cull.shadowParams[2] = 4.0f;
		cull.shadowParams[3] = static_cast<float>(kZGroups);
		cull.eyeWorldPos = { eyeOrigin.x, eyeOrigin.y, eyeOrigin.z, 0.0f };
		gpu.cullCB->Update(cull);

		{
			ID3D11ShaderResourceView* srvs[4]{ gpu.clusterBuffer->SRV(), maskSRV, gpu.groupBase->SRV(), prevHiZ };
			ID3D11UnorderedAccessView* uavs[3]{ gpu.drawArgsUAV.get(), gpu.visibleChunks->UAV(), gpu.candidates->UAV() };
			auto* cb = gpu.cullCB->CB();
			a_context->CSSetShader(gpu.cullPhase1CS.get(), nullptr, 0);
			a_context->CSSetConstantBuffers(0, 1, &cb);
			a_context->CSSetShaderResources(0, 4, srvs);
			a_context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
			a_context->Dispatch((st.highWater + 63u) / 64u, 1u, 1u);
			ID3D11UnorderedAccessView* const none[3]{};
			a_context->CSSetUnorderedAccessViews(0, 3, none, nullptr);
		}

		// --- Phase 1 Depth Draw into FO4 World Z-Prepass Viewport (MinDepth = 0.01f, MaxDepth = 1.0f) ---
		PassCameraCB camCB{};
		camCB.cameraMatrix = currVPT;
		camCB.cameraPosAdjust = a_camera.PosAdjust;
		gpu.cameraCB->Update(camCB);

		const D3D11_VIEWPORT vp{
			0.0f, 0.0f,
			static_cast<float>(a_renderWidth), static_cast<float>(a_renderHeight),
			0.01f, 1.0f
		};

		auto drawOpaquePlain = [&]() {
			BindCommonVsViews(a_context, gpu, *table);
			ID3D11Buffer* cbs[2]{ gpu.drawCB->CB(), gpu.cameraCB->CB() };
			a_context->VSSetConstantBuffers(0, 2, cbs);
			a_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			a_context->PSSetShader(nullptr, nullptr, 0);
			a_context->RSSetViewports(1, &vp);
			a_context->OMSetDepthStencilState(gpu.depthLessEqual.get(), 0);
			a_context->OMSetRenderTargets(0, nullptr, a_sceneDSV);

			for (std::uint32_t g = 0u; g < kZGroups; ++g) {
				if (g >= st.groupClusterCounts.size() || st.groupClusterCounts[g] == 0u)
					continue;
				const std::uint32_t dc[4]{ groupBase[g], 0u, 0u, 0u };
				gpu.drawCB->Update(dc, sizeof(dc));
				a_context->VSSetShader(gpu.vs[0][0][0].get(), nullptr, 0);
				a_context->RSSetState((g & 1u) ? gpu.zCullNoneRS.get() : gpu.zCullBackRS.get());
				a_context->DrawInstancedIndirect(gpu.drawArgs.get(), (kArgsHeaderWords + g * 4u) * sizeof(std::uint32_t));
				st.zPrepassDraws.fetch_add(1u, std::memory_order_relaxed);
			}
			a_context->OMSetRenderTargets(0, nullptr, nullptr);
		};

		drawOpaquePlain();

		// --- Phase 2: Build mid-frame MaxDepth from Phase 1 depth, re-test rejected candidates, draw disoccluded clusters ---
		if (doTwoPhase) {
			// Finalize Phase 2 DispatchIndirect args + separate Phase2Meta SRV/UAV from Phase 1's candidate counter.
			{
				ID3D11UnorderedAccessView* uavs[5]{
					gpu.drawArgsUAV.get(), nullptr, nullptr, gpu.phase2DispatchArgsUAV.get(), gpu.phase2Meta->UAV()
				};
				a_context->CSSetShader(gpu.finalizePhase2CS.get(), nullptr, 0);
				a_context->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);
				a_context->Dispatch(1u, 1u, 1u);
				ID3D11UnorderedAccessView* const none[5]{};
				a_context->CSSetUnorderedAccessViews(0, 5, none, nullptr);
			}

			if (render::SharedHiZ::BuildMidFrameMaxFromSceneDepth(a_context, a_rawSceneDepthSRV, a_renderWidth, a_renderHeight)) {
				auto* currHiZ = render::SharedHiZ::GetCurrentMaxDepthSRV();
				const auto currInfo = render::SharedHiZ::GetInfo();
				if (currHiZ && currInfo.maxMip0Width > 0u && currInfo.maxMip0Height > 0u) {
					clearDrawArgs();
					cull.cullViewProj = currVPT;
					cull.cameraPos = { a_camera.PosAdjust.x, a_camera.PosAdjust.y, a_camera.PosAdjust.z, depthParams.y };
					cull.hiZParams = {
						static_cast<float>(a_renderWidth) * 0.5f,
						static_cast<float>(a_renderHeight) * 0.5f,
						static_cast<float>(currInfo.maxMip0Width),
						static_cast<float>(currInfo.maxMip0Height)
					};
					cull.counts[3] = 1u;
					gpu.cullCB->Update(cull);

					ID3D11ShaderResourceView* srvs[6]{
						gpu.clusterBuffer->SRV(), maskSRV, gpu.groupBase->SRV(), currHiZ, gpu.candidates->SRV(), gpu.phase2Meta->SRV()
					};
					ID3D11UnorderedAccessView* uavs[2]{
						gpu.drawArgsUAV.get(), gpu.visibleChunks->UAV()
					};
					auto* cb = gpu.cullCB->CB();
					a_context->CSSetShader(gpu.cullPhase2CS.get(), nullptr, 0);
					a_context->CSSetConstantBuffers(0, 1, &cb);
					a_context->CSSetShaderResources(0, 6, srvs);
					a_context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
					a_context->DispatchIndirect(gpu.phase2DispatchArgs.get(), 0u);
					ID3D11UnorderedAccessView* const none[2]{};
					a_context->CSSetUnorderedAccessViews(0, 2, none, nullptr);

					drawOpaquePlain();
				}
			}
		}
	}

	void ClusterGeometryPool::DrawSunShadowCascade(
		ID3D11DeviceContext* a_context,
		ID3D11DepthStencilView* a_targetDSV,
		std::uint32_t a_targetWidth,
		std::uint32_t a_targetHeight,
		const DirectX::XMFLOAT4X4& a_worldToShadow,
		const std::array<std::int32_t, 4>& a_engineViewport,
		float a_minClusterRadius,
		bool a_includeAlpha)
	{
		if (!a_context || !a_targetDSV || !a_targetWidth || !a_targetHeight)
			return;
		if (!FlushDirtyClusters(a_context))
			return;

		auto& st = GetState();
		auto* table = GetOccluderSceneRecordTable();
		auto* maskSRV = StaticSceneRegistry::ActiveMaskSRV();
		if (!table || !maskSRV || !st.gpu || st.highWater == 0u)
			return;

		const auto groups = static_cast<std::uint32_t>(st.groupClusterCounts.size());
		if (groups == 0u)
			return;
		std::vector<std::uint32_t> groupBase(groups, 0u);
		std::uint32_t totalChunks = 0u;
		for (std::uint32_t g = 0u; g < groups; ++g) {
			groupBase[g] = totalChunks;
			totalChunks += st.groupClusterCounts[g];
		}
		if (totalChunks == 0u)
			return;

		auto& gpu = *st.gpu;
		EnsureDynamicScratch(gpu, totalChunks, 0u);

		const D3D11_BOX baseBox{ 0u, 0u, 0u, groups * static_cast<UINT>(sizeof(std::uint32_t)), 1u, 1u };
		a_context->UpdateSubresource(gpu.groupBase->Resource(), 0u, &baseBox, groupBase.data(), 0u, 0u);

		std::vector<std::uint32_t> args(kArgsHeaderWords + groups * 4u, 0u);
		for (std::uint32_t g = 0u; g < groups; ++g)
			args[kArgsHeaderWords + g * 4u] = kIndicesPerCluster;
		const D3D11_BOX argsBox{ 0u, 0u, 0u, static_cast<UINT>(args.size() * sizeof(std::uint32_t)), 1u, 1u };
		a_context->UpdateSubresource(gpu.drawArgs.get(), 0u, &argsBox, args.data(), 0u, 0u);

		ClusterCullCB cull{};
		// Copy raw row-vector FO4 worldToShadow directly (HLSL mul(float4(world, 1), row_major CullViewProj)).
		cull.cullViewProj = a_worldToShadow;
		cull.counts[0] = st.highWater;
		cull.counts[1] = kStaticFlagCastShadows;
		cull.counts[2] = a_includeAlpha ? 0u : kStaticFlagAlphaTest;
		cull.counts[3] = 0u;
		cull.shadowParams[0] = a_minClusterRadius;
		cull.shadowParams[1] = 0.0f;
		cull.shadowParams[2] = 4.0f;
		cull.shadowParams[3] = static_cast<float>(groups);
		gpu.cullCB->Update(cull);

		const render::annotation::ScopedEvent ev("SceneEngine::SunShadowCascade");
		const render::ScopedContextState scope(a_context, gpu.state.get());
		if (!scope.IsActive())
			return;

		{
			ID3D11ShaderResourceView* srvs[3]{ gpu.clusterBuffer->SRV(), maskSRV, gpu.groupBase->SRV() };
			ID3D11UnorderedAccessView* uavs[2]{ gpu.drawArgsUAV.get(), gpu.visibleChunks->UAV() };
			auto* cb = gpu.cullCB->CB();
			a_context->CSSetShader(gpu.cullOrthoShadowCS.get(), nullptr, 0);
			a_context->CSSetConstantBuffers(0, 1, &cb);
			a_context->CSSetShaderResources(0, 3, srvs);
			a_context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
			a_context->Dispatch((st.highWater + 63u) / 64u, 1u, 1u);
			ID3D11UnorderedAccessView* const none[2]{};
			a_context->CSSetUnorderedAccessViews(0, 2, none, nullptr);
		}

		PassCameraCB camCB{};
		camCB.cameraMatrix = a_worldToShadow;
		gpu.cameraCB->Update(camCB);

		BindCommonVsViews(a_context, gpu, *table);
		ID3D11Buffer* cbs[2]{ gpu.drawCB->CB(), gpu.cameraCB->CB() };
		a_context->VSSetConstantBuffers(0, 2, cbs);
		a_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		a_context->PSSetShader(nullptr, nullptr, 0);
		const D3D11_VIEWPORT vp{
			0.0f, 0.0f,
			static_cast<float>(a_targetWidth), static_cast<float>(a_targetHeight),
			0.0f, 1.0f
		};
		a_context->RSSetViewports(1, &vp);
		// Convert FO4 bottom-up shadow viewport {left, right, top, bottom} to D3D11 top-down scissor rect.
		const auto [u0, u1] = std::minmax(a_engineViewport[0], a_engineViewport[1]);
		const auto [y0, y1] = std::minmax(a_engineViewport[2], a_engineViewport[3]);
		const auto targetW = static_cast<LONG>(a_targetWidth);
		const auto targetH = static_cast<LONG>(a_targetHeight);
		D3D11_RECT scissor{ 0, 0, targetW, targetH };
		if (u1 > u0 && y1 > y0) {
			scissor.left = std::clamp<LONG>(u0, 0, targetW);
			scissor.right = std::clamp<LONG>(u1, scissor.left, targetW);
			scissor.top = std::clamp<LONG>(targetH - y1, 0, targetH);
			scissor.bottom = std::clamp<LONG>(targetH - y0, scissor.top, targetH);
		}
		a_context->RSSetScissorRects(1, &scissor);
		a_context->OMSetDepthStencilState(gpu.depthLessEqual.get(), 0);
		a_context->OMSetRenderTargets(0, nullptr, a_targetDSV);

		auto drawGroup = [&](std::uint32_t a_group, bool a_merge, bool a_alpha, bool a_twoSided) {
			const std::uint32_t dc[4]{ groupBase[a_group], 0u, 0u, 0u };
			gpu.drawCB->Update(dc, sizeof(dc));
			a_context->VSSetShader(gpu.vs[1][a_merge ? 1 : 0][a_alpha ? 1 : 0].get(), nullptr, 0);
			a_context->RSSetState((a_twoSided ? gpu.shadowCullNoneRS : gpu.shadowCullBackRS).get());
			a_context->DrawInstancedIndirect(gpu.drawArgs.get(), (kArgsHeaderWords + a_group * 4u) * sizeof(std::uint32_t));
			st.sunShadowDraws.fetch_add(1u, std::memory_order_relaxed);
		};

		// Depth-only opaque clusters (groups 0..3: plain/merge x single/two-sided).
		for (std::uint32_t g = 0u; g < (std::min)(groups, kOpaqueGroupCount); ++g) {
			if (st.groupClusterCounts[g] == 0u)
				continue;
			const auto cls = g / 2u;
			drawGroup(g, cls == static_cast<std::uint32_t>(BatchClass::kMergeInstanced), false, (g & 1u) != 0u);
		}

		// Alpha-tested cutout clusters (per diffuse texture group).
		if (a_includeAlpha) {
			const auto alphaGroups = GetOccluderSceneAlphaGroups();
			if (!alphaGroups.empty() && !st.alphaLeafBounds.empty()) {
				// Tight per-leaf CPU cascade pre-cull (~15 us) so groups with 0 leaves in this cascade issue 0 indirect draws!
				std::vector<std::uint8_t> groupActive(groups, 0u);
				const auto& m = a_worldToShadow;
				const float colX = std::sqrt(m._11 * m._11 + m._21 * m._21 + m._31 * m._31);
				const float colY = std::sqrt(m._12 * m._12 + m._22 * m._22 + m._32 * m._32);
				const float colZ = std::sqrt(m._13 * m._13 + m._23 * m._23 + m._33 * m._33);
				for (const auto& leaf : st.alphaLeafBounds) {
					if (leaf.group >= groups || groupActive[leaf.group])
						continue;
					const float rawR = leaf.bound.fRadius;
					if (rawR <= a_minClusterRadius)
						continue;
					const float cx = leaf.bound.center.x, cy = leaf.bound.center.y, cz = leaf.bound.center.z;
					const float r = rawR * 1.02f + 4.0f;
					const float u = cx * m._11 + cy * m._21 + cz * m._31 + m._41;
					const float v = cx * m._12 + cy * m._22 + cz * m._32 + m._42;
					const float z = cx * m._13 + cy * m._23 + cz * m._33 + m._43;
					if (u + r * colX < 0.0f || u - r * colX > 1.0f ||
						v + r * colY < 0.0f || v - r * colY > 1.0f ||
						z - r * colZ > 1.0f) {
						continue;
					}
					groupActive[leaf.group] = 1u;
				}

				a_context->PSSetShader(gpu.alphaPS.get(), nullptr, 0);
				auto& samplers = RE::BSGraphics::GetSamplerStateTable();
				for (const auto& ag : alphaGroups) {
					if (ag.id >= groups || !groupActive[ag.id] || st.groupClusterCounts[ag.id] == 0u)
						continue;
					const auto& key = ag.key;
					if (!key.texture || !key.texture->srView)
						continue;

					auto* view = reinterpret_cast<ID3D11ShaderResourceView*>(key.texture->srView);
					auto* sampler = reinterpret_cast<ID3D11SamplerState*>(
						samplers[std::to_underlying(key.address)][std::to_underlying(kAlphaFilter)][std::min<std::uint32_t>(key.texture->minLOD, 15u)]);
					a_context->PSSetShaderResources(0, 1, &view);
					a_context->PSSetSamplers(0, 1, &sampler);
					drawGroup(ag.id, key.merge, true, key.twoSided);
				}
			}
		}

		a_context->OMSetRenderTargets(0, nullptr, nullptr);
	}

	void ClusterGeometryPool::ResetFrameCounters() noexcept
	{
		auto& st = GetState();
		st.lastZPrepassDraws.store(st.zPrepassDraws.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
		st.lastSunShadowDraws.store(st.sunShadowDraws.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
	}

	ClusterPoolStats ClusterGeometryPool::GetStats() noexcept
	{
		const auto& st = GetState();
		return {
			.allocatedClusters = st.allocated,
			.capacityClusters = st.gpu ? st.gpu->clusterCapacity : 0u,
			.boundsBuiltTotal = st.boundsBuiltTotal,
			.zPrepassDraws = (std::max)(st.zPrepassDraws.load(std::memory_order_relaxed), st.lastZPrepassDraws.load(std::memory_order_relaxed)),
			.sunShadowDraws = (std::max)(st.sunShadowDraws.load(std::memory_order_relaxed), st.lastSunShadowDraws.load(std::memory_order_relaxed))
		};
	}

	ID3D11ShaderResourceView* ClusterGeometryPool::GetClusterMetaSRV() noexcept
	{
		const auto& st = GetState();
		return (st.gpu && st.gpu->clusterBuffer) ? st.gpu->clusterBuffer->SRV() : nullptr;
	}

	std::uint32_t ClusterGeometryPool::GetClusterHighWater() noexcept
	{
		return GetState().highWater;
	}

	std::uint32_t ClusterGeometryPool::GetSlotClusterCount(std::uint32_t a_slot) noexcept
	{
		const auto& st = GetState();
		return a_slot < st.slotSpans.size() ? st.slotSpans[a_slot].clusterCount : 0u;
	}
}
