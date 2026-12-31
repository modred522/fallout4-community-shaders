#include "GBufferBatchPass.h"

#include "Log.h"
#include "PbrMaterialRegistry.h"
#include "Render/Annotation.h"
#include "Render/Engine.h"
#include "Render/Occlusion/OccluderBatch.h"
#include "Render/Occlusion/OccluderRecordTable.h"
#include "Render/Occlusion/OccluderScene.h"
#include "Render/PrepassExtraTargets.h"
#include "Render/Scene/ClusterGeometryPool.h"
#include "Render/Scene/SharedHiZ.h"
#include "Render/Scene/StaticSceneRegistry.h"
#include "Render/ScopedContextState.h"
#include "Render/SharedData.h"
#include "Render/SubstrateSlots.h"
#include "Utils/CSBuffer.h"
#include "Utils/CSUtil.h"
#include "Utils/ShaderCompile.h"
#include "Utils/ShaderDefines.h"
#include "World/Weather/Core.h"

#include <DirectXMath.h>
#include <d3d11_1.h>
#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <memory>
#include <vector>

namespace cs::features::scene_engine
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.sceneengine.gbuffer");

		constexpr const wchar_t* kCullCSPath = L"Data\\Shaders\\FO4\\Scene\\ClusterCullCS.hlsl";
		constexpr const wchar_t* kGBufferShaderPath = L"Data\\Shaders\\FO4\\SceneEngine\\ClusterGBuffer.hlsl";

		constexpr std::uint32_t kArgsHeaderWords = 4u;
		constexpr std::uint32_t kArgsWords = kArgsHeaderWords + MaterialBucketPool::kMaxBuckets * 4u;
		constexpr std::uint32_t kHeapCount = 8u;
		constexpr std::uint32_t kSlotRecordSlot = 11u;
		constexpr std::uint32_t kHeapColorSlot = 20u;
		constexpr std::uint32_t kVsSrvCount = kHeapColorSlot + kHeapCount;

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

		struct alignas(16) GBufferCameraCB
		{
			DirectX::XMFLOAT4X4 worldToClip{};
			DirectX::XMFLOAT4X4 worldToView{};
			DirectX::XMFLOAT4X4 unjitteredWorldToClip{};
			DirectX::XMFLOAT4X4 previousWorldToClip{};
			DirectX::XMFLOAT4X4 viewToWorld{};
			DirectX::XMFLOAT4 posAdjust{};
			DirectX::XMFLOAT4 previousPosAdjust{};
			DirectX::XMFLOAT4 wetnessAndFlags{};
		};
		static_assert(sizeof(GBufferCameraCB) == 368);

		void ExtractWorldFrustumPlanes(
			const DirectX::XMFLOAT4X4& a_viewProjT,
			const DirectX::XMFLOAT4& a_origin,
			DirectX::XMFLOAT4 (&a_planes)[6]) noexcept
		{
			const auto& m = a_viewProjT.m;
			auto makePlane = [&](float a, float b, float c, float d) -> DirectX::XMFLOAT4 {
				const float len = std::sqrt(a * a + b * b + c * c);
				const float inv = len > 1e-8f ? (1.0f / len) : 1.0f;
				const float nx = a * inv;
				const float ny = b * inv;
				const float nz = c * inv;
				const float nw = d * inv - (nx * a_origin.x + ny * a_origin.y + nz * a_origin.z);
				return { nx, ny, nz, nw };
			};
			a_planes[0] = makePlane(m[3][0] + m[0][0], m[3][1] + m[0][1], m[3][2] + m[0][2], m[3][3] + m[0][3]);
			a_planes[1] = makePlane(m[3][0] - m[0][0], m[3][1] - m[0][1], m[3][2] - m[0][2], m[3][3] - m[0][3]);
			a_planes[2] = makePlane(m[3][0] + m[1][0], m[3][1] + m[1][1], m[3][2] + m[1][2], m[3][3] + m[1][3]);
			a_planes[3] = makePlane(m[3][0] - m[1][0], m[3][1] - m[1][1], m[3][2] - m[1][2], m[3][3] - m[1][3]);
			a_planes[4] = makePlane(m[2][0], m[2][1], m[2][2], m[2][3]);
			a_planes[5] = makePlane(m[3][0] - m[2][0], m[3][1] - m[2][1], m[3][2] - m[2][2], m[3][3] - m[2][3]);
		}

		[[nodiscard]] bool SphereOutsideFrustum(const DirectX::XMFLOAT4 (&a_planes)[6], const RE::NiBound& a_bound) noexcept
		{
			const float r = a_bound.fRadius * 1.02f + 4.0f;
			const float cx = a_bound.center.x;
			const float cy = a_bound.center.y;
			const float cz = a_bound.center.z;
			for (const auto& p : a_planes) {
				if (p.x * cx + p.y * cy + p.z * cz + p.w + r < 0.0f)
					return true;
			}
			return false;
		}

		[[nodiscard]] bool AabbOutsideFrustum(
			const DirectX::XMFLOAT4 (&a_planes)[6],
			const float (&a_min)[3],
			const float (&a_max)[3]) noexcept
		{
			for (const auto& p : a_planes) {
				const float px = p.x >= 0.0f ? a_max[0] : a_min[0];
				const float py = p.y >= 0.0f ? a_max[1] : a_min[1];
				const float pz = p.z >= 0.0f ? a_max[2] : a_min[2];
				if (p.x * px + p.y * py + p.z * pz + p.w < 0.0f)
					return true;
			}
			return false;
		}

		// 256-byte (16 float4) alignment required by ID3D11DeviceContext1::VSSetConstantBuffers1.
		constexpr std::uint32_t kDrawRingStrideBytes = 256u;
		constexpr std::uint32_t kDrawRingStrideWords = kDrawRingStrideBytes / sizeof(std::uint32_t);
		constexpr UINT kDrawRingConstantsPerSlot = 16u;
	}

	struct GBufferBatchPass::Impl
	{
		ID3D11Device* device = nullptr;
		bool ready = false;
		bool shadersFailed = false;

		winrt::com_ptr<ID3DDeviceContextState> state;
		winrt::com_ptr<ID3D11ComputeShader> cullGBufferCS;
		// VS: [merge][alpha]
		std::array<std::array<winrt::com_ptr<ID3D11VertexShader>, 2>, 2> vs;
		// PS L1 (Texture2D): [alpha][glow][gradient]
		std::array<std::array<std::array<winrt::com_ptr<ID3D11PixelShader>, 2>, 2>, 2> psL1;
		// PS L2 (Texture2DArray, non-glow, non-gradient): [alpha]
		std::array<winrt::com_ptr<ID3D11PixelShader>, 2> psL2;

		winrt::com_ptr<ID3D11RasterizerState> cullBackRS;
		winrt::com_ptr<ID3D11RasterizerState> cullNoneRS;
		winrt::com_ptr<ID3D11DepthStencilState> depthLessEqual;
		winrt::com_ptr<ID3D11DepthStencilState> depthReadOnlyLessEqual;

		std::unique_ptr<buffer::ConstantBuffer> cullCB;
		std::unique_ptr<buffer::ConstantBuffer> drawCB;
		winrt::com_ptr<ID3D11Buffer> drawRingCB;
		ID3D11DeviceContext* cachedCtxRaw = nullptr;
		winrt::com_ptr<ID3D11DeviceContext1> cachedCtx1;
		std::unique_ptr<buffer::ConstantBuffer> cameraCB;
		std::unique_ptr<buffer::StructuredBuffer> bucketBase;
		std::unique_ptr<buffer::StructuredBuffer> visibleChunks;
		std::uint32_t chunkCap = 0;

		winrt::com_ptr<ID3D11Buffer> drawArgs;
		winrt::com_ptr<ID3D11UnorderedAccessView> drawArgsUAV;

		// Persistent CPU scratch & dirty-tracking buffers (0 per-frame heap allocations & 0 steady-state CB uploads).
		std::vector<std::uint32_t> baseTableScratch;
		std::vector<std::uint32_t> uploadedBaseTable;
		std::vector<std::uint32_t> drawRingStaging;
		std::vector<std::uint32_t> argsScratch;
		std::vector<std::uint8_t> bucketVisibleScratch;

		std::atomic<std::uint32_t> gpuDraws{ 0 };
		std::atomic<std::uint32_t> l2Draws{ 0 };
		std::atomic<std::uint32_t> l1Draws{ 0 };
		std::atomic<std::uint32_t> skippedBuckets{ 0 };
		std::atomic<std::uint32_t> lastGpuDraws{ 0 };
		std::atomic<std::uint32_t> lastL2Draws{ 0 };
		std::atomic<std::uint32_t> lastL1Draws{ 0 };
		std::atomic<std::uint32_t> lastSkippedBuckets{ 0 };

		[[nodiscard]] bool CompileShaders(std::string* a_error)
		{
			auto cull = util::CompileShaderAs<ID3D11ComputeShader>(kCullCSPath, {}, "CS_CullPerspectiveGBuffer");
			if (!cull) {
				if (a_error)
					*a_error = "ClusterCullCS::CS_CullPerspectiveGBuffer compilation failed";
				return false;
			}

			// Always compile via StandardShaderDefines() (relocates FrameBuffer to b4 & injects ENABLE_LL).
			auto vsBaseDefs = util::StandardShaderDefines("VS");
			vsBaseDefs.emplace_back("FO4_PBR_PREPASS", "1");
			vsBaseDefs.emplace_back("VANILLA_PBR", "1");
			vsBaseDefs.emplace_back("FO4_PREPASS_VERTEX_AO", "1");

			auto psBaseDefs = util::StandardShaderDefines("PS");
			psBaseDefs.emplace_back("FO4_PBR_PREPASS", "1");
			psBaseDefs.emplace_back("VANILLA_PBR", "1");
			psBaseDefs.emplace_back("FO4_PREPASS_VERTEX_AO", "1");

			std::array<std::array<winrt::com_ptr<ID3D11VertexShader>, 2>, 2> newVs{};
			for (std::size_t merge = 0; merge < 2; ++merge) {
				for (std::size_t alpha = 0; alpha < 2; ++alpha) {
					auto defs = vsBaseDefs;
					defs.emplace_back("CLUSTER_GBUFFER_VS", "1");
					if (merge)
						defs.emplace_back("MERGE_INSTANCED", "1");
					if (alpha)
						defs.emplace_back("ALPHA_TEST", "1");
					newVs[merge][alpha] = util::CompileShaderAs<ID3D11VertexShader>(kGBufferShaderPath, defs, "main");
					if (!newVs[merge][alpha]) {
						if (a_error)
							*a_error = "ClusterGBuffer VS compilation failed";
						return false;
					}
				}
			}

			std::array<std::array<std::array<winrt::com_ptr<ID3D11PixelShader>, 2>, 2>, 2> newPsL1{};
			for (std::size_t alpha = 0; alpha < 2; ++alpha) {
				for (std::size_t glow = 0; glow < 2; ++glow) {
					for (std::size_t grad = 0; grad < 2; ++grad) {
						auto defs = psBaseDefs;
						if (alpha)
							defs.emplace_back("ALPHA_TEST", "1");
						if (glow)
							defs.emplace_back("GLOWMAP", "1");
						if (grad)
							defs.emplace_back("GRADIENT_REMAP", "1");
						newPsL1[alpha][glow][grad] = util::CompileShaderAs<ID3D11PixelShader>(kGBufferShaderPath, defs, "main");
						if (!newPsL1[alpha][glow][grad]) {
							if (a_error)
								*a_error = "ClusterGBuffer PS (L1) compilation failed";
							return false;
						}
					}
				}
			}

			std::array<winrt::com_ptr<ID3D11PixelShader>, 2> newPsL2{};
			for (std::size_t alpha = 0; alpha < 2; ++alpha) {
				auto defs = psBaseDefs;
				defs.emplace_back("USE_TEX_ARRAY", "1");
				if (alpha)
					defs.emplace_back("ALPHA_TEST", "1");
				newPsL2[alpha] = util::CompileShaderAs<ID3D11PixelShader>(kGBufferShaderPath, defs, "main");
				if (!newPsL2[alpha]) {
					if (a_error)
						*a_error = "ClusterGBuffer PS (L2 Texture2DArray) compilation failed";
					return false;
				}
			}

			cullGBufferCS = std::move(cull);
			vs = std::move(newVs);
			psL1 = std::move(newPsL1);
			psL2 = std::move(newPsL2);
			return true;
		}

		[[nodiscard]] bool EnsureResources()
		{
			if (ready)
				return true;
			if (shadersFailed || !device)
				return false;

			std::string err;
			if (!CompileShaders(&err)) {
				shadersFailed = true;
				L->error("GBufferBatchPass shader init failed: {}", err);
				return false;
			}

			try {
				state = render::CreateContextState(device);

				D3D11_RASTERIZER_DESC rs{};
				rs.FillMode = D3D11_FILL_SOLID;
				rs.FrontCounterClockwise = TRUE;
				rs.DepthClipEnable = TRUE;
				rs.CullMode = D3D11_CULL_BACK;
				DX::ThrowIfFailed(device->CreateRasterizerState(&rs, cullBackRS.put()));
				rs.CullMode = D3D11_CULL_NONE;
				DX::ThrowIfFailed(device->CreateRasterizerState(&rs, cullNoneRS.put()));

				// Exact FO4 world G-Buffer depth states:
				// - Plain opaque (already Z-prepassed): read-only LESS_EQUAL enables pure Hi-Z Early-Z with 0 depth writes.
				// - Merge-instanced & alpha-test: write depth via LESS_EQUAL; stencil stays untouched.
				D3D11_DEPTH_STENCIL_DESC ds{};
				ds.DepthEnable = TRUE;
				ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
				ds.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
				ds.StencilEnable = FALSE;
				DX::ThrowIfFailed(device->CreateDepthStencilState(&ds, depthLessEqual.put()));
				ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
				DX::ThrowIfFailed(device->CreateDepthStencilState(&ds, depthReadOnlyLessEqual.put()));

				cullCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<ClusterCullCB>(false));
				drawCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc(16, false));
				cameraCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<GBufferCameraCB>(false));
				cullCB->SetName("SceneEngine/GBufferCull.CB");
				drawCB->SetName("SceneEngine/GBufferDraw.CB");
				cameraCB->SetName("SceneEngine/GBufferCamera.CB");

				// Static DEFAULT 256B-aligned ring CB updated ONLY when bucket topology changes (0 Map/UpdateSubresource per frame!).
				D3D11_BUFFER_DESC ringDesc{};
				ringDesc.ByteWidth = MaterialBucketPool::kMaxBuckets * kDrawRingStrideBytes;
				ringDesc.Usage = D3D11_USAGE_DEFAULT;
				ringDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
				if (SUCCEEDED(device->CreateBuffer(&ringDesc, nullptr, drawRingCB.put()))) {
					render::annotation::SetName(drawRingCB.get(), "SceneEngine/GBufferDrawRing.CB");
				}
				uploadedBaseTable.clear();

				D3D11_BUFFER_DESC baseDesc{};
				baseDesc.ByteWidth = MaterialBucketPool::kMaxBuckets * sizeof(std::uint32_t);
				baseDesc.Usage = D3D11_USAGE_DEFAULT;
				baseDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				baseDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
				baseDesc.StructureByteStride = sizeof(std::uint32_t);
				bucketBase = std::make_unique<buffer::StructuredBuffer>(baseDesc, MaterialBucketPool::kMaxBuckets);
				bucketBase->CreateSRV();
				bucketBase->SetName("SceneEngine/GBufferBucketBase");

				D3D11_BUFFER_DESC argsDesc{};
				argsDesc.ByteWidth = kArgsWords * sizeof(std::uint32_t);
				argsDesc.Usage = D3D11_USAGE_DEFAULT;
				argsDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
				argsDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
				DX::ThrowIfFailed(device->CreateBuffer(&argsDesc, nullptr, drawArgs.put()));
				render::annotation::SetName(drawArgs.get(), "SceneEngine/GBufferDrawArgs");
				D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
				uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
				uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				uavDesc.Buffer = { .FirstElement = 0u, .NumElements = kArgsWords, .Flags = D3D11_BUFFER_UAV_FLAG_RAW };
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(drawArgs.get(), &uavDesc, drawArgsUAV.put()));

				ready = true;
				L->info("GBufferBatchPass initialized (4 VS + 6 PS Unified PBR permutations ready).");
				return true;
			} catch (const std::exception& e) {
				L->error("GBufferBatchPass GPU init failed: {}", e.what());
				return false;
			}
		}

		void EnsureChunkCapacity(std::uint32_t a_needed)
		{
			if (visibleChunks && chunkCap >= a_needed)
				return;
			const std::uint32_t cap = (std::max)(8192u, std::bit_ceil(a_needed));
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = cap * sizeof(std::uint32_t) * 2u;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			desc.StructureByteStride = sizeof(std::uint32_t) * 2u;
			visibleChunks = std::make_unique<buffer::StructuredBuffer>(desc, cap);
			visibleChunks->CreateSRV();
			visibleChunks->CreateUAV();
			visibleChunks->SetName("SceneEngine/GBufferVisibleChunks");
			chunkCap = cap;
		}
	};

	void GBufferBatchPass::Initialize(ID3D11Device* a_device)
	{
		if (!_impl)
			_impl = new Impl();
		_impl->device = a_device;
	}

	void GBufferBatchPass::ReleaseGpuResources() noexcept
	{
		if (!_impl)
			return;
		_impl->ready = false;
		_impl->shadersFailed = false;
		_impl->state = nullptr;
		_impl->cullGBufferCS = nullptr;
		for (auto& row : _impl->vs)
			for (auto& s : row)
				s = nullptr;
		for (auto& plane : _impl->psL1)
			for (auto& row : plane)
				for (auto& s : row)
					s = nullptr;
		for (auto& s : _impl->psL2)
			s = nullptr;
		_impl->cullBackRS = nullptr;
		_impl->cullNoneRS = nullptr;
		_impl->depthLessEqual = nullptr;
		_impl->depthReadOnlyLessEqual = nullptr;
		_impl->cullCB.reset();
		_impl->drawCB.reset();
		_impl->drawRingCB = nullptr;
		_impl->cachedCtxRaw = nullptr;
		_impl->cachedCtx1 = nullptr;
		_impl->uploadedBaseTable.clear();
		_impl->cameraCB.reset();
		_impl->bucketBase.reset();
		_impl->visibleChunks.reset();
		_impl->chunkCap = 0;
		_impl->drawArgs = nullptr;
		_impl->drawArgsUAV = nullptr;
	}

	bool GBufferBatchPass::ReloadShaders(std::string* a_error)
	{
		if (!_impl)
			return false;
		_impl->shadersFailed = false;
		if (!_impl->ready)
			return _impl->EnsureResources();
		return _impl->CompileShaders(a_error);
	}

	void GBufferBatchPass::Render(
		ID3D11DeviceContext* a_context,
		const engine::WorldCameraRecord& a_camera,
		MaterialBucketPool& a_buckets,
		std::uint32_t a_renderWidth,
		std::uint32_t a_renderHeight,
		bool a_useHiZCull) noexcept
	{
		try {
			if (!_impl || !a_context || !a_renderWidth || !a_renderHeight)
				return;
			if (!engine::ClusterGeometryPool::FlushDirtyClusters(a_context))
				return;
			if (!a_buckets.Flush(a_context))
				return;
			if (!_impl->EnsureResources())
				return;

			auto* clusterMetaSRV = engine::ClusterGeometryPool::GetClusterMetaSRV();
			const std::uint32_t clusterHighWater = engine::ClusterGeometryPool::GetClusterHighWater();
			auto* table = engine::GetOccluderSceneRecordTable();
			auto* maskSRV = engine::StaticSceneRegistry::ActiveMaskSRV();
			auto* slotRecordsSRV = a_buckets.GetSlotRecordsSRV();
			auto* slotToBucketSRV = a_buckets.GetSlotToBucketSRV();
			const std::uint32_t bucketHighWater = a_buckets.GetBucketHighWater();
			const auto& activeBuckets = a_buckets.GetActiveBuckets();
			if (!clusterMetaSRV || clusterHighWater == 0u || !table || !maskSRV ||
				!slotRecordsSRV || !slotToBucketSRV || bucketHighWater == 0u || activeBuckets.empty()) {
				return;
			}

			// Resolve FO4's 6 native G-Buffer RTVs + main DSV + optional extra prepass RTVs (SV_Target6/7).
			using RT = RE::BSGraphics::RenderTargetID;
			std::array<ID3D11RenderTargetView*, 8> rtvs{};
			rtvs[0] = engine::GetRenderTargetRTV(RT::kGBufferAlbedoSpecular);
			rtvs[1] = engine::GetRenderTargetRTV(RT::kGBufferNormal);
			rtvs[2] = engine::GetRenderTargetRTV(RT::kGBufferEnvironment);
			rtvs[3] = engine::GetRenderTargetRTV(RT::kGBufferAmbient);
			rtvs[4] = engine::GetRenderTargetRTV(RT::kGBufferEmissive);
			rtvs[5] = engine::GetRenderTargetRTV(RT::kGBufferMotionVectors);
			auto* sceneDSV = engine::GetDepthStencilDSV(RE::BSGraphics::DepthStencilTargetID::kMain);
			if (!rtvs[0] || !rtvs[1] || !rtvs[2] || !rtvs[3] || !rtvs[4] || !rtvs[5] || !sceneDSV)
				return;
			const std::uint32_t extraRtvCount = engine::PopulatePrepassExtraTargetRTVs(rtvs);
			const UINT rtvCount = (std::max)(6u, extraRtvCount);

			auto& impl = *_impl;

			// Build compact per-bucket chunk base table & zero-latency CPU frustum pre-cull over per-bucket AABBs
			// (~600 AABBs instead of ~15,000 leaf spheres, zero per-frame heap allocations).
			auto& baseTable = impl.baseTableScratch;
			baseTable.assign(bucketHighWater, 0u);
			std::uint32_t totalChunks = 0u;
			for (const auto& d : activeBuckets) {
				if (d.bucketId < bucketHighWater) {
					baseTable[d.bucketId] = totalChunks;
					totalChunks += d.clusterCapacity;
				}
			}
			if (totalChunks == 0u)
				return;

			DirectX::XMFLOAT4X4 currVPT{};
			DirectX::XMFLOAT4X4 viewT{};
			DirectX::XMFLOAT4X4 unjitVPT{};
			DirectX::XMFLOAT4X4 prevVPT{};
			DirectX::XMStoreFloat4x4(&currVPT, DirectX::XMMatrixTranspose(DirectX::XMLoadFloat4x4(&a_camera.ViewProjection)));
			DirectX::XMStoreFloat4x4(&viewT, DirectX::XMMatrixTranspose(DirectX::XMLoadFloat4x4(&a_camera.View)));
			DirectX::XMStoreFloat4x4(&unjitVPT, DirectX::XMMatrixTranspose(DirectX::XMLoadFloat4x4(&a_camera.ViewProjectionUnjittered)));
			DirectX::XMStoreFloat4x4(&prevVPT, DirectX::XMMatrixTranspose(DirectX::XMLoadFloat4x4(&a_camera.PreviousViewProjectionUnjittered)));

			DirectX::XMFLOAT4 frustumPlanes[6]{};
			ExtractWorldFrustumPlanes(currVPT, a_camera.PosAdjust, frustumPlanes);

			auto& bucketInFrustum = impl.bucketVisibleScratch;
			bucketInFrustum.assign(bucketHighWater, 0u);
			const auto& groupedLeaves = a_buckets.GetGroupedLeafBounds();
			for (const auto& d : activeBuckets) {
				if (d.bucketId >= bucketHighWater)
					continue;
				if (!d.hasBounds) {
					bucketInFrustum[d.bucketId] = 1u;
					continue;
				}
				// Fast O(1) union AABB coarse reject skips out-of-frustum buckets immediately.
				if (AabbOutsideFrustum(frustumPlanes, d.aabbMin, d.aabbMax))
					continue;
				// Exact per-bucket grouped leaf spheres (early-break on 1st visible leaf -> 0 false-positive GPU draws).
				const std::uint32_t end = (std::min)(d.leafStart + d.leafCount, static_cast<std::uint32_t>(groupedLeaves.size()));
				for (std::uint32_t i = d.leafStart; i < end; ++i) {
					if (!SphereOutsideFrustum(frustumPlanes, groupedLeaves[i])) {
						bucketInFrustum[d.bucketId] = 1u;
						break;
					}
				}
			}

			impl.EnsureChunkCapacity(totalChunks);

			// Upload bucketBase + static 256B-aligned drawRingCB ONLY when bucket topology actually changes (0 uploads in steady state).
			if (baseTable != impl.uploadedBaseTable) {
				const D3D11_BOX baseBox{ 0u, 0u, 0u, bucketHighWater * static_cast<UINT>(sizeof(std::uint32_t)), 1u, 1u };
				a_context->UpdateSubresource(impl.bucketBase->Resource(), 0u, &baseBox, baseTable.data(), 0u, 0u);
				if (impl.drawRingCB) {
					const std::uint32_t uploadBuckets = (std::min)(bucketHighWater, MaterialBucketPool::kMaxBuckets);
					// D3D11 forbids non-null pDstBox on D3D11_BIND_CONSTANT_BUFFER with UpdateSubresource (silently ignored!);
					// always upload the full constant buffer with pDstBox=nullptr (only executes on topology changes -> 0 steady-state cost).
					impl.drawRingStaging.assign(static_cast<std::size_t>(MaterialBucketPool::kMaxBuckets) * kDrawRingStrideWords, 0u);
					for (std::uint32_t b = 0u; b < uploadBuckets; ++b) {
						impl.drawRingStaging[static_cast<std::size_t>(b) * kDrawRingStrideWords] = baseTable[b];
					}
					a_context->UpdateSubresource(impl.drawRingCB.get(), 0u, nullptr, impl.drawRingStaging.data(), 0u, 0u);
				}
				impl.uploadedBaseTable = baseTable;
			}

			auto& args = impl.argsScratch;
			args.assign(kArgsHeaderWords + bucketHighWater * 4u, 0u);
			for (std::uint32_t b = 0u; b < bucketHighWater; ++b)
				args[kArgsHeaderWords + b * 4u] = engine::ClusterGeometryPool::kIndicesPerCluster;
			const D3D11_BOX argsBox{ 0u, 0u, 0u, static_cast<UINT>(args.size() * sizeof(std::uint32_t)), 1u, 1u };
			a_context->UpdateSubresource(impl.drawArgs.get(), 0u, &argsBox, args.data(), 0u, 0u);

			// Use current-frame SharedHiZMax (built from Z-Prepass just milliseconds earlier -> 0-frame latency, 0 pop-in).
			ID3D11ShaderResourceView* currHiZ = nullptr;
			auto hizInfo = render::SharedHiZ::GetInfo();
			if (a_useHiZCull && render::SharedHiZ::IsEnabled()) {
				if (hizInfo.maxBuiltFrame != a_camera.frameCount) {
					if (auto* rawDepthSRV = engine::GetSceneDepthSRV()) {
						render::SharedHiZ::BuildMidFrameMaxFromSceneDepth(a_context, rawDepthSRV, a_renderWidth, a_renderHeight);
						hizInfo = render::SharedHiZ::GetInfo();
					}
				}
				if (hizInfo.maxBuiltFrame == a_camera.frameCount && hizInfo.maxMip0Width > 0u && hizInfo.maxMip0Height > 0u)
					currHiZ = render::SharedHiZ::GetCurrentMaxDepthSRV();
			}

			const auto depthParams = engine::GetCameraDepthParameters(a_camera);
			const auto eyeOrigin = engine::CameraWorldOrigin(a_camera);
			ClusterCullCB cull{};
			cull.cullViewProj = currVPT;
			for (std::size_t i = 0; i < 6; ++i)
				cull.frustumPlanes[i] = frustumPlanes[i];
			cull.cameraPos = { a_camera.PosAdjust.x, a_camera.PosAdjust.y, a_camera.PosAdjust.z, depthParams.y };
			cull.hiZParams = {
				static_cast<float>(a_renderWidth) * 0.5f,
				static_cast<float>(a_renderHeight) * 0.5f,
				static_cast<float>(hizInfo.maxMip0Width),
				static_cast<float>(hizInfo.maxMip0Height)
			};
			cull.counts[0] = clusterHighWater;
			cull.counts[1] = engine::kStaticFlagGBufferEligible;
			cull.counts[2] = 0u;
			cull.counts[3] = (currHiZ ? 1u : 0u) | 2u;  // bit 1 = exact backface normal-cone culling
			cull.shadowParams[0] = 0.0f;
			cull.shadowParams[1] = 2e-4f;
			cull.shadowParams[2] = 4.0f;
			cull.shadowParams[3] = static_cast<float>(bucketHighWater);
			cull.eyeWorldPos = { eyeOrigin.x, eyeOrigin.y, eyeOrigin.z, 0.0f };
			impl.cullCB->Update(cull);

			const render::annotation::ScopedEvent ev("SceneEngine::GBufferBatch");
			const render::ScopedContextState scope(a_context, impl.state.get());
			if (!scope.IsActive())
				return;

			// --- 1. Single-pass zero-latency GPU cluster cull against frustum + current-frame SharedHiZMax ---
			{
				ID3D11ShaderResourceView* srvs[7]{
					clusterMetaSRV, maskSRV, impl.bucketBase->SRV(), currHiZ, nullptr, nullptr, slotToBucketSRV
				};
				ID3D11UnorderedAccessView* uavs[2]{ impl.drawArgsUAV.get(), impl.visibleChunks->UAV() };
				auto* cb = impl.cullCB->CB();
				a_context->CSSetShader(impl.cullGBufferCS.get(), nullptr, 0);
				a_context->CSSetConstantBuffers(0, 1, &cb);
				a_context->CSSetShaderResources(0, 7, srvs);
				a_context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
				a_context->Dispatch((clusterHighWater + 63u) / 64u, 1u, 1u);
				ID3D11UnorderedAccessView* const noneUav[2]{};
				a_context->CSSetUnorderedAccessViews(0, 2, noneUav, nullptr);
				ID3D11ShaderResourceView* const noneSrv[7]{};
				a_context->CSSetShaderResources(0, 7, noneSrv);
			}

			// --- 2. Bind shared substrate, GBufferCameraCB, 8-Heap raw/color SRVs, and 6+2 MRTs ---
			GBufferCameraCB cam{};
			cam.worldToClip = currVPT;
			cam.worldToView = viewT;
			cam.unjitteredWorldToClip = unjitVPT;
			cam.previousWorldToClip = prevVPT;
			cam.viewToWorld._11 = a_camera.ViewToWorld[0].x;
			cam.viewToWorld._12 = a_camera.ViewToWorld[0].y;
			cam.viewToWorld._13 = a_camera.ViewToWorld[0].z;
			cam.viewToWorld._14 = a_camera.ViewToWorld[0].w;
			cam.viewToWorld._21 = a_camera.ViewToWorld[1].x;
			cam.viewToWorld._22 = a_camera.ViewToWorld[1].y;
			cam.viewToWorld._23 = a_camera.ViewToWorld[1].z;
			cam.viewToWorld._24 = a_camera.ViewToWorld[1].w;
			cam.viewToWorld._31 = a_camera.ViewToWorld[2].x;
			cam.viewToWorld._32 = a_camera.ViewToWorld[2].y;
			cam.viewToWorld._33 = a_camera.ViewToWorld[2].z;
			cam.viewToWorld._34 = a_camera.ViewToWorld[2].w;
			cam.viewToWorld._44 = 1.0f;
			cam.posAdjust = a_camera.PosAdjust;
			cam.previousPosAdjust = a_camera.PreviousPosAdjust;
			cam.wetnessAndFlags = {
				cs::weather::CurrentDynamicState().wetness,
				static_cast<float>(extraRtvCount),
				1.0f,
				0.0f
			};
			impl.cameraCB->Update(cam);

			// Bind host b4..b7 (FrameBuffer, SharedData, SharedFeatureData, FO4SharedData) on PS.
			render::BindSharedData(a_context, engine::ShaderStage::kPixel);

			ID3D11ShaderResourceView* rawHeaps[8]{};
			ID3D11ShaderResourceView* colorHeaps[8]{};
			engine::BindOccluderHeaps(rawHeaps, colorHeaps);

			std::array<ID3D11ShaderResourceView*, kVsSrvCount> vsSrvs{};
			for (std::uint32_t i = 0; i < kHeapCount; ++i) {
				vsSrvs[i] = rawHeaps[i];
				vsSrvs[kHeapColorSlot + i] = colorHeaps[i];
			}
			vsSrvs[8] = engine::GetOccluderInstancePoolSRV();
			vsSrvs[9] = impl.visibleChunks->SRV();
			vsSrvs[10] = table->RecordView();
			vsSrvs[kSlotRecordSlot] = slotRecordsSRV;
			a_context->VSSetShaderResources(0u, static_cast<UINT>(vsSrvs.size()), vsSrvs.data());

			// Cache ID3D11DeviceContext1 once per context so steady-state frames perform 0 QueryInterface & 0 CB uploads.
			if (impl.cachedCtxRaw != a_context) {
				impl.cachedCtxRaw = a_context;
				impl.cachedCtx1 = nullptr;
				(void)a_context->QueryInterface(IID_PPV_ARGS(impl.cachedCtx1.put()));
			}
			auto* ctx1 = impl.cachedCtx1.get();
			const bool useDrawRing = (impl.drawRingCB != nullptr && ctx1 != nullptr);

			ID3D11Buffer* vsCbs[2]{ useDrawRing ? impl.drawRingCB.get() : impl.drawCB->CB(), impl.cameraCB->CB() };
			a_context->VSSetConstantBuffers(0u, 2u, vsCbs);
			ID3D11Buffer* psCamCb = impl.cameraCB->CB();
			a_context->PSSetConstantBuffers(1u, 1u, &psCamCb);

			// Bind GBufferSlotRecords at PS t11 and PbrMaterialOverrides at PS t44.
			a_context->PSSetShaderResources(kSlotRecordSlot, 1u, &slotRecordsSRV);
			auto* pbrOverrideSrv = vanilla_pbr::PbrMaterialRegistry::GetSingleton()->GetSRV();
			a_context->PSSetShaderResources(render::kPbrMaterialOverridesSlot.first, 1u, &pbrOverrideSrv);

			a_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			const D3D11_VIEWPORT vp{
				0.0f, 0.0f,
				static_cast<float>(a_renderWidth), static_cast<float>(a_renderHeight),
				0.01f, 1.0f
			};
			a_context->RSSetViewports(1u, &vp);
			a_context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
			a_context->OMSetDepthStencilState(impl.depthLessEqual.get(), 0u);
			a_context->OMSetRenderTargets(rtvCount, rtvs.data(), sceneDSV);

			auto& samplers = RE::BSGraphics::GetSamplerStateTable();
			constexpr auto kAniso = RE::BSGraphics::TextureFilterMode::kAniso;

			ID3D11VertexShader* boundVS = nullptr;
			ID3D11PixelShader* boundPS = nullptr;
			ID3D11RasterizerState* boundRS = nullptr;
			ID3D11DepthStencilState* boundDSS = impl.depthLessEqual.get();
			std::uint32_t drawsThisFrame = 0u;
			std::uint32_t l2DrawsThisFrame = 0u;
			std::uint32_t l1DrawsThisFrame = 0u;
			std::uint32_t skippedThisFrame = 0u;

			for (const auto& d : activeBuckets) {
				if (d.bucketId >= bucketHighWater)
					continue;
				if (!bucketInFrustum[d.bucketId]) {
					++skippedThisFrame;
					continue;
				}

				auto* targetVS = impl.vs[d.mergeInstanced ? 1 : 0][d.alphaTest ? 1 : 0].get();
				auto* targetPS = d.useTexArray ?
				                     impl.psL2[d.alphaTest ? 1 : 0].get() :
				                     impl.psL1[d.alphaTest ? 1 : 0][d.hasGlowMap ? 1 : 0][d.hasGradientRemap ? 1 : 0].get();
				auto* targetRS = (d.twoSided ? impl.cullNoneRS : impl.cullBackRS).get();
				auto* targetDSS = (!d.mergeInstanced && !d.alphaTest) ? impl.depthReadOnlyLessEqual.get() : impl.depthLessEqual.get();
				if (targetVS != boundVS) {
					a_context->VSSetShader(targetVS, nullptr, 0);
					boundVS = targetVS;
				}
				if (targetPS != boundPS) {
					a_context->PSSetShader(targetPS, nullptr, 0);
					boundPS = targetPS;
				}
				if (targetRS != boundRS) {
					a_context->RSSetState(targetRS);
					boundRS = targetRS;
				}
				if (targetDSS != boundDSS) {
					a_context->OMSetDepthStencilState(targetDSS, 0u);
					boundDSS = targetDSS;
				}

				const auto addrIdx = std::to_underlying(d.addressMode);
				const auto filterIdx = std::to_underlying(kAniso);
				if (d.useTexArray) {
					ID3D11ShaderResourceView* texSrvs[3]{ d.albedoSRV.get(), d.normalSRV.get(), d.materialSRV.get() };
					auto* wrapAniso = reinterpret_cast<ID3D11SamplerState*>(samplers[addrIdx][filterIdx][0]);
					ID3D11SamplerState* texSamps[3]{ wrapAniso, wrapAniso, wrapAniso };
					a_context->PSSetShaderResources(0u, 3u, texSrvs);
					a_context->PSSetSamplers(0u, 3u, texSamps);
					++l2DrawsThisFrame;
				} else {
					const auto clampIdx = std::to_underlying(RE::BSGraphics::TextureAddressMode::kClamp_S_Clamp_T);
					const auto linearIdx = std::to_underlying(RE::BSGraphics::TextureFilterMode::kBilerp);
					const auto resolveLiveTex = [](const RE::NiPointer<RE::NiTexture>& a_niTex, ID3D11ShaderResourceView* a_fallbackSrv, std::uint8_t a_fallbackLod) noexcept {
						if (a_niTex) {
							if (const auto* rt = a_niTex->rendererTexture; rt && rt->srView) {
								return std::pair{ reinterpret_cast<ID3D11ShaderResourceView*>(rt->srView), rt->minLOD };
							}
						}
						return std::pair{ a_fallbackSrv, a_fallbackLod };
					};
					const auto [albedoSrv, albedoLod] = resolveLiveTex(d.albedoTex, d.albedoSRV.get(), d.albedoMinLOD);
					const auto [normalSrv, normalLod] = resolveLiveTex(d.normalTex, d.normalSRV.get(), d.normalMinLOD);
					const auto [matSrv, matLod] = resolveLiveTex(d.materialTex, d.materialSRV.get(), d.materialMinLOD);
					const auto [glowSrv, glowLod] = resolveLiveTex(d.glowTex, d.glowSRV.get(), d.glowMinLOD);
					const auto [gradSrv, gradLod] = resolveLiveTex(d.gradientTex, d.gradientSRV.get(), d.gradientMinLOD);
					ID3D11ShaderResourceView* texSrvs[5]{ albedoSrv, normalSrv, matSrv, glowSrv, gradSrv };
					ID3D11SamplerState* texSamps[5]{
						reinterpret_cast<ID3D11SamplerState*>(samplers[addrIdx][filterIdx][std::min<std::uint32_t>(albedoLod, 15u)]),
						reinterpret_cast<ID3D11SamplerState*>(samplers[addrIdx][filterIdx][std::min<std::uint32_t>(normalLod, 15u)]),
						reinterpret_cast<ID3D11SamplerState*>(samplers[addrIdx][filterIdx][std::min<std::uint32_t>(matLod, 15u)]),
						reinterpret_cast<ID3D11SamplerState*>(samplers[addrIdx][filterIdx][std::min<std::uint32_t>(glowLod, 15u)]),
						reinterpret_cast<ID3D11SamplerState*>(samplers[clampIdx][linearIdx][std::min<std::uint32_t>(gradLod, 15u)])
					};
					const UINT count = d.hasGradientRemap ? 5u : (d.hasGlowMap ? 4u : 3u);
					a_context->PSSetShaderResources(0u, count, texSrvs);
					a_context->PSSetSamplers(0u, count, texSamps);
					++l1DrawsThisFrame;
				}

				if (useDrawRing) {
					ID3D11Buffer* ringBuf = impl.drawRingCB.get();
					const UINT firstConstant = d.bucketId * kDrawRingConstantsPerSlot;
					const UINT numConstants = kDrawRingConstantsPerSlot;
					ctx1->VSSetConstantBuffers1(0u, 1u, &ringBuf, &firstConstant, &numConstants);
				} else {
					const std::uint32_t dc[4]{ baseTable[d.bucketId], 0u, 0u, 0u };
					impl.drawCB->Update(dc, sizeof(dc));
				}
				a_context->DrawInstancedIndirect(impl.drawArgs.get(), (kArgsHeaderWords + d.bucketId * 4u) * sizeof(std::uint32_t));
				++drawsThisFrame;
			}

			a_context->OMSetRenderTargets(0u, nullptr, nullptr);
			impl.gpuDraws.fetch_add(drawsThisFrame, std::memory_order_relaxed);
			impl.l2Draws.fetch_add(l2DrawsThisFrame, std::memory_order_relaxed);
			impl.l1Draws.fetch_add(l1DrawsThisFrame, std::memory_order_relaxed);
			impl.skippedBuckets.fetch_add(skippedThisFrame, std::memory_order_relaxed);
		} catch (const std::exception& e) {
			L->error("GBufferBatchPass::Render failed with exception: {}", e.what());
		} catch (...) {
			L->error("GBufferBatchPass::Render failed with unknown exception.");
		}
	}

	void GBufferBatchPass::ResetFrameCounters() noexcept
	{
		if (!_impl)
			return;
		_impl->lastGpuDraws.store(_impl->gpuDraws.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
		_impl->lastL2Draws.store(_impl->l2Draws.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
		_impl->lastL1Draws.store(_impl->l1Draws.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
		_impl->lastSkippedBuckets.store(_impl->skippedBuckets.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
	}

	GBufferBatchStats GBufferBatchPass::GetStats() const noexcept
	{
		if (!_impl)
			return {};
		return {
			.gpuDraws = (std::max)(_impl->gpuDraws.load(std::memory_order_relaxed), _impl->lastGpuDraws.load(std::memory_order_relaxed)),
			.l2Draws = (std::max)(_impl->l2Draws.load(std::memory_order_relaxed), _impl->lastL2Draws.load(std::memory_order_relaxed)),
			.l1Draws = (std::max)(_impl->l1Draws.load(std::memory_order_relaxed), _impl->lastL1Draws.load(std::memory_order_relaxed)),
			.frustumSkippedBuckets = (std::max)(_impl->skippedBuckets.load(std::memory_order_relaxed), _impl->lastSkippedBuckets.load(std::memory_order_relaxed))
		};
	}
}
