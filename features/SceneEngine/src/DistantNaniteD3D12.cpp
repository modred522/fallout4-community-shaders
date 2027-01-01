// SPDX-License-Identifier: GPL-3.0-only
#include "DistantNaniteD3D12.h"

#include "Log.h"
#include "LogThrottle.h"
#include "Render/D3D12/D3D12Backend.h"

#include <algorithm>
#include <cstring>
#include <format>

namespace cs::features::scene_engine
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.sceneengine.nanite.d3d12");

		constexpr std::uint32_t kMaxCandidates = 2097152u;
		constexpr std::uint32_t kMaxClustersPerBucket = 524288u;  // 1:1 parity with D3D11 kMaxVisiblePerBucket (prevents bucket overflow with dense foliage mods)
		constexpr std::uint32_t kBucketCount = 4u;
		constexpr std::uint32_t kMaxVisibleClusters = kMaxClustersPerBucket * kBucketCount;  // 2097152 = 2 pairs/texel in 1024x1024 SharedVisClustersTex
		constexpr std::uint32_t kCellMaskWords = (cs::nanite::kCellGridDim * cs::nanite::kCellGridDim) / 32u;
		constexpr std::uint32_t kCellTransitionTailWords = 16u;  // word0 = count (0..15), words1..15 = packed transitioning cells
		constexpr std::uint32_t kCellMaskGpuWords = kCellMaskWords + kCellTransitionTailWords;
		constexpr std::uint32_t kCountersBytes = 256u;
		constexpr std::uint32_t kSharedVertTexWidth = 4096u;
		constexpr std::uint32_t kSharedTriTexWidth = 2048u;

		constexpr std::uint64_t kOffClusterCullArgs = 32ull;
		constexpr std::uint64_t kOffDrawArgsBase = 48ull;
		constexpr std::uint64_t kOffPackDispatchArgs = 128ull;
		constexpr std::uint64_t kOffMeshArgsBase = 144ull;
		constexpr std::uint64_t kOffSwArgsBase = 208ull;

		// Standard-layout PSO stream subobject matching CD3DX12_PIPELINE_STATE_STREAM_SUBOBJECT (zero IA subobjects for MS).
#pragma warning(push)
#pragma warning(disable: 4324)
		template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename Inner>
		struct alignas(void*) PsoStreamSubobject
		{
			D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
			Inner value{};
		};
#pragma warning(pop)

		struct MeshPsoStream
		{
			PsoStreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> rootSignature;
			PsoStreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> ms;
			PsoStreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
			PsoStreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC> blend;
			PsoStreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT> sampleMask;
			PsoStreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> rasterizer;
			PsoStreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depthStencil;
			PsoStreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> rtFormats;
			PsoStreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> dsvFormat;
			PsoStreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC> sampleDesc;
		};

		// Mirrors NaniteVisFrameCB in features/SceneEngine/Shaders/FO4/DX12/NaniteVisCommon.hlsli.
		struct alignas(16) NaniteVisFrameCB
		{
			DirectX::XMFLOAT4X4 cullViewProj{};
			DirectX::XMFLOAT4X4 worldToClipRevZ{};
			DirectX::XMFLOAT4 frustumPlanes[6]{};
			DirectX::XMFLOAT4 effectivePosAdjust{};
			DirectX::XMFLOAT4 effectiveEyeWorld{};
			DirectX::XMFLOAT4 worldOffsetAndError{};
			DirectX::XMFLOAT4 hiZParams{};
			std::uint32_t counts[4]{};
			float renderParams[4]{};
			float atlasParams[4]{};
			std::uint32_t srvIndices0[4]{};
			std::uint32_t srvIndices1[4]{};
			std::uint32_t srvIndices2[4]{};
			std::uint32_t uavIndices0[4]{};
			std::uint32_t uavIndices1[4]{};
		};
		static_assert(sizeof(NaniteVisFrameCB) == 416);

		D3D12_RESOURCE_BARRIER MakeUavBarrier(ID3D12Resource* a_res) noexcept
		{
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
			b.UAV.pResource = a_res;
			return b;
		}

		D3D12_RESOURCE_BARRIER MakeTransition(
			ID3D12Resource* a_res,
			D3D12_RESOURCE_STATES a_before,
			D3D12_RESOURCE_STATES a_after) noexcept
		{
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition.pResource = a_res;
			b.Transition.StateBefore = a_before;
			b.Transition.StateAfter = a_after;
			b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			return b;
		}
	}  // namespace

	void DistantNaniteD3D12::BufferSlot::Retire(
		render::d3d12::D3D12DeferredReleaseQueue& a_deferred,
		render::d3d12::D3D12Descriptors& a_desc,
		std::uint64_t a_fence) noexcept
	{
		if (srvIndex != render::d3d12::kInvalidDescriptorIndex) {
			a_desc.FreePersistentDeferred(srvIndex, a_deferred, a_fence);
			srvIndex = render::d3d12::kInvalidDescriptorIndex;
		}
		if (uavIndex != render::d3d12::kInvalidDescriptorIndex) {
			a_desc.FreePersistentDeferred(uavIndex, a_deferred, a_fence);
			uavIndex = render::d3d12::kInvalidDescriptorIndex;
		}
		if (resource) {
			a_deferred.EnqueueObject(std::move(resource), a_fence);
		}
		byteSize = 0;
		state = D3D12_RESOURCE_STATE_COMMON;
	}

	bool DistantNaniteD3D12::IsSupported() noexcept
	{
		auto& backend = render::D3D12Backend::Get();
		return backend.IsReady() && !backend.IsFaulted() &&
		       backend.Capabilities().HasSm66Compute() &&
		       backend.ShaderPipeline().HasBindlessRootSignature();
	}

	bool DistantNaniteD3D12::EnsurePipelines(bool a_preferRuntimeDxc, std::string* a_error) noexcept
	{
		if (_pipelinesReady && !a_preferRuntimeDxc)
			return true;
		if (_pipelinesFailed && !a_preferRuntimeDxc)
			return false;
		if (!IsSupported())
			return false;

		auto& backend = render::D3D12Backend::Get();
		auto* dev = backend.GetD3D12Device();
		auto& pipe = backend.ShaderPipeline();
		auto* rootSig = pipe.BindlessComputeRootSignature();
		if (!dev || !rootSig)
			return false;

		auto* cullPso = pipe.LoadComputePSO("NaniteVisCullCS", a_preferRuntimeDxc);
		auto* exportPso = pipe.LoadComputePSO("NaniteVisExportCS", a_preferRuntimeDxc);
		ID3D12PipelineState* swRasterPso = nullptr;
		if (backend.Capabilities().HasSm66Int64Atomics()) {
			swRasterPso = pipe.LoadComputePSO("NaniteVisSwRasterCS", a_preferRuntimeDxc);
		}
		std::vector<std::uint8_t> vsBytes;
		std::vector<std::uint8_t> seedPsBytes;
		std::vector<std::uint8_t> opaquePsBytes;
		std::vector<std::uint8_t> alphaPsBytes;
		if (!cullPso || !exportPso ||
			!pipe.LoadShaderBytecode("NaniteVisHwVS", vsBytes, a_preferRuntimeDxc, "main", "vs_6_6") ||
			!pipe.LoadShaderBytecode("NaniteVisDepthSeedPS", seedPsBytes, a_preferRuntimeDxc, "main", "ps_6_6") ||
			!pipe.LoadShaderBytecode("NaniteVisHwOpaquePS", opaquePsBytes, a_preferRuntimeDxc, "main", "ps_6_6") ||
			!pipe.LoadShaderBytecode("NaniteVisHwAlphaPS", alphaPsBytes, a_preferRuntimeDxc, "main", "ps_6_6")) {
			_pipelinesFailed = true;
			if (a_error) {
				*a_error = "Failed to load DistantNaniteD3D12 SM6.6 Hardware VisBuffer shaders";
			}
			L->warn("DistantNaniteD3D12: SM6.6 HW VisBuffer shaders unavailable; falling back to D3D11 path.");
			return false;
		}

		auto buildGfxPso = [&](const std::vector<std::uint8_t>& a_ps, bool a_depthOnly, D3D12_CULL_MODE a_cull,
							   D3D12_COMPARISON_FUNC a_depthFunc, std::string_view a_name,
							   winrt::com_ptr<ID3D12PipelineState>& a_out) -> bool {
			D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
			pd.pRootSignature = rootSig;
			pd.VS = { vsBytes.data(), vsBytes.size() };
			pd.PS = { a_ps.data(), a_ps.size() };
			pd.BlendState.AlphaToCoverageEnable = FALSE;
			pd.BlendState.IndependentBlendEnable = FALSE;
			pd.BlendState.RenderTarget[0].RenderTargetWriteMask = a_depthOnly ? 0u : D3D12_COLOR_WRITE_ENABLE_ALL;
			pd.SampleMask = UINT_MAX;
			pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
			pd.RasterizerState.CullMode = a_cull;
			pd.RasterizerState.FrontCounterClockwise = TRUE;  // Matches FO4 D3D11 DistantNanitePass winding
			pd.RasterizerState.DepthClipEnable = TRUE;
			pd.DepthStencilState.DepthEnable = TRUE;
			pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
			pd.DepthStencilState.DepthFunc = a_depthFunc;
			pd.DepthStencilState.StencilEnable = FALSE;
			pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
			pd.NumRenderTargets = a_depthOnly ? 0u : 1u;
			pd.RTVFormats[0] = a_depthOnly ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_UINT;
			pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
			pd.SampleDesc.Count = 1u;
			const HRESULT hr = dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(a_out.put()));
			if (FAILED(hr) || !a_out) {
				L->error("DistantNaniteD3D12: CreateGraphicsPipelineState '{}' failed (hr={:#010x})",
					a_name, static_cast<std::uint32_t>(hr));
				return false;
			}
			render::d3d12::SetD3D12ObjectName(a_out.get(), a_name);
			return true;
		};

		winrt::com_ptr<ID3D12PipelineState> newSeedPso;
		std::array<winrt::com_ptr<ID3D12PipelineState>, 4> newHwPsos;
		if (!buildGfxPso(seedPsBytes, true, D3D12_CULL_MODE_NONE, D3D12_COMPARISON_FUNC_ALWAYS, "NaniteVis/PSO.DepthSeed", newSeedPso) ||
			!buildGfxPso(opaquePsBytes, false, D3D12_CULL_MODE_BACK, D3D12_COMPARISON_FUNC_GREATER, "NaniteVis/PSO.Opaque1S", newHwPsos[0]) ||
			!buildGfxPso(opaquePsBytes, false, D3D12_CULL_MODE_NONE, D3D12_COMPARISON_FUNC_GREATER, "NaniteVis/PSO.Opaque2S", newHwPsos[1]) ||
			!buildGfxPso(alphaPsBytes, false, D3D12_CULL_MODE_BACK, D3D12_COMPARISON_FUNC_GREATER, "NaniteVis/PSO.Alpha1S", newHwPsos[2]) ||
			!buildGfxPso(alphaPsBytes, false, D3D12_CULL_MODE_NONE, D3D12_COMPARISON_FUNC_GREATER, "NaniteVis/PSO.Alpha2S", newHwPsos[3])) {
			_pipelinesFailed = true;
			return false;
		}

		// Phase O2-3: Build SM6.6 Hardware Mesh Shader PSOs (ms_6_6 + ps_6_6) when GPU supports Mesh Shader Tier 1.0.
		// Automatically falls back to _hwPsos (vs_6_6) on older hardware or if bytecode fails to load.
		std::array<winrt::com_ptr<ID3D12PipelineState>, 4> newMeshPsos;
		bool meshReady = false;
		if (backend.Capabilities().HasMeshShaders()) {
			winrt::com_ptr<ID3D12Device2> dev2;
			std::vector<std::uint8_t> msBytes;
			std::vector<std::uint8_t> msOpaquePsBytes;
			std::vector<std::uint8_t> msAlphaPsBytes;
			if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(dev2.put()))) && dev2 &&
				pipe.LoadShaderBytecode("NaniteVisMeshMS", msBytes, a_preferRuntimeDxc, "main", "ms_6_6") &&
				pipe.LoadShaderBytecode("NaniteVisMeshOpaquePS", msOpaquePsBytes, a_preferRuntimeDxc, "main", "ps_6_6") &&
				pipe.LoadShaderBytecode("NaniteVisMeshAlphaPS", msAlphaPsBytes, a_preferRuntimeDxc, "main", "ps_6_6")) {
				auto buildMeshPso = [&](const std::vector<std::uint8_t>& a_ps, D3D12_CULL_MODE a_cull,
										std::string_view a_name, winrt::com_ptr<ID3D12PipelineState>& a_out) -> bool {
					MeshPsoStream stream{};
					stream.rootSignature.value = rootSig;
					stream.ms.value = { msBytes.data(), msBytes.size() };
					stream.ps.value = { a_ps.data(), a_ps.size() };
					stream.blend.value.AlphaToCoverageEnable = FALSE;
					stream.blend.value.IndependentBlendEnable = FALSE;
					stream.blend.value.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
					stream.sampleMask.value = UINT_MAX;
					stream.rasterizer.value.FillMode = D3D12_FILL_MODE_SOLID;
					stream.rasterizer.value.CullMode = a_cull;
					stream.rasterizer.value.FrontCounterClockwise = TRUE;
					stream.rasterizer.value.DepthClipEnable = TRUE;
					stream.depthStencil.value.DepthEnable = TRUE;
					stream.depthStencil.value.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
					stream.depthStencil.value.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
					stream.depthStencil.value.StencilEnable = FALSE;
					stream.rtFormats.value.NumRenderTargets = 1u;
					stream.rtFormats.value.RTFormats[0] = DXGI_FORMAT_R32_UINT;
					stream.dsvFormat.value = DXGI_FORMAT_D32_FLOAT;
					stream.sampleDesc.value = { 1u, 0u };

					D3D12_PIPELINE_STATE_STREAM_DESC desc{ sizeof(stream), &stream };
					const HRESULT hr = dev2->CreatePipelineState(&desc, IID_PPV_ARGS(a_out.put()));
					if (FAILED(hr) || !a_out) {
						L->warn("DistantNaniteD3D12: Mesh Shader PSO '{}' failed (hr={:#010x}); using VS fallback.",
							a_name, static_cast<std::uint32_t>(hr));
						return false;
					}
					render::d3d12::SetD3D12ObjectName(a_out.get(), a_name);
					return true;
				};

				if (buildMeshPso(msOpaquePsBytes, D3D12_CULL_MODE_BACK, "NaniteVis/MeshPSO.Opaque1S", newMeshPsos[0]) &&
					buildMeshPso(msOpaquePsBytes, D3D12_CULL_MODE_NONE, "NaniteVis/MeshPSO.Opaque2S", newMeshPsos[1]) &&
					buildMeshPso(msAlphaPsBytes, D3D12_CULL_MODE_BACK, "NaniteVis/MeshPSO.Alpha1S", newMeshPsos[2]) &&
					buildMeshPso(msAlphaPsBytes, D3D12_CULL_MODE_NONE, "NaniteVis/MeshPSO.Alpha2S", newMeshPsos[3])) {
					if (!_dispatchMeshSig) {
						D3D12_INDIRECT_ARGUMENT_DESC arg{};
						arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
						D3D12_COMMAND_SIGNATURE_DESC sigDesc{};
						sigDesc.ByteStride = 16u;  // 16-byte aligned uint4(gx, gy, 1, count)
						sigDesc.NumArgumentDescs = 1;
						sigDesc.pArgumentDescs = &arg;
						if (SUCCEEDED(dev->CreateCommandSignature(&sigDesc, nullptr, IID_PPV_ARGS(_dispatchMeshSig.put()))) && _dispatchMeshSig) {
							render::d3d12::SetD3D12ObjectName(_dispatchMeshSig.get(), "NaniteVis/DispatchMeshSignature");
						}
					}
					meshReady = (_dispatchMeshSig != nullptr);
				}
			}
		}

		if (!_dispatchSig) {
			D3D12_INDIRECT_ARGUMENT_DESC arg{};
			arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
			D3D12_COMMAND_SIGNATURE_DESC sigDesc{};
			sigDesc.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
			sigDesc.NumArgumentDescs = 1;
			sigDesc.pArgumentDescs = &arg;
			if (FAILED(dev->CreateCommandSignature(&sigDesc, nullptr, IID_PPV_ARGS(_dispatchSig.put())))) {
				_pipelinesFailed = true;
				return false;
			}
			render::d3d12::SetD3D12ObjectName(_dispatchSig.get(), "NaniteVis/DispatchSignature");
		}

		if (!_drawSig) {
			D3D12_INDIRECT_ARGUMENT_DESC arg{};
			arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
			D3D12_COMMAND_SIGNATURE_DESC sigDesc{};
			sigDesc.ByteStride = sizeof(D3D12_DRAW_ARGUMENTS);
			sigDesc.NumArgumentDescs = 1;
			sigDesc.pArgumentDescs = &arg;
			if (FAILED(dev->CreateCommandSignature(&sigDesc, nullptr, IID_PPV_ARGS(_drawSig.put())))) {
				_pipelinesFailed = true;
				return false;
			}
			render::d3d12::SetD3D12ObjectName(_drawSig.get(), "NaniteVis/DrawSignature");
		}

		if (!_dsvHeap) {
			D3D12_DESCRIPTOR_HEAP_DESC hd{};
			hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
			hd.NumDescriptors = 1;
			if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(_dsvHeap.put())))) {
				_pipelinesFailed = true;
				return false;
			}
			render::d3d12::SetD3D12ObjectName(_dsvHeap.get(), "NaniteVis/DsvHeap");
		}

		if (!_rtvHeap) {
			D3D12_DESCRIPTOR_HEAP_DESC hd{};
			hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
			hd.NumDescriptors = 1;
			if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(_rtvHeap.put())))) {
				_pipelinesFailed = true;
				return false;
			}
			render::d3d12::SetD3D12ObjectName(_rtvHeap.get(), "NaniteVis/RtvHeap");
		}

		if (!_submissionsReady) {
			try {
				backend.CreateSubmissions(_submissions, "NaniteVis");
				_submissionsReady = true;
			} catch (...) {
				_pipelinesFailed = true;
				return false;
			}
		}

		// Retire any previous graphics PSOs safely if this was a hot-reload.
		const std::uint64_t retireFence = backend.NextRetireFenceValue();
		if (_depthSeedPso)
			backend.DeferredRelease().EnqueueObject(std::move(_depthSeedPso), retireFence);
		for (auto& p : _hwPsos) {
			if (p)
				backend.DeferredRelease().EnqueueObject(std::move(p), retireFence);
		}
		for (auto& p : _meshPsos) {
			if (p)
				backend.DeferredRelease().EnqueueObject(std::move(p), retireFence);
		}

		_cullPso = cullPso;
		_swRasterPso = swRasterPso;
		_exportPso = exportPso;
		_depthSeedPso = std::move(newSeedPso);
		_hwPsos = std::move(newHwPsos);
		if (meshReady) {
			_meshPsos = std::move(newMeshPsos);
			if (!_meshShadersActive) {
				L->info("DistantNaniteD3D12: SM6.6 Hardware Mesh Shader pipeline active (Zero-LDS 32t + 2D Indirect DispatchMesh).");
			}
		}
		_meshShadersActive = meshReady;
		const bool swNowActive = (swRasterPso != nullptr);
		if (swNowActive && !_swRasterActive) {
			L->info("DistantNaniteD3D12: O2-5 Hybrid SW Raster (SM6.6 Int64 InterlockedMax) active for <36px opaque micro-clusters.");
		}
		_swRasterActive = swNowActive;
		_pipelinesReady = true;
		_pipelinesFailed = false;
		return true;
	}

	bool DistantNaniteD3D12::ReloadShaders(std::string* a_error) noexcept
	{
		if (!IsSupported())
			return false;
		_pipelinesFailed = false;
		return EnsurePipelines(/*a_preferRuntimeDxc=*/true, a_error);
	}

	bool DistantNaniteD3D12::CreateDefaultBufferAndUpload(
		const void* a_data,
		std::uint64_t a_bytes,
		std::uint32_t a_stride,
		bool a_isRaw,
		std::string_view a_name,
		BufferSlot& a_out,
		std::uint64_t a_trailingPadBytes) noexcept
	{
		auto& backend = render::D3D12Backend::Get();
		auto* dev = backend.GetD3D12Device();
		if (!dev || !a_data || a_bytes == 0)
			return false;

		const std::uint64_t allocBytes = ((a_bytes + a_trailingPadBytes) + 15ull) & ~15ull;

		const D3D12_HEAP_PROPERTIES defaultHeap{ .Type = D3D12_HEAP_TYPE_DEFAULT, .CreationNodeMask = 1, .VisibleNodeMask = 1 };
		const D3D12_HEAP_PROPERTIES uploadHeap{ .Type = D3D12_HEAP_TYPE_UPLOAD, .CreationNodeMask = 1, .VisibleNodeMask = 1 };

		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = allocBytes;
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.Format = DXGI_FORMAT_UNKNOWN;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		desc.Flags = D3D12_RESOURCE_FLAG_NONE;

		winrt::com_ptr<ID3D12Resource> dst;
		winrt::com_ptr<ID3D12Resource> upload;
		if (FAILED(dev->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(dst.put()))) ||
			FAILED(dev->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(upload.put())))) {
			return false;
		}
		render::d3d12::SetD3D12ObjectName(dst.get(), a_name);

		void* mapped = nullptr;
		const D3D12_RANGE readRange{ 0, 0 };
		if (FAILED(upload->Map(0, &readRange, &mapped)) || !mapped)
			return false;
		std::memcpy(mapped, a_data, static_cast<std::size_t>(a_bytes));
		if (allocBytes > a_bytes) {
			std::memset(static_cast<std::uint8_t*>(mapped) + a_bytes, 0, static_cast<std::size_t>(allocBytes - a_bytes));
		}
		upload->Unmap(0, nullptr);

		winrt::com_ptr<ID3D12CommandAllocator> alloc;
		winrt::com_ptr<ID3D12GraphicsCommandList> list;
		if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.put()))) ||
			FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.get(), nullptr, IID_PPV_ARGS(list.put())))) {
			return false;
		}
		list->CopyBufferRegion(dst.get(), 0, upload.get(), 0, allocBytes);
		const auto toRead = MakeTransition(dst.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		list->ResourceBarrier(1, &toRead);
		if (FAILED(list->Close()))
			return false;

		ID3D12CommandList* lists[]{ list.get() };
		backend.GetCommandQueue()->ExecuteCommandLists(1, lists);
		std::uint64_t fence = 0;
		if (FAILED(backend.Queues().SignalInternal(render::d3d12::QueueType::kDirect, fence)) ||
			FAILED(backend.Queues().WaitInternalBounded(fence))) {
			return false;
		}

		const auto srvAlloc = backend.Descriptors().AllocatePersistent();
		if (!srvAlloc.Valid())
			return false;

		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		if (a_isRaw) {
			srvDesc.Format = DXGI_FORMAT_R32_TYPELESS;
			srvDesc.Buffer.FirstElement = 0;
			srvDesc.Buffer.NumElements = static_cast<UINT>(allocBytes / 4ull);
			srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		} else {
			srvDesc.Format = DXGI_FORMAT_UNKNOWN;
			srvDesc.Buffer.FirstElement = 0;
			srvDesc.Buffer.NumElements = static_cast<UINT>(allocBytes / a_stride);
			srvDesc.Buffer.StructureByteStride = a_stride;
		}
		dev->CreateShaderResourceView(dst.get(), &srvDesc, srvAlloc.cpu);

		a_out.resource = std::move(dst);
		a_out.srvIndex = srvAlloc.index;
		a_out.byteSize = allocBytes;
		return true;
	}

	bool DistantNaniteD3D12::CreateUavBuffer(
		std::uint64_t a_bytes,
		std::uint32_t a_stride,
		bool a_isRaw,
		bool a_alsoCreateSrv,
		std::string_view a_name,
		BufferSlot& a_out) noexcept
	{
		auto& backend = render::D3D12Backend::Get();
		auto* dev = backend.GetD3D12Device();
		if (!dev || a_bytes == 0)
			return false;

		const std::uint64_t allocBytes = (a_bytes + 15ull) & ~15ull;
		const D3D12_HEAP_PROPERTIES defaultHeap{ .Type = D3D12_HEAP_TYPE_DEFAULT, .CreationNodeMask = 1, .VisibleNodeMask = 1 };

		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = allocBytes;
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.Format = DXGI_FORMAT_UNKNOWN;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

		winrt::com_ptr<ID3D12Resource> res;
		if (FAILED(dev->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(res.put())))) {
			return false;
		}
		render::d3d12::SetD3D12ObjectName(res.get(), a_name);

		const auto uavAlloc = backend.Descriptors().AllocatePersistent();
		if (!uavAlloc.Valid())
			return false;

		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		if (a_isRaw) {
			uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
			uavDesc.Buffer.FirstElement = 0;
			uavDesc.Buffer.NumElements = static_cast<UINT>(allocBytes / 4ull);
			uavDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		} else {
			uavDesc.Format = DXGI_FORMAT_UNKNOWN;
			uavDesc.Buffer.FirstElement = 0;
			uavDesc.Buffer.NumElements = static_cast<UINT>(allocBytes / a_stride);
			uavDesc.Buffer.StructureByteStride = a_stride;
		}
		dev->CreateUnorderedAccessView(res.get(), nullptr, &uavDesc, uavAlloc.cpu);

		std::uint32_t srvIdx = render::d3d12::kInvalidDescriptorIndex;
		if (a_alsoCreateSrv) {
			const auto srvAlloc = backend.Descriptors().AllocatePersistent();
			if (!srvAlloc.Valid()) {
				backend.Descriptors().FreePersistent(uavAlloc.index);
				return false;
			}
			D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			if (a_isRaw) {
				srvDesc.Format = DXGI_FORMAT_R32_TYPELESS;
				srvDesc.Buffer.FirstElement = 0;
				srvDesc.Buffer.NumElements = static_cast<UINT>(allocBytes / 4ull);
				srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
			} else {
				srvDesc.Format = DXGI_FORMAT_UNKNOWN;
				srvDesc.Buffer.FirstElement = 0;
				srvDesc.Buffer.NumElements = static_cast<UINT>(allocBytes / a_stride);
				srvDesc.Buffer.StructureByteStride = a_stride;
			}
			dev->CreateShaderResourceView(res.get(), &srvDesc, srvAlloc.cpu);
			srvIdx = srvAlloc.index;
		}

		a_out.resource = std::move(res);
		a_out.srvIndex = srvIdx;
		a_out.uavIndex = uavAlloc.index;
		a_out.byteSize = allocBytes;
		return true;
	}

	bool DistantNaniteD3D12::UploadUint4Texture2D(
		const void* a_data,
		std::uint64_t a_bytes,
		std::uint32_t a_width,
		std::uint64_t a_trailingPadBytes,
		std::string_view a_name,
		BufferSlot& a_out) noexcept
	{
		auto& backend = render::D3D12Backend::Get();
		auto* dev = backend.GetD3D12Device();
		if (!dev || !a_data || a_bytes == 0 || a_width == 0)
			return false;

		const std::uint64_t totalTexels = ((a_bytes + a_trailingPadBytes) + 15ull) / 16ull;
		const std::uint32_t height = static_cast<std::uint32_t>((totalTexels + a_width - 1ull) / a_width);
		if (height == 0 || height > 16384u)
			return false;

		const D3D12_HEAP_PROPERTIES defaultHeap{ .Type = D3D12_HEAP_TYPE_DEFAULT, .CreationNodeMask = 1, .VisibleNodeMask = 1 };
		const D3D12_HEAP_PROPERTIES uploadHeap{ .Type = D3D12_HEAP_TYPE_UPLOAD, .CreationNodeMask = 1, .VisibleNodeMask = 1 };

		D3D12_RESOURCE_DESC texDesc{};
		texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		texDesc.Width = a_width;
		texDesc.Height = height;
		texDesc.DepthOrArraySize = 1;
		texDesc.MipLevels = 1;
		texDesc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
		texDesc.SampleDesc.Count = 1;
		texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

		winrt::com_ptr<ID3D12Resource> dst;
		if (FAILED(dev->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(dst.put()))))
			return false;
		render::d3d12::SetD3D12ObjectName(dst.get(), a_name);

		D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
		UINT numRows = 0;
		UINT64 rowSize = 0;
		UINT64 totalUploadBytes = 0;
		dev->GetCopyableFootprints(&texDesc, 0, 1, 0, &footprint, &numRows, &rowSize, &totalUploadBytes);
		if (totalUploadBytes == 0)
			return false;

		D3D12_RESOURCE_DESC upDesc{};
		upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		upDesc.Width = totalUploadBytes;
		upDesc.Height = 1;
		upDesc.DepthOrArraySize = 1;
		upDesc.MipLevels = 1;
		upDesc.SampleDesc.Count = 1;
		upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

		winrt::com_ptr<ID3D12Resource> upload;
		if (FAILED(dev->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &upDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(upload.put()))))
			return false;

		void* mapped = nullptr;
		const D3D12_RANGE readRange{ 0, 0 };
		if (FAILED(upload->Map(0, &readRange, &mapped)) || !mapped)
			return false;

		const std::uint64_t srcRowBytes = static_cast<std::uint64_t>(a_width) * 16ull;
		const auto* srcBase = static_cast<const std::uint8_t*>(a_data);
		auto* dstBase = static_cast<std::uint8_t*>(mapped);
		for (UINT r = 0; r < numRows; ++r) {
			auto* dstRow = dstBase + footprint.Offset + static_cast<std::size_t>(r) * footprint.Footprint.RowPitch;
			const std::uint64_t srcOff = static_cast<std::uint64_t>(r) * srcRowBytes;
			if (srcOff < a_bytes) {
				const std::size_t copyBytes = static_cast<std::size_t>((std::min)(srcRowBytes, a_bytes - srcOff));
				std::memcpy(dstRow, srcBase + srcOff, copyBytes);
				if (copyBytes < srcRowBytes)
					std::memset(dstRow + copyBytes, 0, static_cast<std::size_t>(srcRowBytes - copyBytes));
			} else {
				std::memset(dstRow, 0, static_cast<std::size_t>(srcRowBytes));
			}
		}
		upload->Unmap(0, nullptr);

		winrt::com_ptr<ID3D12CommandAllocator> alloc;
		winrt::com_ptr<ID3D12GraphicsCommandList> list;
		if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.put()))) ||
			FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.get(), nullptr, IID_PPV_ARGS(list.put()))))
			return false;

		D3D12_TEXTURE_COPY_LOCATION dstLoc{};
		dstLoc.pResource = dst.get();
		dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dstLoc.SubresourceIndex = 0;

		D3D12_TEXTURE_COPY_LOCATION srcLoc{};
		srcLoc.pResource = upload.get();
		srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		srcLoc.PlacedFootprint = footprint;

		list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
		const auto toRead = MakeTransition(dst.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		list->ResourceBarrier(1, &toRead);
		if (FAILED(list->Close()))
			return false;

		ID3D12CommandList* lists[]{ list.get() };
		backend.GetCommandQueue()->ExecuteCommandLists(1, lists);
		std::uint64_t fence = 0;
		if (FAILED(backend.Queues().SignalInternal(render::d3d12::QueueType::kDirect, fence)) ||
			FAILED(backend.Queues().WaitInternalBounded(fence)))
			return false;

		const auto srvAlloc = backend.Descriptors().AllocatePersistent();
		if (!srvAlloc.Valid())
			return false;

		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MostDetailedMip = 0;
		srvDesc.Texture2D.MipLevels = 1;
		dev->CreateShaderResourceView(dst.get(), &srvDesc, srvAlloc.cpu);

		a_out.resource = std::move(dst);
		a_out.srvIndex = srvAlloc.index;
		a_out.byteSize = static_cast<std::uint64_t>(a_width) * height * 16ull;
		return true;
	}

	bool DistantNaniteD3D12::UploadBc16AtlasArray(
		const std::vector<std::uint8_t>& a_packed,
		std::uint16_t a_dim,
		std::uint16_t a_mips,
		std::uint16_t a_slices,
		DXGI_FORMAT a_format,
		std::string_view a_name,
		BufferSlot& a_out) noexcept
	{
		auto& backend = render::D3D12Backend::Get();
		auto* dev = backend.GetD3D12Device();
		if (!dev || a_packed.empty() || a_dim == 0 || a_mips == 0 || a_slices == 0)
			return false;

		const D3D12_HEAP_PROPERTIES defaultHeap{ .Type = D3D12_HEAP_TYPE_DEFAULT, .CreationNodeMask = 1, .VisibleNodeMask = 1 };
		const D3D12_HEAP_PROPERTIES uploadHeap{ .Type = D3D12_HEAP_TYPE_UPLOAD, .CreationNodeMask = 1, .VisibleNodeMask = 1 };

		D3D12_RESOURCE_DESC texDesc{};
		texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		texDesc.Width = a_dim;
		texDesc.Height = a_dim;
		texDesc.DepthOrArraySize = a_slices;
		texDesc.MipLevels = a_mips;
		texDesc.Format = a_format;
		texDesc.SampleDesc.Count = 1;
		texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

		winrt::com_ptr<ID3D12Resource> dst;
		if (FAILED(dev->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(dst.put()))))
			return false;
		render::d3d12::SetD3D12ObjectName(dst.get(), a_name);

		const UINT numSubresources = static_cast<UINT>(a_slices) * a_mips;
		std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts(numSubresources);
		std::vector<UINT> numRows(numSubresources);
		std::vector<UINT64> rowSizes(numSubresources);
		UINT64 totalUploadBytes = 0;
		dev->GetCopyableFootprints(&texDesc, 0, numSubresources, 0, layouts.data(), numRows.data(), rowSizes.data(), &totalUploadBytes);
		if (totalUploadBytes == 0)
			return false;

		D3D12_RESOURCE_DESC upDesc{};
		upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		upDesc.Width = totalUploadBytes;
		upDesc.Height = 1;
		upDesc.DepthOrArraySize = 1;
		upDesc.MipLevels = 1;
		upDesc.SampleDesc.Count = 1;
		upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

		winrt::com_ptr<ID3D12Resource> upload;
		if (FAILED(dev->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &upDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(upload.put()))))
			return false;

		void* mapped = nullptr;
		const D3D12_RANGE readRange{ 0, 0 };
		if (FAILED(upload->Map(0, &readRange, &mapped)) || !mapped)
			return false;

		std::size_t srcOff = 0;
		auto* dstBase = static_cast<std::uint8_t*>(mapped);
		for (std::uint16_t s = 0; s < a_slices; ++s) {
			for (std::uint16_t m = 0; m < a_mips; ++m) {
				const UINT subIdx = static_cast<UINT>(s) * a_mips + m;
				const std::uint32_t d = (std::max)(1u, static_cast<std::uint32_t>(a_dim) >> m);
				const std::uint32_t blocks = (std::max)(1u, (d + 3u) / 4u);
				const std::uint32_t srcRowPitch = blocks * 16u;
				const std::size_t srcSliceBytes = static_cast<std::size_t>(srcRowPitch) * blocks;
				if (srcOff + srcSliceBytes > a_packed.size()) {
					upload->Unmap(0, nullptr);
					return false;
				}
				const auto& fp = layouts[subIdx];
				const UINT rows = (std::min)(numRows[subIdx], blocks);
				const std::size_t copyBytes = (std::min)(static_cast<std::size_t>(srcRowPitch), static_cast<std::size_t>(rowSizes[subIdx]));
				for (UINT r = 0; r < rows; ++r) {
					std::memcpy(
						dstBase + fp.Offset + static_cast<std::size_t>(r) * fp.Footprint.RowPitch,
						a_packed.data() + srcOff + static_cast<std::size_t>(r) * srcRowPitch,
						copyBytes);
				}
				srcOff += srcSliceBytes;
			}
		}
		upload->Unmap(0, nullptr);

		winrt::com_ptr<ID3D12CommandAllocator> alloc;
		winrt::com_ptr<ID3D12GraphicsCommandList> list;
		if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.put()))) ||
			FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.get(), nullptr, IID_PPV_ARGS(list.put()))))
			return false;

		for (UINT subIdx = 0; subIdx < numSubresources; ++subIdx) {
			D3D12_TEXTURE_COPY_LOCATION dstLoc{};
			dstLoc.pResource = dst.get();
			dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			dstLoc.SubresourceIndex = subIdx;

			D3D12_TEXTURE_COPY_LOCATION srcLoc{};
			srcLoc.pResource = upload.get();
			srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			srcLoc.PlacedFootprint = layouts[subIdx];

			list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
		}
		// Pixel shader reads AlbedoAtlas for hardware alpha-test cutout -> transition to PIXEL | NON_PIXEL SRV.
		const auto toRead = MakeTransition(
			dst.get(),
			D3D12_RESOURCE_STATE_COPY_DEST,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		list->ResourceBarrier(1, &toRead);
		if (FAILED(list->Close()))
			return false;

		ID3D12CommandList* lists[]{ list.get() };
		backend.GetCommandQueue()->ExecuteCommandLists(1, lists);
		std::uint64_t fence = 0;
		if (FAILED(backend.Queues().SignalInternal(render::d3d12::QueueType::kDirect, fence)) ||
			FAILED(backend.Queues().WaitInternalBounded(fence)))
			return false;

		const auto srvAlloc = backend.Descriptors().AllocatePersistent();
		if (!srvAlloc.Valid())
			return false;

		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = a_format;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2DArray.MostDetailedMip = 0;
		srvDesc.Texture2DArray.MipLevels = a_mips;
		srvDesc.Texture2DArray.FirstArraySlice = 0;
		srvDesc.Texture2DArray.ArraySize = a_slices;
		dev->CreateShaderResourceView(dst.get(), &srvDesc, srvAlloc.cpu);

		a_out.resource = std::move(dst);
		a_out.srvIndex = srvAlloc.index;
		a_out.byteSize = a_packed.size();
		return true;
	}

	bool DistantNaniteD3D12::UploadSnanAsset(
		const cs::nanite::SnanHeader& a_header,
		const std::vector<std::uint8_t>& a_meshes,
		const std::vector<std::uint8_t>& a_groups,
		const std::vector<std::uint8_t>& a_clusters,
		const std::vector<std::uint8_t>& a_vertices,
		const std::vector<std::uint8_t>& a_triIndices,
		const std::vector<std::uint8_t>& a_instances,
		const std::vector<std::uint8_t>& a_materials,
		const std::vector<std::uint8_t>& a_albedoAtlas,
		const render::d3d12::SharedChannelTexture* a_sharedAlbedoAtlas,
		const render::d3d12::SharedChannelTexture* a_sharedVertices,
		const render::d3d12::SharedChannelTexture* a_sharedTriIndices) noexcept
	{
		ReleaseSnanAsset();
		if (!IsSupported() || !EnsurePipelines())
			return false;

		auto& backend = render::D3D12Backend::Get();

		const bool hasSharedVerts = a_sharedVertices && a_sharedVertices->resource12 &&
		                            a_sharedVertices->srvIndex12 != render::d3d12::kInvalidDescriptorIndex;
		const bool hasSharedTris = a_sharedTriIndices && a_sharedTriIndices->resource12 &&
		                           a_sharedTriIndices->srvIndex12 != render::d3d12::kInvalidDescriptorIndex;

		if (!CreateDefaultBufferAndUpload(a_meshes.data(), a_meshes.size(), sizeof(cs::nanite::SnanMesh), false, "NaniteVis/Meshes", _meshes) ||
			!CreateDefaultBufferAndUpload(a_groups.data(), a_groups.size(), sizeof(cs::nanite::SnanClusterGroup), false, "NaniteVis/Groups", _groups) ||
			!CreateDefaultBufferAndUpload(a_clusters.data(), a_clusters.size(), sizeof(cs::nanite::SnanCluster), false, "NaniteVis/Clusters", _clusters) ||
			(!hasSharedVerts && !UploadUint4Texture2D(a_vertices.data(), a_vertices.size(), kSharedVertTexWidth, static_cast<std::uint64_t>(cs::nanite::kMaxClusterVerts) * sizeof(cs::nanite::SnanVertex), "NaniteVis/Vertices", _vertices)) ||
			(!hasSharedTris && !UploadUint4Texture2D(a_triIndices.data(), a_triIndices.size(), kSharedTriTexWidth, 16ull, "NaniteVis/TriIndices", _triIndices)) ||
			!CreateDefaultBufferAndUpload(a_instances.data(), a_instances.size(), sizeof(cs::nanite::SnanInstance), false, "NaniteVis/Instances", _instances) ||
			!CreateDefaultBufferAndUpload(a_materials.data(), a_materials.size(), sizeof(cs::nanite::SnanMaterial), false, "NaniteVis/Materials", _materials)) {
			ReleaseSnanAsset();
			L->warn("DistantNaniteD3D12: failed uploading .snan buffers to D3D12.");
			return false;
		}

		const bool hasSharedAlbedo = a_sharedAlbedoAtlas && a_sharedAlbedoAtlas->resource12 &&
		                             a_sharedAlbedoAtlas->srvIndex12 != render::d3d12::kInvalidDescriptorIndex;
		if (!hasSharedAlbedo && a_header.albedoSliceCount > 0 && !a_albedoAtlas.empty()) {
			if (!UploadBc16AtlasArray(
					a_albedoAtlas,
					a_header.atlasSize,
					a_header.atlasMipCount,
					a_header.albedoSliceCount,
					static_cast<DXGI_FORMAT>(a_header.albedoDxgiFormat),
					"NaniteVis/AlbedoAtlas",
					_albedoAtlas)) {
				L->warn("DistantNaniteD3D12: AlbedoAtlas upload failed; falling back to D3D11.");
				ReleaseSnanAsset();
				return false;
			}
		}

		if (!_cellMask.resource) {
			const D3D12_HEAP_PROPERTIES defaultHeap{ .Type = D3D12_HEAP_TYPE_DEFAULT, .CreationNodeMask = 1, .VisibleNodeMask = 1 };
			D3D12_RESOURCE_DESC cmDesc{};
			cmDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			cmDesc.Width = kCellMaskGpuWords * sizeof(std::uint32_t);
			cmDesc.Height = 1;
			cmDesc.DepthOrArraySize = 1;
			cmDesc.MipLevels = 1;
			cmDesc.SampleDesc.Count = 1;
			cmDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			if (FAILED(backend.GetD3D12Device()->CreateCommittedResource(
					&defaultHeap, D3D12_HEAP_FLAG_NONE, &cmDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(_cellMask.resource.put())))) {
				ReleaseSnanAsset();
				return false;
			}
			render::d3d12::SetD3D12ObjectName(_cellMask.resource.get(), "NaniteVis/CellMask");
			const auto alloc = backend.Descriptors().AllocatePersistent();
			if (!alloc.Valid()) {
				ReleaseSnanAsset();
				return false;
			}
			D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = DXGI_FORMAT_UNKNOWN;
			srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srvDesc.Buffer.FirstElement = 0;
			srvDesc.Buffer.NumElements = kCellMaskGpuWords;
			srvDesc.Buffer.StructureByteStride = sizeof(std::uint32_t);
			backend.GetD3D12Device()->CreateShaderResourceView(_cellMask.resource.get(), &srvDesc, alloc.cpu);
			_cellMask.srvIndex = alloc.index;
			_cellMask.byteSize = cmDesc.Width;
			_cellMask.state = D3D12_RESOURCE_STATE_COMMON;
			_uploadedCellMaskGen = 0;
		}

		if (!_counters.resource &&
			(!CreateUavBuffer(kCountersBytes, 4u, true, true, "NaniteVis/Counters", _counters) ||
				!CreateUavBuffer(static_cast<std::uint64_t>(kMaxCandidates) * 8ull, 8u, false, false, "NaniteVis/Candidates", _candidates) ||
				!CreateUavBuffer(static_cast<std::uint64_t>(kMaxVisibleClusters) * 8ull, 8u, false, true, "NaniteVis/VisibleClusters", _visibleClusters))) {
			ReleaseSnanAsset();
			return false;
		}

		if (!_indirectArgs.resource) {
			const D3D12_HEAP_PROPERTIES defaultHeap{ .Type = D3D12_HEAP_TYPE_DEFAULT, .CreationNodeMask = 1, .VisibleNodeMask = 1 };
			D3D12_RESOURCE_DESC iaDesc{};
			iaDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			iaDesc.Width = kCountersBytes;
			iaDesc.Height = 1;
			iaDesc.DepthOrArraySize = 1;
			iaDesc.MipLevels = 1;
			iaDesc.SampleDesc.Count = 1;
			iaDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			if (FAILED(backend.GetD3D12Device()->CreateCommittedResource(
					&defaultHeap, D3D12_HEAP_FLAG_NONE, &iaDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(_indirectArgs.resource.put())))) {
				ReleaseSnanAsset();
				return false;
			}
			render::d3d12::SetD3D12ObjectName(_indirectArgs.resource.get(), "NaniteVis/IndirectArgs");
			_indirectArgs.byteSize = iaDesc.Width;
		}

		if (!_sharedVisClustersTex) {
			// 1024x1024 R32G32B32A32_UINT (16 MiB): packs 2 (instanceId, clusterId) pairs per texel (.xy=even, .zw=odd) -> 2,097,152 clusters.
			D3D11_TEXTURE2D_DESC vcDesc{};
			vcDesc.Width = 1024u;
			vcDesc.Height = 1024u;
			vcDesc.MipLevels = 1u;
			vcDesc.ArraySize = 1u;
			vcDesc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
			vcDesc.SampleDesc.Count = 1u;
			vcDesc.Usage = D3D11_USAGE_DEFAULT;
			vcDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			_sharedVisClustersTex = backend.CreateSharedChannelTexture(
				vcDesc, "NaniteVis/SharedVisibleClusters", render::d3d12::SharedOrigin::kD3D11, true);
			if (!_sharedVisClustersTex) {
				ReleaseSnanAsset();
				return false;
			}
		}

		_header = a_header;
		_hasAsset = true;
		_assetVramBytes = _meshes.byteSize + _groups.byteSize + _clusters.byteSize +
		                  _vertices.byteSize + _triIndices.byteSize + _instances.byteSize + _materials.byteSize +
		                  _albedoAtlas.byteSize + _cellMask.byteSize + _counters.byteSize + _indirectArgs.byteSize +
		                  _candidates.byteSize + _visibleClusters.byteSize +
		                  (1024ull * 1024ull * 16ull);
		_vramBytes = _assetVramBytes + _revZTex.byteSize + _payloadTex.byteSize + _swVisBuf.byteSize +
		             (_sharedVisTex ? (static_cast<std::uint64_t>((_visWidth + 1u) / 2u) * _visHeight * 16ull) : 0ull);
		L->info("DistantNaniteD3D12: uploaded .snan SM6.6 Hybrid VisBuffer assets ({:.1f} MiB extra, Vertices={}, TriIndices={}, AlbedoAtlas={}, MeshShader={}, SwRaster={}).",
			static_cast<double>(_assetVramBytes) / (1024.0 * 1024.0),
			hasSharedVerts ? "shared-zero-copy" : std::format("{:.1f} MiB", static_cast<double>(_vertices.byteSize) / (1024.0 * 1024.0)),
			hasSharedTris ? "shared-zero-copy" : std::format("{:.1f} MiB", static_cast<double>(_triIndices.byteSize) / (1024.0 * 1024.0)),
			hasSharedAlbedo ? "shared-zero-copy" : std::format("{:.1f} MiB", static_cast<double>(_albedoAtlas.byteSize) / (1024.0 * 1024.0)),
			_meshShadersActive ? "ON" : "VS-fallback",
			_swRasterActive ? "ON" : "OFF");
		return true;
	}

	bool DistantNaniteD3D12::EnsureWorkingTargets(std::uint32_t a_width, std::uint32_t a_height) noexcept
	{
		if (a_width == 0 || a_height == 0 || !_dsvHeap || !_rtvHeap)
			return false;
		if (_revZTex.resource && _payloadTex.resource && _sharedVisTex &&
			(!_swRasterActive || _swVisBuf.resource) &&
			_visWidth == a_width && _visHeight == a_height)
			return true;

		auto& backend = render::D3D12Backend::Get();
		auto* dev = backend.GetD3D12Device();
		if (!dev)
			return false;

		const std::uint64_t retireFence = backend.NextRetireFenceValue();
		_revZTex.Retire(backend.DeferredRelease(), backend.Descriptors(), retireFence);
		_payloadTex.Retire(backend.DeferredRelease(), backend.Descriptors(), retireFence);
		_swVisBuf.Retire(backend.DeferredRelease(), backend.Descriptors(), retireFence);
		if (_sharedVisTex) {
			_sharedVisTex->RetireDeferred(backend.DeferredRelease(), &backend.Descriptors(), retireFence);
			_sharedVisTex.reset();
		}
		_visWidth = 0;
		_visHeight = 0;
		_swVisNeedsClear = false;

		const D3D12_HEAP_PROPERTIES defaultHeap{ .Type = D3D12_HEAP_TYPE_DEFAULT, .CreationNodeMask = 1, .VisibleNodeMask = 1 };

		// 1. Internal Reverse-Z D32_FLOAT DSV + R32_FLOAT SRV (enables full hardware Hi-Z & Early-Z).
		{
			D3D12_RESOURCE_DESC dd{};
			dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			dd.Width = a_width;
			dd.Height = a_height;
			dd.DepthOrArraySize = 1;
			dd.MipLevels = 1;
			dd.Format = DXGI_FORMAT_R32_TYPELESS;
			dd.SampleDesc.Count = 1;
			dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
			D3D12_CLEAR_VALUE cv{};
			cv.Format = DXGI_FORMAT_D32_FLOAT;
			cv.DepthStencil.Depth = 0.0f;
			winrt::com_ptr<ID3D12Resource> res;
			if (FAILED(dev->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_COMMON, &cv, IID_PPV_ARGS(res.put()))))
				return false;
			render::d3d12::SetD3D12ObjectName(res.get(), "NaniteVis/HwRevZ");

			D3D12_DEPTH_STENCIL_VIEW_DESC dsvd{};
			dsvd.Format = DXGI_FORMAT_D32_FLOAT;
			dsvd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
			dev->CreateDepthStencilView(res.get(), &dsvd, _dsvHeap->GetCPUDescriptorHandleForHeapStart());

			const auto srvAlloc = backend.Descriptors().AllocatePersistent();
			if (!srvAlloc.Valid())
				return false;
			D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
			srvd.Format = DXGI_FORMAT_R32_FLOAT;
			srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srvd.Texture2D.MipLevels = 1;
			dev->CreateShaderResourceView(res.get(), &srvd, srvAlloc.cpu);

			_revZTex.resource = std::move(res);
			_revZTex.srvIndex = srvAlloc.index;
			_revZTex.byteSize = static_cast<std::uint64_t>(a_width) * a_height * 4ull;
		}

		// 2. Internal R32_UINT Payload RTV + SRV (4 B/px single RT, DCC fast-clear to 0).
		{
			D3D12_RESOURCE_DESC rd{};
			rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			rd.Width = a_width;
			rd.Height = a_height;
			rd.DepthOrArraySize = 1;
			rd.MipLevels = 1;
			rd.Format = DXGI_FORMAT_R32_UINT;
			rd.SampleDesc.Count = 1;
			rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
			D3D12_CLEAR_VALUE cv{};
			cv.Format = DXGI_FORMAT_R32_UINT;
			winrt::com_ptr<ID3D12Resource> res;
			if (FAILED(dev->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, &cv, IID_PPV_ARGS(res.put())))) {
				_revZTex.Retire(backend.DeferredRelease(), backend.Descriptors(), retireFence);
				return false;
			}
			render::d3d12::SetD3D12ObjectName(res.get(), "NaniteVis/HwPayload");

			D3D12_RENDER_TARGET_VIEW_DESC rtvd{};
			rtvd.Format = DXGI_FORMAT_R32_UINT;
			rtvd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
			dev->CreateRenderTargetView(res.get(), &rtvd, _rtvHeap->GetCPUDescriptorHandleForHeapStart());

			const auto srvAlloc = backend.Descriptors().AllocatePersistent();
			if (!srvAlloc.Valid()) {
				_revZTex.Retire(backend.DeferredRelease(), backend.Descriptors(), retireFence);
				return false;
			}
			D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
			srvd.Format = DXGI_FORMAT_R32_UINT;
			srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srvd.Texture2D.MipLevels = 1;
			dev->CreateShaderResourceView(res.get(), &srvd, srvAlloc.cpu);

			_payloadTex.resource = std::move(res);
			_payloadTex.srvIndex = srvAlloc.index;
			_payloadTex.byteSize = static_cast<std::uint64_t>(a_width) * a_height * 4ull;
		}

		// 3. 2-pixel-packed SharedVisTex (R32G32B32A32_UINT: .xy = even X, .zw = odd X) for single-load D3D11 Resolve.
		const std::uint32_t packedTexW = (a_width + 1u) / 2u;
		D3D11_TEXTURE2D_DESC visDesc{};
		visDesc.Width = packedTexW;
		visDesc.Height = a_height;
		visDesc.MipLevels = 1u;
		visDesc.ArraySize = 1u;
		visDesc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
		visDesc.SampleDesc.Count = 1u;
		visDesc.Usage = D3D11_USAGE_DEFAULT;
		visDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		_sharedVisTex = backend.CreateSharedChannelTexture(
			visDesc, "NaniteVis/SharedVisTex", render::d3d12::SharedOrigin::kD3D11, true);
		if (!_sharedVisTex) {
			_revZTex.Retire(backend.DeferredRelease(), backend.Descriptors(), retireFence);
			_payloadTex.Retire(backend.DeferredRelease(), backend.Descriptors(), retireFence);
			return false;
		}

		// 4. O2-5: 64-bit Software Rasterizer VisBuffer (RWStructuredBuffer<uint64_t>, self-cleaning in ExportCS).
		if (_swRasterActive) {
			const std::uint64_t swBytes = static_cast<std::uint64_t>(a_width) * a_height * sizeof(std::uint64_t);
			if (!CreateUavBuffer(swBytes, sizeof(std::uint64_t), false, false, "NaniteVis/SwVis64", _swVisBuf)) {
				L->warn("DistantNaniteD3D12: SwVis64 allocation failed; disabling O2-5 SW Raster.");
				_swRasterActive = false;
			} else {
				_swVisNeedsClear = true;
			}
		}

		_visWidth = a_width;
		_visHeight = a_height;
		_vramBytes = _assetVramBytes + _revZTex.byteSize + _payloadTex.byteSize + _swVisBuf.byteSize +
		             static_cast<std::uint64_t>(packedTexW) * a_height * 16ull;
		return true;
	}

	void DistantNaniteD3D12::ReleaseSnanAsset() noexcept
	{
		_hasAsset = false;
		auto& backend = render::D3D12Backend::Get();
		const bool canDefer = backend.IsReady() && !backend.IsFaulted();
		const std::uint64_t fence = canDefer ? backend.NextRetireFenceValue() : 0ull;

		auto retireBuf = [&](BufferSlot& b) {
			if (canDefer) {
				b.Retire(backend.DeferredRelease(), backend.Descriptors(), fence);
			} else {
				(void)b.resource.detach();
				b.srvIndex = render::d3d12::kInvalidDescriptorIndex;
				b.uavIndex = render::d3d12::kInvalidDescriptorIndex;
				b.byteSize = 0;
			}
		};
		retireBuf(_meshes);
		retireBuf(_groups);
		retireBuf(_clusters);
		retireBuf(_vertices);
		retireBuf(_triIndices);
		retireBuf(_instances);
		retireBuf(_materials);
		retireBuf(_albedoAtlas);
		_assetVramBytes = 0;
		_vramBytes = _revZTex.byteSize + _payloadTex.byteSize +
		             (_sharedVisTex ? (static_cast<std::uint64_t>((_visWidth + 1u) / 2u) * _visHeight * 16ull) : 0ull);
	}

	void DistantNaniteD3D12::ReleaseAll() noexcept
	{
		ReleaseSnanAsset();
		auto& backend = render::D3D12Backend::Get();
		const bool canDefer = backend.IsReady() && !backend.IsFaulted();
		const std::uint64_t fence = canDefer ? backend.NextRetireFenceValue() : 0ull;

		auto retireBuf = [&](BufferSlot& b) {
			if (canDefer) {
				b.Retire(backend.DeferredRelease(), backend.Descriptors(), fence);
			} else {
				(void)b.resource.detach();
				b.srvIndex = render::d3d12::kInvalidDescriptorIndex;
				b.uavIndex = render::d3d12::kInvalidDescriptorIndex;
				b.byteSize = 0;
				b.state = D3D12_RESOURCE_STATE_COMMON;
			}
		};
		retireBuf(_cellMask);
		_uploadedCellMaskGen = 0;
		retireBuf(_counters);
		retireBuf(_indirectArgs);
		retireBuf(_candidates);
		retireBuf(_visibleClusters);
		retireBuf(_revZTex);
		retireBuf(_payloadTex);
		retireBuf(_swVisBuf);
		_swVisNeedsClear = false;

		if (_sharedVisClustersTex) {
			if (canDefer)
				_sharedVisClustersTex->RetireDeferred(backend.DeferredRelease(), &backend.Descriptors(), fence);
			else
				_sharedVisClustersTex->AbandonOnFault();
			_sharedVisClustersTex.reset();
		}
		if (_sharedVisTex) {
			if (canDefer)
				_sharedVisTex->RetireDeferred(backend.DeferredRelease(), &backend.Descriptors(), fence);
			else
				_sharedVisTex->AbandonOnFault();
			_sharedVisTex.reset();
		}
		for (auto& rec : _submissions) {
			if (canDefer) {
				backend.GetGpuTimer().ReleaseRecord(rec.timing);
				if (rec.commandList)
					backend.DeferredRelease().EnqueueObject(std::move(rec.commandList), fence);
				if (rec.commandList4)
					backend.DeferredRelease().EnqueueObject(std::move(rec.commandList4), fence);
				if (rec.allocator)
					backend.DeferredRelease().EnqueueObject(std::move(rec.allocator), fence);
			} else {
				(void)rec.commandList.detach();
				(void)rec.commandList4.detach();
				(void)rec.allocator.detach();
				rec.timing.Discard();
			}
		}
		_submissionsReady = false;

		auto retireObj = [&](auto& ptr) {
			if (!ptr)
				return;
			if (canDefer)
				backend.DeferredRelease().EnqueueObject(std::move(ptr), fence);
			else
				(void)ptr.detach();
		};
		retireObj(_depthSeedPso);
		for (auto& p : _hwPsos)
			retireObj(p);
		for (auto& p : _meshPsos)
			retireObj(p);
		retireObj(_dispatchSig);
		retireObj(_drawSig);
		retireObj(_dispatchMeshSig);
		retireObj(_dsvHeap);
		retireObj(_rtvHeap);

		_visWidth = 0;
		_visHeight = 0;
		_vramBytes = 0;
		_meshShadersActive = false;
		_swRasterActive = false;
		_swVisNeedsClear = false;
		_swRasterPso = nullptr;
		_pipelinesReady = false;
		_pipelinesFailed = false;
	}

	bool DistantNaniteD3D12::SubmitAsync(const NaniteVisDispatchParams& a_params, PendingAsyncVis& a_outPending) noexcept
	{
		a_outPending = {};
		if (!_hasAsset || !a_params.nearRevZ || !a_params.cellMaskData ||
			a_params.renderWidth == 0 || a_params.renderHeight == 0) {
			return false;
		}
		if (!IsSupported() || !EnsurePipelines() || !EnsureWorkingTargets(a_params.renderWidth, a_params.renderHeight)) {
			return false;
		}

		auto& backend = render::D3D12Backend::Get();
		render::d3d12::SubmissionRecord* sub = nullptr;
		const std::uint32_t frameSlot = _submissionCursor % render::d3d12::kFramesInFlight;
		if (FAILED(backend.AcquireSubmission(_submissions, _submissionCursor, sub)) || !sub) {
			return false;
		}

		const bool needCellMaskUpload =
			(a_params.cellMaskGeneration == 0u) ||
			(a_params.cellMaskGeneration != _uploadedCellMaskGen) ||
			(_cellMask.state != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		auto cbUpload = backend.Descriptors().AllocateUpload(frameSlot, sizeof(NaniteVisFrameCB), 256);
		decltype(cbUpload) cmUpload{};
		if (needCellMaskUpload) {
			const std::uint32_t copyWords = a_params.hasCellTransitions ? kCellMaskGpuWords : kCellMaskWords;
			cmUpload = backend.Descriptors().AllocateUpload(frameSlot, kCellMaskGpuWords * sizeof(std::uint32_t), 256);
			if (!cmUpload.Valid()) {
				return false;
			}
			std::memcpy(cmUpload.cpuPtr, a_params.cellMaskData, copyWords * sizeof(std::uint32_t));
			if (copyWords < kCellMaskGpuWords) {
				std::memset(static_cast<std::uint8_t*>(cmUpload.cpuPtr) + copyWords * sizeof(std::uint32_t), 0, (kCellMaskGpuWords - copyWords) * sizeof(std::uint32_t));
			}
		}
		if (!cbUpload.Valid()) {
			return false;
		}

		const bool hasHiZ = a_params.useHiZ && a_params.hiZMax &&
		                    a_params.hiZMax->srvIndex12 != render::d3d12::kInvalidDescriptorIndex;
		const bool useSharedAlbedo = a_params.sharedAlbedoAtlas && a_params.sharedAlbedoAtlas->resource12 &&
		                             a_params.sharedAlbedoAtlas->srvIndex12 != render::d3d12::kInvalidDescriptorIndex;
		const bool useSharedVerts = a_params.sharedVertices && a_params.sharedVertices->resource12 &&
		                            a_params.sharedVertices->srvIndex12 != render::d3d12::kInvalidDescriptorIndex;
		const bool useSharedTris = a_params.sharedTriIndices && a_params.sharedTriIndices->resource12 &&
		                           a_params.sharedTriIndices->srvIndex12 != render::d3d12::kInvalidDescriptorIndex;
		const std::uint32_t vertsSrvIdx = useSharedVerts ? a_params.sharedVertices->srvIndex12 : _vertices.srvIndex;
		const std::uint32_t trisSrvIdx = useSharedTris ? a_params.sharedTriIndices->srvIndex12 : _triIndices.srvIndex;
		if (vertsSrvIdx == render::d3d12::kInvalidDescriptorIndex || trisSrvIdx == render::d3d12::kInvalidDescriptorIndex) {
			return false;
		}
		NaniteVisFrameCB cb{};
		cb.cullViewProj = a_params.cullViewProj;
		cb.worldToClipRevZ = a_params.worldToClipRevZ;
		for (std::size_t i = 0; i < 6; ++i)
			cb.frustumPlanes[i] = a_params.frustumPlanes[i];
		cb.effectivePosAdjust = a_params.effectivePosAdjust;
		cb.effectiveEyeWorld = a_params.effectiveEyeWorld;
		cb.worldOffsetAndError = a_params.worldOffsetAndError;
		cb.hiZParams = a_params.hiZParams;
		const bool useSwRaster = _swRasterActive && _swRasterPso != nullptr &&
		                         _swVisBuf.resource != nullptr &&
		                         _swVisBuf.uavIndex != render::d3d12::kInvalidDescriptorIndex;
		cb.counts[0] = _header.instanceCount;
		cb.counts[1] = kMaxCandidates;
		cb.counts[2] = kMaxClustersPerBucket;
		cb.counts[3] = (hasHiZ ? 1u : 0u) | (a_params.coneCull ? 2u : 0u) | (a_params.disableCellMask ? 4u : 0u) |
		               (useSwRaster ? 8u : 0u) | (a_params.hasCellTransitions ? 16u : 0u);
		cb.renderParams[0] = static_cast<float>(a_params.renderWidth);
		cb.renderParams[1] = static_cast<float>(a_params.renderHeight);
		cb.renderParams[2] = a_params.hizDepthEps;
		cb.renderParams[3] = a_params.maxDrawDistance;
		cb.atlasParams[0] = static_cast<float>((std::max)(_header.atlasSize, static_cast<std::uint16_t>(1)));
		cb.atlasParams[1] = a_params.mipBias;
		const std::uint32_t swUavIdx = useSwRaster ? _swVisBuf.uavIndex : render::d3d12::kInvalidDescriptorIndex;
		std::memcpy(&cb.atlasParams[2], &swUavIdx, sizeof(std::uint32_t));
		cb.atlasParams[3] = a_params.spherePad;
		cb.srvIndices0[0] = _instances.srvIndex;
		cb.srvIndices0[1] = _meshes.srvIndex;
		cb.srvIndices0[2] = _groups.srvIndex;
		cb.srvIndices0[3] = _clusters.srvIndex;
		cb.srvIndices1[0] = vertsSrvIdx;
		cb.srvIndices1[1] = trisSrvIdx;
		cb.srvIndices1[2] = _materials.srvIndex;
		cb.srvIndices1[3] = _cellMask.srvIndex;
		cb.srvIndices2[0] = hasHiZ ? a_params.hiZMax->srvIndex12 : render::d3d12::kInvalidDescriptorIndex;
		cb.srvIndices2[1] = a_params.nearRevZ->srvIndex12;
		cb.srvIndices2[2] = useSharedAlbedo ? a_params.sharedAlbedoAtlas->srvIndex12 : _albedoAtlas.srvIndex;
		cb.srvIndices2[3] = _visibleClusters.srvIndex;
		cb.uavIndices0[0] = _counters.uavIndex;
		cb.uavIndices0[1] = _candidates.uavIndex;
		cb.uavIndices0[2] = _visibleClusters.uavIndex;
		cb.uavIndices0[3] = _sharedVisClustersTex->uavIndex12;
		cb.uavIndices1[0] = _revZTex.srvIndex;
		cb.uavIndices1[1] = _payloadTex.srvIndex;
		cb.uavIndices1[2] = _sharedVisTex->uavIndex12;
		cb.uavIndices1[3] = _counters.srvIndex;
		std::memcpy(cbUpload.cpuPtr, &cb, sizeof(cb));

		if (FAILED(backend.JoinD3D11(render::d3d12::QueueType::kDirect))) {
			return false;
		}
		if (FAILED(sub->allocator->Reset()) || FAILED(sub->commandList->Reset(sub->allocator.get(), _cullPso))) {
			return false;
		}

		auto* list = sub->commandList.get();
		auto& timer = backend.GetGpuTimer();
		timer.Begin(sub->timing);
		timer.BeginScope(list, sub->timing, "D3D12::Nanite/Frame");

		{
			render::d3d12::InteropBatchScope batch(list);
			// NearRevZ is read by NaniteVisDepthSeedPS (PS) and NaniteVisSwRasterCS (CS); HiZMax by NaniteVisCullCS (CS).
			batch.Use(*a_params.nearRevZ,
				D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			if (hasHiZ)
				batch.Use(*a_params.hiZMax, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			if (useSharedAlbedo)
				batch.Use(*a_params.sharedAlbedoAtlas, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
			if (useSharedVerts)
				batch.Use(*a_params.sharedVertices, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			if (useSharedTris)
				batch.Use(*a_params.sharedTriIndices, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			batch.Use(*_sharedVisClustersTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			batch.Use(*_sharedVisTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

			// Phase P5-C: Persistent D3D12 resource states across frames (eliminates 8 end-of-frame -> COMMON
			// barriers + steady-state _cellMask upload/barriers + _candidates/_swVisBuf roundtrip transitions).
			{
				D3D12_RESOURCE_BARRIER initB[5]{};
				UINT initCount = 0u;
				auto pushTrans = [&](BufferSlot& a_slot, D3D12_RESOURCE_STATES a_target) {
					if (a_slot.state != a_target) {
						initB[initCount++] = MakeTransition(a_slot.resource.get(), a_slot.state, a_target);
						a_slot.state = a_target;
					}
				};
				if (needCellMaskUpload) {
					pushTrans(_cellMask, D3D12_RESOURCE_STATE_COPY_DEST);
				}
				pushTrans(_counters, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				pushTrans(_candidates, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				pushTrans(_visibleClusters, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				if (useSwRaster) {
					pushTrans(_swVisBuf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				}
				if (initCount > 0u) {
					list->ResourceBarrier(initCount, initB);
				}
			}
			if (needCellMaskUpload) {
				const std::uint64_t cmOffset = cmUpload.gpuAddress - backend.Descriptors().UploadBufferGpuBase();
				list->CopyBufferRegion(_cellMask.resource.get(), 0, backend.Descriptors().UploadBuffer(), cmOffset, kCellMaskGpuWords * sizeof(std::uint32_t));
				const auto cmToSrv = MakeTransition(_cellMask.resource.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				list->ResourceBarrier(1, &cmToSrv);
				_cellMask.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
				_uploadedCellMaskGen = a_params.cellMaskGeneration;
			}

			backend.Descriptors().BindGlobalHeaps(list);
			auto* rootSig = backend.ShaderPipeline().BindlessComputeRootSignature();
			list->SetComputeRootSignature(rootSig);
			list->SetComputeRootConstantBufferView(render::d3d12::D3D12ShaderPipeline::kFrameCbv, cbUpload.gpuAddress);

			auto copyArgsToIndirect = [&](std::uint64_t a_byteOffset, std::uint64_t a_sizeBytes) {
				const D3D12_RESOURCE_BARRIER pre[2]{
					MakeTransition(_counters.resource.get(), _counters.state, D3D12_RESOURCE_STATE_COPY_SOURCE),
					MakeTransition(_indirectArgs.resource.get(), _indirectArgs.state, D3D12_RESOURCE_STATE_COPY_DEST)
				};
				list->ResourceBarrier(2, pre);
				list->CopyBufferRegion(_indirectArgs.resource.get(), a_byteOffset, _counters.resource.get(), a_byteOffset, a_sizeBytes);
				const D3D12_RESOURCE_BARRIER post[2]{
					MakeTransition(_counters.resource.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
					MakeTransition(_indirectArgs.resource.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT)
				};
				list->ResourceBarrier(2, post);
				_counters.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
				_indirectArgs.state = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
			};

			// 1. SM6.6 Wave-Compacted 4-Bucket Culling (Reset -> InstanceCut -> Finalize -> ClusterCull -> DrawArgs)
			timer.BeginScope(list, sub->timing, "D3D12::Nanite/Cull");
			const std::uint32_t mode4[4]{ 4u, 0u, 0u, 0u };
			list->SetComputeRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, mode4, 0);
			list->Dispatch(1u, 1u, 1u);
			{
				const auto uav = MakeUavBarrier(_counters.resource.get());
				list->ResourceBarrier(1, &uav);
			}

			const std::uint32_t mode0[4]{ 0u, 0u, 0u, 0u };
			list->SetComputeRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, mode0, 0);
			list->Dispatch((_header.instanceCount + 63u) / 64u, 1u, 1u);
			{
				const D3D12_RESOURCE_BARRIER uavs[2]{
					MakeUavBarrier(_counters.resource.get()),
					MakeUavBarrier(_candidates.resource.get())
				};
				list->ResourceBarrier(2, uavs);
			}
			const std::uint32_t mode1[4]{ 1u, 0u, 0u, 0u };
			list->SetComputeRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, mode1, 0);
			list->Dispatch(1u, 1u, 1u);
			copyArgsToIndirect(kOffClusterCullArgs, 12ull);

			const std::uint32_t mode2[4]{ 2u, 0u, 0u, 0u };
			list->SetComputeRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, mode2, 0);
			list->ExecuteIndirect(_dispatchSig.get(), 1u, _indirectArgs.resource.get(), kOffClusterCullArgs, nullptr, 0u);
			{
				const D3D12_RESOURCE_BARRIER uavs[2]{
					MakeUavBarrier(_counters.resource.get()),
					MakeUavBarrier(_visibleClusters.resource.get())
				};
				list->ResourceBarrier(2, uavs);
			}
			const std::uint32_t mode3[4]{ 3u, 0u, 0u, 0u };
			list->SetComputeRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, mode3, 0);
			list->Dispatch(1u, 1u, 1u);
			// Copy DrawArgs (48..111) + PackMeta (112..127) + PackDispatchArgs (128..143) + 4x MeshArgs (144..207) + 2x SwArgs (208..239).
			copyArgsToIndirect(kOffDrawArgsBase, (kOffSwArgsBase + 2ull * 16ull) - kOffDrawArgsBase);

			// Coalesced 2-pair pack of ONLY live visible clusters -> 1024x1024 SharedVisClustersTex (zero write race).
			const std::uint32_t mode5[4]{ 5u, 0u, 0u, 0u };
			list->SetComputeRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, mode5, 0);
			list->ExecuteIndirect(_dispatchSig.get(), 1u, _indirectArgs.resource.get(), kOffPackDispatchArgs, nullptr, 0u);
			timer.EndScope(list, sub->timing, "D3D12::Nanite/Cull");

			// 2. Hardware Visibility Buffer Pass (Seed D32_FLOAT Hi-Z + 4-Bucket Mesh Shader or VS ExecuteIndirect!)
			timer.BeginScope(list, sub->timing, "D3D12::Nanite/RasterHW");
			const bool needCountersSrv = _meshShadersActive || useSwRaster;
			{
				D3D12_RESOURCE_BARRIER preGfx[4]{
					MakeTransition(_revZTex.resource.get(), _revZTex.state, D3D12_RESOURCE_STATE_DEPTH_WRITE),
					MakeTransition(_payloadTex.resource.get(), _payloadTex.state, D3D12_RESOURCE_STATE_RENDER_TARGET),
					MakeTransition(_visibleClusters.resource.get(), _visibleClusters.state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
					needCountersSrv ? MakeTransition(_counters.resource.get(), _counters.state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) : D3D12_RESOURCE_BARRIER{}
				};
				_revZTex.state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
				_payloadTex.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
				_visibleClusters.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
				if (needCountersSrv) {
					_counters.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
				}
				list->ResourceBarrier(needCountersSrv ? 4u : 3u, preGfx);
			}

			const D3D12_VIEWPORT vp{
				0.0f, 0.0f, static_cast<float>(a_params.renderWidth), static_cast<float>(a_params.renderHeight), 0.0f, 1.0f
			};
			const D3D12_RECT scissor{
				0, 0, static_cast<LONG>(a_params.renderWidth), static_cast<LONG>(a_params.renderHeight)
			};
			const auto dsvCpu = _dsvHeap->GetCPUDescriptorHandleForHeapStart();
			const auto rtvCpu = _rtvHeap->GetCPUDescriptorHandleForHeapStart();

			list->RSSetViewports(1, &vp);
			list->RSSetScissorRects(1, &scissor);
			list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			list->SetGraphicsRootSignature(rootSig);
			list->SetGraphicsRootConstantBufferView(render::d3d12::D3D12ShaderPipeline::kFrameCbv, cbUpload.gpuAddress);

			// 2a. Seed Reverse-Z D32_FLOAT from NearRevZ (builds full hardware Hi-Z) + Fast-Clear Payload RTV to 0.
			const float zeroClear[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
			list->ClearRenderTargetView(rtvCpu, zeroClear, 0, nullptr);
			list->OMSetRenderTargets(0, nullptr, FALSE, &dsvCpu);
			list->SetPipelineState(_depthSeedPso.get());
			const std::uint32_t seedRc[4]{ 0u, 0u, 0u, 0u };
			list->SetGraphicsRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, seedRc, 0);
			list->DrawInstanced(3u, 1u, 0u, 0u);

			// 2b. 4-Bucket Hardware Visibility Buffer Draw (Large Opaque >= 36 px + All Alpha-Test Foliage).
			list->OMSetRenderTargets(1, &rtvCpu, FALSE, &dsvCpu);
			if (_meshShadersActive) {
				for (std::uint32_t b = 0u; b < kBucketCount; ++b) {
					list->SetPipelineState(_meshPsos[b].get());
					const std::uint32_t meshRc[4]{ b, b * kMaxClustersPerBucket, b, 0u };
					list->SetGraphicsRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, meshRc, 0);
					list->ExecuteIndirect(
						_dispatchMeshSig.get(), 1u, _indirectArgs.resource.get(),
						kOffMeshArgsBase + static_cast<std::uint64_t>(b) * 16ull, nullptr, 0u);
				}
			} else {
				for (std::uint32_t b = 0u; b < kBucketCount; ++b) {
					list->SetPipelineState(_hwPsos[b].get());
					const std::uint32_t drawRc[4]{ 1u, b * kMaxClustersPerBucket, 0u, 0u };
					list->SetGraphicsRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, drawRc, 0);
					list->ExecuteIndirect(
						_drawSig.get(), 1u, _indirectArgs.resource.get(),
						kOffDrawArgsBase + static_cast<std::uint64_t>(b) * sizeof(D3D12_DRAW_ARGUMENTS), nullptr, 0u);
				}
			}
			timer.EndScope(list, sub->timing, "D3D12::Nanite/RasterHW");

			const std::uint32_t packedTexW = (a_params.renderWidth + 1u) / 2u;

			// 2c. O2-5: SM6.6 64-bit InterlockedMax Compute Software Rasterizer for <36px Pure Opaque Micro-Clusters.
			if (useSwRaster) {
				timer.BeginScope(list, sub->timing, "D3D12::Nanite/RasterSW");
				list->SetComputeRootSignature(rootSig);
				list->SetComputeRootConstantBufferView(render::d3d12::D3D12ShaderPipeline::kFrameCbv, cbUpload.gpuAddress);

				if (_swVisNeedsClear) {
					list->SetPipelineState(_exportPso);
					const std::uint32_t clrRc[4]{ 1u, 0u, 0u, 0u };
					list->SetComputeRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, clrRc, 0);
					list->Dispatch((packedTexW + 7u) / 8u, (a_params.renderHeight + 7u) / 8u, 1u);
					const auto swClrBar = MakeUavBarrier(_swVisBuf.resource.get());
					list->ResourceBarrier(1, &swClrBar);
					_swVisNeedsClear = false;
				}

				list->SetPipelineState(_swRasterPso);
				for (std::uint32_t sb = 0u; sb < 2u; ++sb) {
					const std::uint32_t swRc[4]{ sb, sb * kMaxClustersPerBucket, sb, 0u };
					list->SetComputeRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, swRc, 0);
					list->ExecuteIndirect(
						_dispatchSig.get(), 1u, _indirectArgs.resource.get(),
						kOffSwArgsBase + static_cast<std::uint64_t>(sb) * 16ull, nullptr, 0u);
				}
				timer.EndScope(list, sub->timing, "D3D12::Nanite/RasterSW");
			}

			// 3. Export & Merge HW + SW VisBuffers (self-cleaning SwVis64) -> 2-pixel-packed SharedVisTex
			timer.BeginScope(list, sub->timing, "D3D12::Nanite/Export");
			{
				D3D12_RESOURCE_BARRIER toExp[3]{
					MakeTransition(_revZTex.resource.get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
					MakeTransition(_payloadTex.resource.get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
					useSwRaster ? MakeUavBarrier(_swVisBuf.resource.get()) : D3D12_RESOURCE_BARRIER{}
				};
				_revZTex.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
				_payloadTex.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
				list->ResourceBarrier(useSwRaster ? 3u : 2u, toExp);
			}
			list->SetComputeRootSignature(rootSig);
			list->SetComputeRootConstantBufferView(render::d3d12::D3D12ShaderPipeline::kFrameCbv, cbUpload.gpuAddress);
			list->SetPipelineState(_exportPso);
			const std::uint32_t expRc[4]{ 0u, 0u, 0u, 0u };
			list->SetComputeRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, expRc, 0);
			list->Dispatch((packedTexW + 7u) / 8u, (a_params.renderHeight + 7u) / 8u, 1u);
			timer.EndScope(list, sub->timing, "D3D12::Nanite/Export");

			// Shared D3D11<->D3D12 textures return to COMMON via batch.End(); internal D3D12 buffers keep their persistent states.
			batch.End();
		}

		timer.EndScope(list, sub->timing, "D3D12::Nanite/Frame");
		timer.Resolve(list, sub->timing);
		if (FAILED(list->Close()))
			return false;

		ID3D12CommandList* lists[]{ list };
		backend.GetCommandQueue()->ExecuteCommandLists(1, lists);
		std::uint64_t internalFence = 0;
		std::uint64_t fence12To11 = 0;
		if (FAILED(backend.TrySignalQueue12To11(fence12To11, &internalFence)))
			return false;
		sub->completionInternalFence = internalFence;
		timer.Commit(sub->timing);
		a_outPending.fence12To11 = fence12To11;
		a_outPending.active = true;
		return true;
	}

	NaniteVisOutputs DistantNaniteD3D12::WaitAsync(PendingAsyncVis& a_pending) noexcept
	{
		NaniteVisOutputs out{};
		if (!a_pending.active)
			return out;
		const std::uint64_t fence = a_pending.fence12To11;
		a_pending = {};
		auto& backend = render::D3D12Backend::Get();
		if (!backend.IsReady() || backend.IsFaulted() || FAILED(backend.D3D11WaitsForQueue(fence)))
			return out;
		if (!_sharedVisTex || !_sharedVisClustersTex)
			return out;
		out.visTexSRV = _sharedVisTex->srv11.get();
		out.visibleClustersTexSRV = _sharedVisClustersTex->srv11.get();
		out.valid = (out.visTexSRV != nullptr && out.visibleClustersTexSRV != nullptr);
		return out;
	}

	NaniteVisOutputs DistantNaniteD3D12::Execute(const NaniteVisDispatchParams& a_params) noexcept
	{
		PendingAsyncVis pending{};
		if (!SubmitAsync(a_params, pending))
			return {};
		return WaitAsync(pending);
	}
}  // namespace cs::features::scene_engine
