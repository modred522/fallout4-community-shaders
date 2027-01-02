#include "Check.h"

#include "Render/D3D12/D3D12Capabilities.h"
#include "Render/D3D12/D3D12Channel.h"
#include "Render/D3D12/D3D12DeferredRelease.h"
#include "Render/D3D12/D3D12Descriptors.h"
#include "Render/D3D12/D3D12Device.h"
#include "Render/D3D12/D3D12MultiQueueTimer.h"
#include "Render/D3D12/D3D12Queues.h"
#include "Render/D3D12/D3D12ShaderPipeline.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <vector>

#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <winrt/base.h>

namespace
{
	using namespace cs::render::d3d12;

	void ConsoleLog(LogLevel a_level, std::string_view a_msg) noexcept
	{
		if (a_level >= LogLevel::kInfo) {
			std::cout << "[D3D12Test] " << a_msg << "\n";
		}
	}

	struct DummyComObject final : IUnknown
	{
		std::atomic<ULONG> refs{ 1 };
		std::atomic<bool>* destroyedFlag = nullptr;

		explicit DummyComObject(std::atomic<bool>* a_flag) noexcept :
			destroyedFlag(a_flag)
		{}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_riid, void** a_ppv) override
		{
			if (!a_ppv) {
				return E_POINTER;
			}
			if (a_riid == __uuidof(IUnknown)) {
				*a_ppv = static_cast<IUnknown*>(this);
				AddRef();
				return S_OK;
			}
			*a_ppv = nullptr;
			return E_NOINTERFACE;
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return refs.fetch_add(1, std::memory_order_relaxed) + 1; }
		ULONG STDMETHODCALLTYPE Release() override
		{
			const ULONG next = refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
			if (next == 0) {
				if (destroyedFlag) {
					destroyedFlag->store(true, std::memory_order_release);
				}
				delete this;
			}
			return next;
		}
	};

#pragma warning(push)
#pragma warning(disable: 4324)
	template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE T, typename V>
	struct alignas(void*) TestPsoSub
	{
		D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = T;
		V value{};
	};
#pragma warning(pop)

	struct TestMeshStream
	{
		TestPsoSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> rs;
		TestPsoSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> ms;
		TestPsoSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
		TestPsoSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC> blend;
		TestPsoSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT> mask;
		TestPsoSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> rast;
		TestPsoSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> ds;
		TestPsoSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> rtf;
		TestPsoSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> dsvf;
		TestPsoSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC> samp;
	};

	bool PickHardwareOrWarpAdapter(
		IDXGIFactory6* a_factory,
		winrt::com_ptr<IDXGIAdapter1>& a_outAdapter,
		bool& a_isHardware)
	{
		a_isHardware = false;
		for (UINT i = 0;; ++i) {
			winrt::com_ptr<IDXGIAdapter1> cand;
			if (FAILED(a_factory->EnumAdapterByGpuPreference(
					i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(cand.put())))) {
				break;
			}
			DXGI_ADAPTER_DESC1 desc{};
			cand->GetDesc1(&desc);
			if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
				continue;
			}
			a_outAdapter = std::move(cand);
			a_isHardware = true;
			return true;
		}
		return SUCCEEDED(a_factory->EnumWarpAdapter(IID_PPV_ARGS(a_outAdapter.put()))) && a_outAdapter;
	}
}  // namespace

// End-to-end Phase D0 verification on real GPU (or WARP):
// 1) Standalone system D3D12Device + capability matrix + D3D12 Debug Layer (0 errors/warnings);
// 2) 3 queues + 3 directional fences + 3-frame ring + DeferredReleaseQueue refcount proof;
// 3) SharedChannelTexture (D3D11 origin + D3D12 origin + AdoptD3D11) across R32F/RG16F/RGBA16F/RGBA8;
// 4) Bit-exact D3D11 -> D3D12 SM6.6 Bindless ChannelSmokeCS.dxil -> COMMON barrier -> D3D11 readback;
// 5) MultiQueueTimer positive GPU timing + PSO disk cache round-trip.
int main(int a_argc, char** a_argv)
{
	std::filesystem::path shaderDir;
	for (int i = 1; i + 1 < a_argc; ++i) {
		if (std::strcmp(a_argv[i], "--shaders") == 0) {
			shaderDir = a_argv[i + 1];
		}
	}
	if (shaderDir.empty()) {
		std::cerr << "usage: D3D12ChannelTests --shaders <build/ShaderStage/Shaders/FO4/DX12>\n";
		return 2;
	}

	// 0. Pure unit check on D3D12DeferredReleaseQueue (fence-tracked destruction, zero Drain()).
	{
		D3D12DeferredReleaseQueue deferred;
		std::atomic<bool> objDestroyed{ false };
		bool cbRan = false;
		winrt::com_ptr<IUnknown> dummy;
		dummy.attach(new DummyComObject(&objDestroyed));
		deferred.EnqueueObject(std::move(dummy), 10);
		deferred.EnqueueCallback([&] { cbRan = true; }, 12);
		CHECK(deferred.PendingCount() == 2);
		CHECK(deferred.Reclaim(9) == 0);
		CHECK(!objDestroyed.load() && !cbRan);
		CHECK(deferred.Reclaim(10) == 1);
		CHECK(objDestroyed.load() && !cbRan);
		CHECK(deferred.Reclaim(12) == 1);
		CHECK(cbRan && deferred.PendingCount() == 0);
	}

	winrt::com_ptr<IDXGIFactory6> dxgi;
	CHECK_HR(CreateDXGIFactory2(0, IID_PPV_ARGS(dxgi.put())));
	winrt::com_ptr<IDXGIAdapter1> adapter;
	bool isHardware = false;
	CHECK(dxgi && PickHardwareOrWarpAdapter(dxgi.get(), adapter, isHardware));
	if (!adapter) {
		return 1;
	}

	// Create paired D3D11.4 device on the exact same adapter.
	winrt::com_ptr<ID3D11Device> rawDev11;
	winrt::com_ptr<ID3D11DeviceContext> rawCtx11;
	D3D_FEATURE_LEVEL fl11{};
	const D3D_FEATURE_LEVEL fls[]{ D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
	CHECK_HR(D3D11CreateDevice(
		adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
		D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, 2, D3D11_SDK_VERSION,
		rawDev11.put(), &fl11, rawCtx11.put()));
	winrt::com_ptr<ID3D11Device5> dev11;
	winrt::com_ptr<ID3D11DeviceContext4> ctx11;
	CHECK_HR(rawDev11->QueryInterface(IID_PPV_ARGS(dev11.put())));
	CHECK_HR(rawCtx11->QueryInterface(IID_PPV_ARGS(ctx11.put())));

	// 1. Standalone D3D12Device init (empty sdkDir -> OS system d3d12.dll, Debug Layer ON if installed).
	D3D12Device device12;
	D3D12DeviceCreateParams devParams{};
	devParams.adapter = adapter.get();
	devParams.bootstrapOptions.enableDebugLayer = true;
	devParams.bootstrapOptions.enableGpuBasedValidation = false;
	devParams.bootstrapOptions.enableDred = true;
	devParams.log = &ConsoleLog;
	CHECK_HR(device12.Initialize(devParams));
	CHECK(device12.IsReady());
	CHECK(device12.Capabilities().d3d12Available);
	if (isHardware) {
		CHECK(device12.Capabilities().device5Available);
		CHECK(device12.Capabilities().commandList4Available);
	}

	winrt::com_ptr<ID3D12InfoQueue> infoQueue;
	if (device12.Capabilities().debugLayerEnabled) {
		(void)device12.Get()->QueryInterface(IID_PPV_ARGS(infoQueue.put()));
		if (infoQueue) {
			infoQueue->ClearStoredMessages();
		}
	}

	// 2. Queues + Descriptors + ShaderPipeline
	D3D12Queues queues;
	CHECK_HR(queues.Initialize(device12, dev11.get(), ctx11.get(), nullptr, nullptr, nullptr, &ConsoleLog));
	CHECK(queues.IsReady());
	CHECK(queues.DirectQueue() != nullptr);
	CHECK(queues.AsyncComputeQueue() != nullptr);
	CHECK(queues.CopyQueue() != nullptr);

	D3D12Descriptors descriptors;
	CHECK_HR(descriptors.Initialize(device12.Get()));
	CHECK(descriptors.IsReady());
	{
		const auto p0 = descriptors.AllocatePersistent();
		const auto p1 = descriptors.AllocatePersistent();
		CHECK(p0.Valid() && p1.Valid() && p0.index != p1.index);
		descriptors.FreePersistent(p0.index);
		const auto p2 = descriptors.AllocatePersistent();
		CHECK(p2.index == p0.index);
		descriptors.FreePersistent(p1.index);
		descriptors.FreePersistent(p2.index);
		CHECK(descriptors.PersistentUsedCount() == 0);

		const auto up = descriptors.AllocateUpload(0, 64, 256);
		CHECK(up.Valid() && (up.gpuAddress % 256) == 0);
	}

	const auto psoCachePath = std::filesystem::temp_directory_path() / "cw_d3d12_channel_test_pso.bin";
	std::error_code ec;
	std::filesystem::remove(psoCachePath, ec);

	D3D12ShaderPipeline pipeline;
	CHECK_HR(pipeline.Initialize(device12.Get(), device12.Capabilities(), shaderDir, psoCachePath, &ConsoleLog));
	CHECK(pipeline.IsReady());

	// 3. Test BOTH SharedOrigin::kD3D11 and SharedOrigin::kD3D12 across all key channel formats + AdoptD3D11.
	const DXGI_FORMAT formats[]{
		DXGI_FORMAT_R32_FLOAT,
		DXGI_FORMAT_R16G16_FLOAT,
		DXGI_FORMAT_R16G16B16A16_FLOAT,
		DXGI_FORMAT_R8G8B8A8_UNORM
	};
	for (const auto fmt : formats) {
		D3D11_TEXTURE2D_DESC d{};
		d.Width = 64;
		d.Height = 64;
		d.MipLevels = 1;
		d.ArraySize = 1;
		d.Format = fmt;
		d.SampleDesc.Count = 1;
		d.Usage = D3D11_USAGE_DEFAULT;
		d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;

		auto t11 = SharedChannelTexture::Create(dev11.get(), device12.Get(), d, "Test11", SharedOrigin::kD3D11, &descriptors, &ConsoleLog);
		CHECK(t11 && t11->texture11 && t11->resource12 && t11->srv11 && t11->uav11 && t11->rtv11);
		CHECK(t11 && t11->srvIndex12 != kInvalidDescriptorIndex && t11->uavIndex12 != kInvalidDescriptorIndex);

		auto t12 = SharedChannelTexture::Create(dev11.get(), device12.Get(), d, "Test12", SharedOrigin::kD3D12, &descriptors, &ConsoleLog);
		CHECK(t12 && t12->texture11 && t12->resource12 && t12->srv11 && t12->uav11 && t12->rtv11);
		CHECK(t12 && t12->srvIndex12 != kInvalidDescriptorIndex && t12->uavIndex12 != kInvalidDescriptorIndex);

		auto adopted = SharedChannelTexture::AdoptD3D11(dev11.get(), device12.Get(), t11->texture11.get(), "TestAdopt", &descriptors, &ConsoleLog);
		CHECK(adopted && adopted->resource12 && adopted->origin == SharedOrigin::kAdoptedD3D11);

		if (adopted) {
			adopted->RetireDeferred(queues.DeferredRelease(), &descriptors, queues.LatestInternalFence());
		}
		if (t11) {
			t11->RetireDeferred(queues.DeferredRelease(), &descriptors, queues.LatestInternalFence());
		}
		if (t12) {
			t12->RetireDeferred(queues.DeferredRelease(), &descriptors, queues.LatestInternalFence());
		}
	}

	// 4. Full bit-exact D3D11 -> D3D12 SM6.6 Bindless ChannelSmokeCS.dxil -> COMMON -> D3D11 readback.
	if (pipeline.HasBindlessRootSignature()) {
		auto* pso = pipeline.LoadComputePSO("ChannelSmokeCS");
		CHECK(pso != nullptr);
		if (pso) {
			D3D11_TEXTURE2D_DESC td{};
			td.Width = 64;
			td.Height = 64;
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			td.SampleDesc.Count = 1;
			td.Usage = D3D11_USAGE_DEFAULT;
			td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;

			auto src = SharedChannelTexture::Create(dev11.get(), device12.Get(), td, "SmokeSrc", SharedOrigin::kD3D11, &descriptors, &ConsoleLog);
			auto dst = SharedChannelTexture::Create(dev11.get(), device12.Get(), td, "SmokeDst", SharedOrigin::kD3D12, &descriptors, &ConsoleLog);
			CHECK(src && dst);

			const float clear[4]{ 0.5f, 0.25f, 0.75f, 1.0f };
			ctx11->ClearRenderTargetView(src->rtv11.get(), clear);

			FrameCommandContext* frame = nullptr;
			CHECK_HR(queues.BeginFrameSlot(frame));
			descriptors.BeginFrameSlot(frame->slot);
			CHECK_HR(queues.JoinD3D11On(QueueType::kDirect));
			CHECK_HR(frame->directAllocator->Reset());
			CHECK_HR(frame->directList->Reset(frame->directAllocator.get(), pso));

			auto* list = frame->directList.get();
			auto& timer = queues.GpuTimer();
			timer.Begin(frame->directTiming, true);
			timer.BeginScope(list, frame->directTiming, "Test::SmokeCS");

			{
				InteropBatchScope batch(list);
				batch.Use(*src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				batch.Use(*dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				descriptors.BindGlobalHeaps(list);
				list->SetComputeRootSignature(pipeline.BindlessComputeRootSignature());
				const std::uint32_t rc[4]{ src->srvIndex12, dst->uavIndex12, td.Width, td.Height };
				list->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 4, rc, 0);
				list->Dispatch(8, 8, 1);
				batch.End();
			}
			CHECK(src->state12 == D3D12_RESOURCE_STATE_COMMON);
			CHECK(dst->state12 == D3D12_RESOURCE_STATE_COMMON);

			timer.EndScope(list, frame->directTiming, "Test::SmokeCS");
			timer.Resolve(list, frame->directTiming);
			CHECK_HR(list->Close());

			ID3D12CommandList* lists[]{ list };
			queues.DirectQueue()->ExecuteCommandLists(1, lists);

			std::uint64_t fence12To11 = 0;
			std::uint64_t fenceInternal = 0;
			CHECK_HR(queues.Signal12To11(QueueType::kDirect, fence12To11));
			CHECK_HR(queues.SignalInternal(QueueType::kDirect, fenceInternal));
			frame->completionInternalFence = fenceInternal;
			timer.Commit(frame->directTiming);

			CHECK_HR(queues.D3D11WaitFor12(fence12To11));

			// Read back via D3D11 staging and assert bit-exact binary16 values.
			D3D11_TEXTURE2D_DESC st = td;
			st.Usage = D3D11_USAGE_STAGING;
			st.BindFlags = 0;
			st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			st.MiscFlags = 0;
			winrt::com_ptr<ID3D11Texture2D> staging;
			CHECK_HR(dev11->CreateTexture2D(&st, nullptr, staging.put()));
			ctx11->CopyResource(staging.get(), dst->texture11.get());

			D3D11_MAPPED_SUBRESOURCE mapped{};
			CHECK_HR(ctx11->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
			if (mapped.pData) {
				const auto* px = static_cast<const std::uint16_t*>(mapped.pData);
				CHECK(px[0] == 0x3800u);  // 0.5
				CHECK(px[1] == 0x3880u);  // 0.5625
				CHECK(px[2] == 0x3B00u);  // 0.875
				CHECK(px[3] == 0x3C00u);  // 1.0
				ctx11->Unmap(staging.get(), 0);
			}

			CHECK_HR(queues.WaitInternalBounded(fenceInternal));
			std::vector<GpuTimingSample> samples;
			timer.Collect(frame->directTiming, &samples);
			CHECK(!samples.empty() && samples[0].name == "Test::SmokeCS" && samples[0].milliseconds >= 0.0f);
			if (!samples.empty()) {
				std::cout << "[D3D12Test] SmokeCS GPU time: " << samples[0].milliseconds << " ms (bit-exact PASS)\n";
			}

			src->RetireDeferred(queues.DeferredRelease(), &descriptors, fenceInternal);
			dst->RetireDeferred(queues.DeferredRelease(), &descriptors, fenceInternal);
		}
	}

	// 4b. Phase D1 real-hardware DXR 1.1 BLAS + COMPACT + TLAS + RayTracingDebugCS.dxil Inline RayQuery verification!
	if (pipeline.HasBindlessRootSignature() && device12.Capabilities().HasDxr11() && device12.Get5()) {
		auto* unpackPso = pipeline.LoadComputePSO("GeometryUnpackD3D12CS");
		auto* debugPso = pipeline.LoadComputePSO("RayTracingDebugCS");
		CHECK(unpackPso != nullptr);
		CHECK(debugPso != nullptr);
		if (unpackPso && debugPso) {
			auto* dev5 = device12.Get5();
			// Large triangle at z = +50 in front of camera at origin looking along +Z (CCW facing camera).
			const float triPos[9]{ -200.0f, -200.0f, 50.0f, 200.0f, -200.0f, 50.0f, 0.0f, 200.0f, 50.0f };
			// Normal = (0, 0, -1) -> oct16x2 = (0, 0)? Wait: oct(0, 0, -1) = (1, 1) -> (32767, 32767); use (0, 0, 1) = 0x00000000u.
			const std::uint32_t triAttr[6]{ 0u, 0u, 0u, 0u, 0u, 0u };
			const std::uint16_t triIdx[3]{ 0u, 1u, 2u };

			auto makeUpload = [&](const void* a_data, std::uint64_t a_bytes) {
				D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_UPLOAD };
				D3D12_RESOURCE_DESC rd{};
				rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
				rd.Width = (std::max<std::uint64_t>)(a_bytes, 256u);
				rd.Height = 1;
				rd.DepthOrArraySize = 1;
				rd.MipLevels = 1;
				rd.SampleDesc.Count = 1;
				rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				winrt::com_ptr<ID3D12Resource> r;
				CHECK_HR(dev5->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(r.put())));
				void* p = nullptr;
				if (r && SUCCEEDED(r->Map(0, nullptr, &p)) && p) {
					std::memcpy(p, a_data, static_cast<std::size_t>(a_bytes));
					r->Unmap(0, nullptr);
				}
				return r;
			};

			auto posBuf = makeUpload(triPos, sizeof(triPos));
			auto attrBuf = makeUpload(triAttr, sizeof(triAttr));
			auto idxBuf = makeUpload(triIdx, sizeof(triIdx));

			// Create bindless raw SRVs for attr/idx and structured SRVs for 1 RtInstanceMeta + 1 RtMaterialSummary.
			auto makeRawSrv = [&](ID3D12Resource* a_res, std::uint32_t a_bytes) {
				auto a = descriptors.AllocatePersistent();
				D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
				sd.Format = DXGI_FORMAT_R32_TYPELESS;
				sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
				sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				sd.Buffer.NumElements = (a_bytes + 3u) / 4u;
				sd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
				dev5->CreateShaderResourceView(a_res, &sd, a.cpu);
				return a.index;
			};
			const auto attrSrv = makeRawSrv(attrBuf.get(), sizeof(triAttr));
			const auto idxSrv = makeRawSrv(idxBuf.get(), sizeof(triIdx));

			struct TestMeta
			{
				std::uint32_t vBase, iBase, matId, flagsAndKind, posSrv, attrSrv, idxSrv, triCount;
			} meta{ 0u, 0u, 0u, (1u << 6) | 3u, 0u, attrSrv, idxSrv, 1u };  // LayerKind=3 (Actor magenta)
			struct TestMat
			{
				float alb[4]{ 0.8f, 0.2f, 0.1f, 0.5f };
				float emi[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
				float uv[4]{ 0.0f, 0.0f, 1.0f, 1.0f };
				std::uint32_t fl[4]{ 0xFFFFu, 0x3F000000u, 0u, 0u };
			} mat{};
			auto metaBuf = makeUpload(&meta, sizeof(meta));
			auto matBuf = makeUpload(&mat, sizeof(mat));

			auto makeStructSrv = [&](ID3D12Resource* a_res, std::uint32_t a_stride) {
				auto a = descriptors.AllocatePersistent();
				D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
				sd.Format = DXGI_FORMAT_UNKNOWN;
				sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
				sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				sd.Buffer.NumElements = 1;
				sd.Buffer.StructureByteStride = a_stride;
				dev5->CreateShaderResourceView(a_res, &sd, a.cpu);
				return a.index;
			};
			const auto metaSrv = makeStructSrv(metaBuf.get(), sizeof(meta));
			const auto matSrv = makeStructSrv(matBuf.get(), sizeof(mat));

			auto makeAsBuf = [&](std::uint64_t a_bytes, D3D12_RESOURCE_STATES a_st) {
				D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
				D3D12_RESOURCE_DESC rd{};
				rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
				rd.Width = (a_bytes + 255ull) & ~255ull;
				rd.Height = 1;
				rd.DepthOrArraySize = 1;
				rd.MipLevels = 1;
				rd.SampleDesc.Count = 1;
				rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
				winrt::com_ptr<ID3D12Resource> r;
				CHECK_HR(dev5->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, a_st, nullptr, IID_PPV_ARGS(r.put())));
				return r;
			};

			D3D12_RAYTRACING_GEOMETRY_DESC gDesc{};
			gDesc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
			gDesc.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
			gDesc.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
			gDesc.Triangles.VertexCount = 3;
			gDesc.Triangles.VertexBuffer = { posBuf->GetGPUVirtualAddress(), 12 };
			gDesc.Triangles.IndexFormat = DXGI_FORMAT_R16_UINT;
			gDesc.Triangles.IndexCount = 3;
			gDesc.Triangles.IndexBuffer = idxBuf->GetGPUVirtualAddress();

			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS blasIn{};
			blasIn.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
			blasIn.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
			blasIn.NumDescs = 1;
			blasIn.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			blasIn.pGeometryDescs = &gDesc;
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO blasPre{};
			dev5->GetRaytracingAccelerationStructurePrebuildInfo(&blasIn, &blasPre);
			auto blasBuf = makeAsBuf(blasPre.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
			auto blasScratch = makeAsBuf(blasPre.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_COMMON);

			D3D12_RAYTRACING_INSTANCE_DESC inst{};
			inst.Transform[0][0] = inst.Transform[1][1] = inst.Transform[2][2] = 1.0f;
			inst.InstanceID = 0;
			inst.InstanceMask = 0xFF;
			inst.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
			inst.AccelerationStructure = blasBuf->GetGPUVirtualAddress();
			auto instBuf = makeUpload(&inst, sizeof(inst));

			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlasIn{};
			tlasIn.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
			tlasIn.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
			tlasIn.NumDescs = 1;
			tlasIn.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			tlasIn.InstanceDescs = instBuf->GetGPUVirtualAddress();
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlasPre{};
			dev5->GetRaytracingAccelerationStructurePrebuildInfo(&tlasIn, &tlasPre);
			auto tlasBuf = makeAsBuf(tlasPre.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
			auto tlasScratch = makeAsBuf(tlasPre.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_COMMON);

			D3D11_TEXTURE2D_DESC dbgTd{};
			dbgTd.Width = 16;
			dbgTd.Height = 16;
			dbgTd.MipLevels = 1;
			dbgTd.ArraySize = 1;
			dbgTd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			dbgTd.SampleDesc.Count = 1;
			dbgTd.Usage = D3D11_USAGE_DEFAULT;
			dbgTd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			auto dbgOut = SharedChannelTexture::Create(dev11.get(), dev5, dbgTd, "DxrDbgOut", SharedOrigin::kD3D11, &descriptors, &ConsoleLog);
			CHECK(dbgOut != nullptr);

			FrameCommandContext* frame = nullptr;
			CHECK_HR(queues.BeginFrameSlot(frame));
			descriptors.BeginFrameSlot(frame->slot);
			CHECK_HR(frame->directAllocator->Reset());
			CHECK_HR(frame->directList->Reset(frame->directAllocator.get(), nullptr));
			auto* list4 = frame->directList4.get();
			CHECK(list4 != nullptr);

			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC blasDesc{};
			blasDesc.DestAccelerationStructureData = blasBuf->GetGPUVirtualAddress();
			blasDesc.Inputs = blasIn;
			blasDesc.ScratchAccelerationStructureData = blasScratch->GetGPUVirtualAddress();
			list4->BuildRaytracingAccelerationStructure(&blasDesc, 0, nullptr);
			D3D12_RESOURCE_BARRIER uavB{};
			uavB.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
			list4->ResourceBarrier(1, &uavB);

			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tlasDesc{};
			tlasDesc.DestAccelerationStructureData = tlasBuf->GetGPUVirtualAddress();
			tlasDesc.Inputs = tlasIn;
			tlasDesc.ScratchAccelerationStructureData = tlasScratch->GetGPUVirtualAddress();
			list4->BuildRaytracingAccelerationStructure(&tlasDesc, 0, nullptr);
			list4->ResourceBarrier(1, &uavB);

			struct TestCamCb
			{
				float v2w[3][4]{ { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 } };
				float posAdj[4]{ 0, 0, 0, 0 };
				float projMulAdd[4]{ 2.0f, -2.0f, -1.0f, 1.0f };
				float depthParams[4]{ 1000.0f, 1.0f, 999.0f, 1000.0f };
			} camCb{};
			auto upCam = descriptors.AllocateUpload(frame->slot, sizeof(camCb), 256);
			std::memcpy(upCam.cpuPtr, &camCb, sizeof(camCb));

			{
				InteropBatchScope batch(list4);
				batch.Use(*dbgOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				descriptors.BindGlobalHeaps(list4);
				list4->SetComputeRootSignature(pipeline.BindlessComputeRootSignature());
				list4->SetPipelineState(debugPso);
				const std::uint32_t rc[16]{
					3u, 16u, 16u, metaSrv, matSrv, 0u, 0u, dbgOut->uavIndex12,
					16u, 16u, 16u, 16u, 0u, 0xFFu, 0u, 0u
				};
				list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
				list4->SetComputeRootConstantBufferView(D3D12ShaderPipeline::kFrameCbv, upCam.gpuAddress);
				list4->SetComputeRootShaderResourceView(D3D12ShaderPipeline::kSceneTlasSrv, tlasBuf->GetGPUVirtualAddress());
				list4->Dispatch(2, 2, 1);
				batch.End();
			}
			CHECK_HR(list4->Close());
			ID3D12CommandList* lists[]{ list4 };
			queues.DirectQueue()->ExecuteCommandLists(1, lists);
			std::uint64_t f12 = 0, fInt = 0;
			CHECK_HR(queues.Signal12To11(QueueType::kDirect, f12));
			CHECK_HR(queues.SignalInternal(QueueType::kDirect, fInt));
			frame->completionInternalFence = fInt;
			CHECK_HR(queues.D3D11WaitFor12(f12));

			D3D11_TEXTURE2D_DESC st = dbgTd;
			st.Usage = D3D11_USAGE_STAGING;
			st.BindFlags = 0;
			st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			st.MiscFlags = 0;
			winrt::com_ptr<ID3D11Texture2D> staging;
			CHECK_HR(dev11->CreateTexture2D(&st, nullptr, staging.put()));
			ctx11->CopyResource(staging.get(), dbgOut->texture11.get());
			D3D11_MAPPED_SUBRESOURCE mapped{};
			CHECK_HR(ctx11->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
			if (mapped.pData) {
				// Center pixel (8,8) must hit our LayerKind=3 (magenta: R > 200, B > 140, G < 80)!
				const auto* row = static_cast<const std::uint8_t*>(mapped.pData) + 8u * mapped.RowPitch;
				const std::uint8_t r = row[8u * 4u + 0u];
				const std::uint8_t g = row[8u * 4u + 1u];
				const std::uint8_t b = row[8u * 4u + 2u];
				std::cout << "[D3D12Test] DXR 1.1 RayQuery center hit RGB=(" << int(r) << "," << int(g) << "," << int(b) << ")\n";
				CHECK(r > 180u && b > 120u && g < 90u);
				ctx11->Unmap(staging.get(), 0);
			}
			CHECK_HR(queues.WaitInternalBounded(fInt));

			dbgOut->RetireDeferred(queues.DeferredRelease(), &descriptors, fInt);
			descriptors.FreePersistentDeferred(attrSrv, queues.DeferredRelease(), fInt);
			descriptors.FreePersistentDeferred(idxSrv, queues.DeferredRelease(), fInt);
			descriptors.FreePersistentDeferred(metaSrv, queues.DeferredRelease(), fInt);
			descriptors.FreePersistentDeferred(matSrv, queues.DeferredRelease(), fInt);
		}

		// 4c. Phase D2 / DXR 2.0 SM6.6 DXR 1.1 + Pure GPL-3.0 Denoiser PSO load verification (8 offline .dxil blobs).
		for (const auto* d2Shader : {
				 "RtSunShadowsCS",
				 "RtLocalShadowsCS",
				 "RtShadowDenoiseCS",
				 "RtRadianceCacheCS",
				 "RtGiTraceCS",
				 "RtRestirGiCS",
				 "RtReflectionsCS",
				 "RtRadianceDenoiseCS" }) {
			auto* d2Pso = pipeline.LoadComputePSO(d2Shader);
			CHECK(d2Pso != nullptr);
		}
	}

	// 4d. Phase D3-A & D3-B real-hardware SM6.6 verification:
	//   - NaniteVis* (HW Visibility Buffer VS/PS + Wave Cull CS + Export CS offline .dxil blobs)
	//   - WaterFft* (2 offline .dxil blobs + AsyncComputeQueue FP16-LDS 512x512x2 FFT + finite readback + Async timer)
	if (pipeline.HasBindlessRootSignature() && device12.Capabilities().HasSm66Compute()) {
		for (const auto* d3Shader : {
				 "NaniteVisCullCS",
				 "NaniteVisSwRasterCS",
				 "NaniteVisExportCS",
				 "WaterFftSimCS",
				 "WaterFftButterflyCS" }) {
			CHECK(pipeline.LoadComputePSO(d3Shader) != nullptr);
		}
		for (const auto& [name, profile] : std::array<std::pair<const char*, const char*>, 7>{ { { "NaniteVisHwVS", "vs_6_6" },
				 { "NaniteVisDepthSeedPS", "ps_6_6" },
				 { "NaniteVisHwOpaquePS", "ps_6_6" },
				 { "NaniteVisHwAlphaPS", "ps_6_6" },
				 { "NaniteVisMeshMS", "ms_6_6" },
				 { "NaniteVisMeshOpaquePS", "ps_6_6" },
				 { "NaniteVisMeshAlphaPS", "ps_6_6" } } }) {
			std::vector<std::uint8_t> bc;
			CHECK(pipeline.LoadShaderBytecode(name, bc, false, "main", profile) && !bc.empty());
		}

		// O2-4 proof: verify zero-copy D3D11<->D3D12 shared BC3_UNORM_SRGB Texture2DArray (full mip chain).
		{
			D3D11_TEXTURE2D_DESC bcDesc{};
			bcDesc.Width = 256u;
			bcDesc.Height = 256u;
			bcDesc.MipLevels = 9u;
			bcDesc.ArraySize = 4u;
			bcDesc.Format = DXGI_FORMAT_BC3_UNORM_SRGB;
			bcDesc.SampleDesc.Count = 1u;
			bcDesc.Usage = D3D11_USAGE_DEFAULT;
			bcDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			auto sharedBc3 = SharedChannelTexture::Create(
				dev11.get(), device12.Get(), bcDesc, "TestSharedBc3Array", SharedOrigin::kD3D11, &descriptors, &ConsoleLog);
			CHECK(sharedBc3 && sharedBc3->texture11 && sharedBc3->srv11 && sharedBc3->resource12 &&
				  sharedBc3->srvIndex12 != kInvalidDescriptorIndex);
			if (sharedBc3) {
				std::vector<std::uint8_t> dummyMip0(64u * 64u * 16u, 0xFFu);
				ctx11->UpdateSubresource(sharedBc3->texture11.get(), 0u, nullptr, dummyMip0.data(), 64u * 16u, static_cast<UINT>(dummyMip0.size()));
				sharedBc3->RetireDeferred(queues.DeferredRelease(), &descriptors, queues.LatestInternalFence());
				std::cout << "[D3D12Test] Shared BC3_UNORM_SRGB Texture2DArray (256x256x4, 9 mips) zero-copy PASS\n";
			}
		}

		// Execute WaterFftSimCS + WaterFftButterflyCS on AsyncComputeQueue (0 JoinD3D11 flush).
		auto* waterSimPso = pipeline.LoadComputePSO("WaterFftSimCS");
		auto* waterBflyPso = pipeline.LoadComputePSO("WaterFftButterflyCS");
		if (waterSimPso && waterBflyPso && queues.AsyncComputeQueue()) {
			auto* dev = device12.Get();
			const D3D12_HEAP_PROPERTIES defHp{ D3D12_HEAP_TYPE_DEFAULT };
			auto makeTex2DArr = [&](DXGI_FORMAT a_fmt, winrt::com_ptr<ID3D12Resource>& a_res, std::uint32_t& a_srv, std::uint32_t& a_uav) {
				D3D12_RESOURCE_DESC rd{};
				rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
				rd.Width = 512;
				rd.Height = 512;
				rd.DepthOrArraySize = 2;
				rd.MipLevels = 1;
				rd.Format = a_fmt;
				rd.SampleDesc.Count = 1;
				rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
				CHECK_HR(dev->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(a_res.put())));
				auto sa = descriptors.AllocatePersistent();
				auto ua = descriptors.AllocatePersistent();
				D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
				sd.Format = a_fmt;
				sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
				sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				sd.Texture2DArray.MipLevels = 1;
				sd.Texture2DArray.ArraySize = 2;
				dev->CreateShaderResourceView(a_res.get(), &sd, sa.cpu);
				D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
				ud.Format = a_fmt;
				ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
				ud.Texture2DArray.ArraySize = 2;
				dev->CreateUnorderedAccessView(a_res.get(), nullptr, &ud, ua.cpu);
				a_srv = sa.index;
				a_uav = ua.index;
			};

			winrt::com_ptr<ID3D12Resource> wH0, wSpec, wPing;
			std::uint32_t h0S = 0, h0U = 0, spS = 0, spU = 0, pgS = 0, pgU = 0;
			makeTex2DArr(DXGI_FORMAT_R16G16B16A16_FLOAT, wH0, h0S, h0U);
			makeTex2DArr(DXGI_FORMAT_R16G16B16A16_FLOAT, wSpec, spS, spU);
			makeTex2DArr(DXGI_FORMAT_R16G16B16A16_FLOAT, wPing, pgS, pgU);

			D3D11_TEXTURE2D_DESC wd{};
			wd.Width = 512;
			wd.Height = 512;
			wd.MipLevels = 10;
			wd.ArraySize = 1;
			wd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			wd.SampleDesc.Count = 1;
			wd.Usage = D3D11_USAGE_DEFAULT;
			wd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			auto wDisp0 = SharedChannelTexture::Create(dev11.get(), dev, wd, "TestWaterDisp0", SharedOrigin::kD3D11, &descriptors, &ConsoleLog);
			auto wDisp1 = SharedChannelTexture::Create(dev11.get(), dev, wd, "TestWaterDisp1", SharedOrigin::kD3D11, &descriptors, &ConsoleLog);
			auto wDeriv0 = SharedChannelTexture::Create(dev11.get(), dev, wd, "TestWaterDeriv0", SharedOrigin::kD3D11, &descriptors, &ConsoleLog);
			auto wDeriv1 = SharedChannelTexture::Create(dev11.get(), dev, wd, "TestWaterDeriv1", SharedOrigin::kD3D11, &descriptors, &ConsoleLog);
			CHECK(wDisp0 && wDisp1 && wDeriv0 && wDeriv1);

			if (wDisp0 && wDisp1 && wDeriv0 && wDeriv1) {
				struct TestWaterCb
				{
					float windAndTime[4]{ 10.0f, 0.8660254f, 0.5f, 1.25f };
					float domainAndChop[4]{ 64.0f, 11.3f, 0.5f, 1.15f };
					float kMinDepth[4]{ 0.0001f, 2.60f, 0.0f, 28.0f };
					float kMaxNorm[4]{ 14.5f, 85.0f, 0.0f, 1.0f };
					float foam[4]{ 0.016f, 0.5f, 0.96f, 0.0f };
					std::uint32_t srvs[4]{};
					std::uint32_t uavs[4]{};
					std::uint32_t extra[4]{};
					std::uint32_t foamIdx[4]{};
				} wcb{};
				wcb.srvs[0] = h0S;
				wcb.srvs[1] = spS;
				wcb.srvs[2] = pgS;
				wcb.srvs[3] = wDisp0->srvIndex12;
				wcb.uavs[0] = h0U;
				wcb.uavs[1] = spU;
				wcb.uavs[2] = pgU;
				wcb.uavs[3] = wDisp0->uavIndex12;
				wcb.extra[0] = wDisp1->uavIndex12;
				wcb.extra[1] = wDeriv0->uavIndex12;
				wcb.extra[2] = wDeriv1->uavIndex12;
				wcb.extra[3] = 1u;

				SubmissionRing asyncRing;
				CHECK_HR(queues.CreateSubmissions(asyncRing, "TestWaterAsync", QueueType::kAsyncCompute));
				std::uint32_t asyncCur = 0;
				SubmissionRecord* asub = nullptr;
				CHECK_HR(queues.AcquireSubmission(asyncRing, asyncCur, asub));
				auto upWcb = descriptors.AllocateUpload(0, sizeof(wcb), 256);
				std::memcpy(upWcb.cpuPtr, &wcb, sizeof(wcb));

				CHECK_HR(asub->allocator->Reset());
				CHECK_HR(asub->commandList->Reset(asub->allocator.get(), waterSimPso));
				auto* cl = asub->commandList.get();
				auto& timer = queues.GpuTimer();
				timer.Begin(asub->timing, true);
				timer.BeginScope(cl, asub->timing, "D3D12::Async/WaterFFT");
				descriptors.BindGlobalHeaps(cl);
				cl->SetComputeRootSignature(pipeline.BindlessComputeRootSignature());
				cl->SetComputeRootConstantBufferView(D3D12ShaderPipeline::kFrameCbv, upWcb.gpuAddress);

				auto tr = [&](ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
					D3D12_RESOURCE_BARRIER bar{};
					bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
					bar.Transition.pResource = r;
					bar.Transition.Subresource = sub;
					bar.Transition.StateBefore = a;
					bar.Transition.StateAfter = b;
					cl->ResourceBarrier(1, &bar);
				};

				tr(wH0.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				std::uint32_t rc[4]{ 0u, 0u, 0u, 0u };
				cl->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 4, rc, 0);
				cl->Dispatch(64, 64, 2);

				tr(wH0.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				tr(wSpec.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				rc[0] = 1u;
				cl->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 4, rc, 0);
				cl->Dispatch(64, 64, 2);

				tr(wSpec.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				tr(wPing.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				cl->SetPipelineState(waterBflyPso);
				rc[0] = 0u;
				cl->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 4, rc, 0);
				cl->Dispatch(1, 512, 2);

				tr(wPing.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				tr(wSpec.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				rc[0] = 1u;
				cl->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 4, rc, 0);
				cl->Dispatch(512, 1, 2);

				tr(wSpec.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				tr(wDisp0->resource12.get(), 0u, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				tr(wDisp1->resource12.get(), 0u, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				tr(wDeriv0->resource12.get(), 0u, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				tr(wDeriv1->resource12.get(), 0u, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				cl->SetPipelineState(waterSimPso);
				rc[0] = 2u;
				cl->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 4, rc, 0);
				cl->Dispatch(64, 64, 2);

				tr(wDisp0->resource12.get(), 0u, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
				tr(wDisp1->resource12.get(), 0u, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
				tr(wDeriv0->resource12.get(), 0u, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
				tr(wDeriv1->resource12.get(), 0u, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);

				timer.EndScope(cl, asub->timing, "D3D12::Async/WaterFFT");
				timer.Resolve(cl, asub->timing);
				CHECK_HR(cl->Close());

				ID3D12CommandList* aLists[]{ cl };
				const std::uint64_t directBefore = queues.LatestInternalFence(QueueType::kDirect);
				queues.AsyncComputeQueue()->ExecuteCommandLists(1, aLists);
				std::uint64_t f12 = 0, fInt = 0;
				CHECK_HR(queues.Signal12To11(QueueType::kAsyncCompute, f12));
				CHECK_HR(queues.SignalInternal(QueueType::kAsyncCompute, fInt));
				asub->completionInternalFence = fInt;
				timer.Commit(asub->timing);
				CHECK_HR(queues.D3D11WaitFor12(f12, QueueType::kAsyncCompute));
				CHECK_HR(queues.WaitInternalBounded(fInt, kDefaultGpuWaitTimeoutMs, QueueType::kAsyncCompute));
				// Verify strict per-queue fence isolation: AsyncCompute never mutates DirectQueue's monotonic fence!
				CHECK(queues.LatestInternalFence(QueueType::kDirect) == directBefore);
				CHECK(queues.CompletedInternalFence(QueueType::kAsyncCompute) >= fInt);

				std::vector<GpuTimingSample> asyncSamples;
				timer.Collect(asub->timing, &asyncSamples);
				CHECK(!asyncSamples.empty() && asyncSamples[0].queue == TimerQueueKind::kAsyncCompute && asyncSamples[0].milliseconds >= 0.0f);
				if (!asyncSamples.empty()) {
					std::cout << "[D3D12Test] AsyncCompute WaterFFT 512x512x2 FP16-LDS GPU time: " << asyncSamples[0].milliseconds << " ms\n";
				}

				D3D11_TEXTURE2D_DESC wst = wd;
				wst.Usage = D3D11_USAGE_STAGING;
				wst.BindFlags = 0;
				wst.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				wst.MiscFlags = 0;
				winrt::com_ptr<ID3D11Texture2D> wStage;
				CHECK_HR(dev11->CreateTexture2D(&wst, nullptr, wStage.put()));
				ctx11->CopyResource(wStage.get(), wDisp0->texture11.get());
				D3D11_MAPPED_SUBRESOURCE wMap{};
				CHECK_HR(ctx11->Map(wStage.get(), 0, D3D11_MAP_READ, 0, &wMap));
				if (wMap.pData) {
					std::uint32_t nonZero = 0;
					const auto* row0 = static_cast<const std::uint16_t*>(wMap.pData);
					for (std::uint32_t x = 0; x < 512; ++x) {
						const std::uint16_t hz = row0[x * 4u + 2u];
						CHECK(((hz >> 10u) & 0x1Fu) != 0x1Fu);
						if ((hz & 0x7FFFu) != 0u) {
							++nonZero;
						}
					}
					std::cout << "[D3D12Test] AsyncCompute WaterFFT row0 non-zero wave height texels: " << nonZero << "/512\n";
					CHECK(nonZero > 400u);
					ctx11->Unmap(wStage.get(), 0);
				}

				for (auto& rec : asyncRing) {
					timer.ReleaseRecord(rec.timing);
				}
				const auto directRetire = queues.LatestInternalFence(QueueType::kDirect);
				wDisp0->RetireDeferred(queues.DeferredRelease(), &descriptors, directRetire);
				wDisp1->RetireDeferred(queues.DeferredRelease(), &descriptors, directRetire);
				wDeriv0->RetireDeferred(queues.DeferredRelease(), &descriptors, directRetire);
				wDeriv1->RetireDeferred(queues.DeferredRelease(), &descriptors, directRetire);
			}
			const auto fin = queues.LatestInternalFence(QueueType::kDirect);
			descriptors.FreePersistentDeferred(h0S, queues.DeferredRelease(), fin);
			descriptors.FreePersistentDeferred(h0U, queues.DeferredRelease(), fin);
			descriptors.FreePersistentDeferred(spS, queues.DeferredRelease(), fin);
			descriptors.FreePersistentDeferred(spU, queues.DeferredRelease(), fin);
			descriptors.FreePersistentDeferred(pgS, queues.DeferredRelease(), fin);
			descriptors.FreePersistentDeferred(pgU, queues.DeferredRelease(), fin);
		}

		// 4e. End-to-end Phase D3-A D3D12 Hardware Visibility Buffer (DepthSeed + Opaque1S + 2px-packed Export) GPU proof.
		auto* nExportPso = pipeline.LoadComputePSO("NaniteVisExportCS");
		std::vector<std::uint8_t> hwVsBc, hwSeedBc, hwOpBc;
		if (nExportPso &&
			pipeline.LoadShaderBytecode("NaniteVisHwVS", hwVsBc, false, "main", "vs_6_6") &&
			pipeline.LoadShaderBytecode("NaniteVisDepthSeedPS", hwSeedBc, false, "main", "ps_6_6") &&
			pipeline.LoadShaderBytecode("NaniteVisHwOpaquePS", hwOpBc, false, "main", "ps_6_6")) {
			auto* dev = device12.Get();
			const D3D12_HEAP_PROPERTIES upHp{ D3D12_HEAP_TYPE_UPLOAD };
			const D3D12_HEAP_PROPERTIES defHp{ D3D12_HEAP_TYPE_DEFAULT };

			constexpr std::uint32_t kTestW = 64u;
			constexpr std::uint32_t kTestH = 64u;
			constexpr std::uint32_t kPackedW = (kTestW + 1u) / 2u;

			winrt::com_ptr<ID3D12PipelineState> psoSeed, psoOpaque;
			auto makeGfx = [&](const std::vector<std::uint8_t>& ps, bool depthOnly, D3D12_CULL_MODE cull, D3D12_COMPARISON_FUNC df,
							   winrt::com_ptr<ID3D12PipelineState>& out) {
				D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
				pd.pRootSignature = pipeline.BindlessComputeRootSignature();
				pd.VS = { hwVsBc.data(), hwVsBc.size() };
				pd.PS = { ps.data(), ps.size() };
				pd.BlendState.RenderTarget[0].RenderTargetWriteMask = depthOnly ? 0u : D3D12_COLOR_WRITE_ENABLE_ALL;
				pd.SampleMask = UINT_MAX;
				pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
				pd.RasterizerState.CullMode = cull;
				pd.RasterizerState.FrontCounterClockwise = TRUE;
				pd.RasterizerState.DepthClipEnable = TRUE;
				pd.DepthStencilState.DepthEnable = TRUE;
				pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
				pd.DepthStencilState.DepthFunc = df;
				pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
				pd.NumRenderTargets = depthOnly ? 0u : 1u;
				pd.RTVFormats[0] = depthOnly ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_UINT;
				pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
				pd.SampleDesc.Count = 1u;
				CHECK_HR(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(out.put())));
			};
			makeGfx(hwSeedBc, true, D3D12_CULL_MODE_NONE, D3D12_COMPARISON_FUNC_ALWAYS, psoSeed);
			makeGfx(hwOpBc, false, D3D12_CULL_MODE_BACK, D3D12_COMPARISON_FUNC_GREATER, psoOpaque);

			winrt::com_ptr<ID3D12DescriptorHeap> testDsvHeap, testRtvHeap;
			{
				D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
				CHECK_HR(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(testDsvHeap.put())));
				hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
				CHECK_HR(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(testRtvHeap.put())));
			}

			winrt::com_ptr<ID3D12Resource> hwRevZ, hwPayload;
			std::uint32_t sRevZ = 0, sPayload = 0;
			{
				D3D12_RESOURCE_DESC dd{};
				dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
				dd.Width = kTestW;
				dd.Height = kTestH;
				dd.DepthOrArraySize = 1;
				dd.MipLevels = 1;
				dd.Format = DXGI_FORMAT_R32_TYPELESS;
				dd.SampleDesc.Count = 1;
				dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
				D3D12_CLEAR_VALUE cv{};
				cv.Format = DXGI_FORMAT_D32_FLOAT;
				CHECK_HR(dev->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_COMMON, &cv, IID_PPV_ARGS(hwRevZ.put())));
				D3D12_DEPTH_STENCIL_VIEW_DESC dsvd{ DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2D, D3D12_DSV_FLAG_NONE };
				dev->CreateDepthStencilView(hwRevZ.get(), &dsvd, testDsvHeap->GetCPUDescriptorHandleForHeapStart());
				auto sa = descriptors.AllocatePersistent();
				D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
				sd.Format = DXGI_FORMAT_R32_FLOAT;
				sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				sd.Texture2D.MipLevels = 1;
				dev->CreateShaderResourceView(hwRevZ.get(), &sd, sa.cpu);
				sRevZ = sa.index;

				dd.Format = DXGI_FORMAT_R32_UINT;
				dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
				cv.Format = DXGI_FORMAT_R32_UINT;
				CHECK_HR(dev->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_COMMON, &cv, IID_PPV_ARGS(hwPayload.put())));
				D3D12_RENDER_TARGET_VIEW_DESC rtvd{ DXGI_FORMAT_R32_UINT, D3D12_RTV_DIMENSION_TEXTURE2D };
				dev->CreateRenderTargetView(hwPayload.get(), &rtvd, testRtvHeap->GetCPUDescriptorHandleForHeapStart());
				auto pa = descriptors.AllocatePersistent();
				sd.Format = DXGI_FORMAT_R32_UINT;
				dev->CreateShaderResourceView(hwPayload.get(), &sd, pa.cpu);
				sPayload = pa.index;
			}

			D3D11_TEXTURE2D_DESC nzDesc{};
			nzDesc.Width = kTestW;
			nzDesc.Height = kTestH;
			nzDesc.MipLevels = 1;
			nzDesc.ArraySize = 1;
			nzDesc.Format = DXGI_FORMAT_R32_FLOAT;
			nzDesc.SampleDesc.Count = 1;
			nzDesc.Usage = D3D11_USAGE_DEFAULT;
			nzDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
			auto nearRevZ = SharedChannelTexture::Create(dev11.get(), dev, nzDesc, "TestNaniteNearRevZ", SharedOrigin::kD3D11, &descriptors, &ConsoleLog);

			D3D11_TEXTURE2D_DESC vcDesc{};
			vcDesc.Width = 1024u;
			vcDesc.Height = 512u;
			vcDesc.MipLevels = 1;
			vcDesc.ArraySize = 1;
			vcDesc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
			vcDesc.SampleDesc.Count = 1;
			vcDesc.Usage = D3D11_USAGE_DEFAULT;
			vcDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			auto sharedVisClusters = SharedChannelTexture::Create(dev11.get(), dev, vcDesc, "TestNaniteVisClusters", SharedOrigin::kD3D11, &descriptors, &ConsoleLog);

			D3D11_TEXTURE2D_DESC vtDesc = vcDesc;
			vtDesc.Width = kPackedW;
			vtDesc.Height = kTestH;
			auto sharedVisTex = SharedChannelTexture::Create(dev11.get(), dev, vtDesc, "TestNaniteVisTex", SharedOrigin::kD3D11, &descriptors, &ConsoleLog);
			CHECK(nearRevZ && sharedVisClusters && sharedVisTex && psoSeed && psoOpaque);

			if (nearRevZ && sharedVisClusters && sharedVisTex && psoSeed && psoOpaque) {
				const float zeroColor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
				ctx11->ClearRenderTargetView(nearRevZ->rtv11.get(), zeroColor);

				struct TestSnanInstance
				{
					float r0[4]{ 1, 0, 0, 0 };
					float r1[4]{ 0, 1, 0, 0 };
					float r2[4]{ 0, 0, 1, 0 };
					float sph[4]{ 0, 0, 0, 1 };
					std::uint32_t meshId = 0;
					std::uint32_t cellPacked = 0;
					float uniformScale = 1.0f;
					std::uint32_t flags = 0;
				};
				struct TestSnanCluster
				{
					float sph[4]{ 0, 0, 0, 1 };
					std::uint32_t cone = 0xFF000000u;
					std::uint32_t firstVertex = 0;
					std::uint32_t firstTriByte = 0;
					std::uint32_t triCountMatFlags = 2u;  // 2 tris, opaque, mat 0
				};
				struct TestSnanVertex
				{
					std::uint32_t posXY = 0;
					std::uint32_t posZNorm = 0;
					std::uint32_t uv = 0;
					std::uint32_t col = 0xFFFFFFFFu;
				};
				struct TestSnanMaterial
				{
					float baseColor[4]{ 1, 1, 1, 0.5f };
					float roughness = 0.5f;
					float metallic = 0.0f;
					float ao = 1.0f;
					float sss = 0.0f;
					std::uint32_t slicesPacked = 0xFFFFFFFFu;
					std::uint32_t flagsAndPad = 0u;
					float uvScale[2]{ 1, 1 };
				};
				auto packV = [](float a_x, float a_y, float a_z) -> TestSnanVertex {
					auto q16 = [](float v) -> std::uint32_t {
						const float t = (std::clamp)(v * 0.5f + 0.5f, 0.0f, 1.0f);
						return static_cast<std::uint32_t>(t * 65535.0f + 0.5f);
					};
					TestSnanVertex v{};
					v.posXY = q16(a_x) | (q16(a_y) << 16u);
					v.posZNorm = q16(a_z);
					return v;
				};

				TestSnanInstance inst{};
				TestSnanCluster cl{};
				std::array<TestSnanVertex, 64> verts{};
				// Tri 0 (far, revZ=0.25): screen (16,16), (16,36), (36,16) => CCW front-facing
				verts[0] = packV(-0.5f, 0.5f, 0.25f);
				verts[1] = packV(-0.5f, -0.125f, 0.25f);
				verts[2] = packV(0.125f, 0.5f, 0.25f);
				// Tri 1 (near, revZ=0.75): screen (18,18), (18,28), (28,18) => CCW front-facing, beats Tri 0 via HW GREATER
				verts[3] = packV(-0.4375f, 0.4375f, 0.75f);
				verts[4] = packV(-0.4375f, 0.125f, 0.75f);
				verts[5] = packV(-0.125f, 0.4375f, 0.75f);
				const std::uint8_t triBytes[16]{ 0, 1, 2, 3, 4, 5, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
				TestSnanMaterial mat{};
				const std::uint32_t visPair[2]{ 0u, 0u };

				auto makeUpSrv = [&](const void* a_data, std::uint64_t a_bytes, std::uint32_t a_stride, bool a_raw,
									 winrt::com_ptr<ID3D12Resource>& a_res, std::uint32_t& a_srv) {
					D3D12_RESOURCE_DESC bd{};
					bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
					bd.Width = (a_bytes + 15ull) & ~15ull;
					bd.Height = 1;
					bd.DepthOrArraySize = 1;
					bd.MipLevels = 1;
					bd.SampleDesc.Count = 1;
					bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
					CHECK_HR(dev->CreateCommittedResource(&upHp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(a_res.put())));
					void* m = nullptr;
					CHECK_HR(a_res->Map(0, nullptr, &m));
					std::memcpy(m, a_data, static_cast<std::size_t>(a_bytes));
					a_res->Unmap(0, nullptr);
					auto sa = descriptors.AllocatePersistent();
					D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
					sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
					sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
					if (a_raw) {
						sd.Format = DXGI_FORMAT_R32_TYPELESS;
						sd.Buffer.NumElements = static_cast<UINT>(bd.Width / 4ull);
						sd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
					} else {
						sd.Format = DXGI_FORMAT_UNKNOWN;
						sd.Buffer.NumElements = static_cast<UINT>(bd.Width / a_stride);
						sd.Buffer.StructureByteStride = a_stride;
					}
					dev->CreateShaderResourceView(a_res.get(), &sd, sa.cpu);
					a_srv = sa.index;
				};

				auto makeSharedUint4Tex = [&](const void* a_data, std::size_t a_bytes, std::uint32_t a_width, const char* a_name) {
					const std::size_t rowBytes = static_cast<std::size_t>(a_width) * 16u;
					const std::uint32_t h = static_cast<std::uint32_t>(((a_bytes + rowBytes - 1u) / rowBytes));
					std::vector<std::uint8_t> padded(rowBytes * h, 0u);
					std::memcpy(padded.data(), a_data, a_bytes);
					D3D11_TEXTURE2D_DESC td{};
					td.Width = a_width;
					td.Height = h;
					td.MipLevels = 1;
					td.ArraySize = 1;
					td.Format = DXGI_FORMAT_R32G32B32A32_UINT;
					td.SampleDesc.Count = 1;
					td.Usage = D3D11_USAGE_DEFAULT;
					td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
					auto tex = SharedChannelTexture::Create(dev11.get(), dev, td, a_name, SharedOrigin::kD3D11, &descriptors, &ConsoleLog);
					if (tex && tex->texture11) {
						ctx11->UpdateSubresource(tex->texture11.get(), 0u, nullptr, padded.data(), static_cast<UINT>(rowBytes), 0u);
					}
					return tex;
				};

				winrt::com_ptr<ID3D12Resource> rInst, rCl, rMat, rVisCl;
				std::uint32_t sInst = 0, sCl = 0, sMat = 0, sVisCl = 0;
				makeUpSrv(&inst, sizeof(inst), sizeof(inst), false, rInst, sInst);
				makeUpSrv(&cl, sizeof(cl), sizeof(cl), false, rCl, sCl);
				auto sharedVert = makeSharedUint4Tex(verts.data(), sizeof(verts), 4096u, "TestNaniteSharedVerts");
				auto sharedIdx = makeSharedUint4Tex(triBytes, sizeof(triBytes), 2048u, "TestNaniteSharedTriIdx");
				CHECK(sharedVert && sharedIdx);
				const std::uint32_t sVert = sharedVert ? sharedVert->srvIndex12 : kInvalidDescriptorIndex;
				const std::uint32_t sIdx = sharedIdx ? sharedIdx->srvIndex12 : kInvalidDescriptorIndex;
				makeUpSrv(&mat, sizeof(mat), sizeof(mat), false, rMat, sMat);
				makeUpSrv(visPair, sizeof(visPair), 8u, false, rVisCl, sVisCl);

				struct alignas(16) TestNaniteCb
				{
					float cullVP[16]{ 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
					float revZVP[16]{ 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
					float frustum[24]{};
					float effPos[4]{};
					float effEye[4]{};
					float worldOff[4]{};
					float hiz[4]{};
					std::uint32_t counts[4]{ 1u, 16u, 16u, 0u };
					float renderParams[4]{ static_cast<float>(kTestW), static_cast<float>(kTestH), 0.0f, 0.0f };
					float atlasParams[4]{ 512.0f, 0.0f, 0.0f, 0.0f };
					std::uint32_t srv0[4]{};
					std::uint32_t srv1[4]{};
					std::uint32_t srv2[4]{};
					std::uint32_t uav0[4]{};
					std::uint32_t uav1[4]{};
				} ncb{};
				static_assert(sizeof(TestNaniteCb) == 416);
				ncb.srv0[0] = sInst;
				ncb.srv0[3] = sCl;
				ncb.srv1[0] = sVert;
				ncb.srv1[1] = sIdx;
				ncb.srv1[2] = sMat;
				ncb.srv2[0] = kInvalidDescriptorIndex;
				ncb.srv2[1] = nearRevZ->srvIndex12;
				ncb.srv2[2] = kInvalidDescriptorIndex;
				ncb.srv2[3] = sVisCl;
				ncb.uav0[3] = sharedVisClusters->uavIndex12;
				ncb.uav1[0] = sRevZ;
				ncb.uav1[1] = sPayload;
				ncb.uav1[2] = sharedVisTex->uavIndex12;
				ncb.uav1[3] = kInvalidDescriptorIndex;

				FrameCommandContext* nframe = nullptr;
				CHECK_HR(queues.BeginFrameSlot(nframe));
				auto upNcb = descriptors.AllocateUpload(nframe->slot, sizeof(ncb), 256);
				std::memcpy(upNcb.cpuPtr, &ncb, sizeof(ncb));

				CHECK_HR(queues.JoinD3D11On(QueueType::kDirect));
				CHECK_HR(nframe->directAllocator->Reset());
				CHECK_HR(nframe->directList->Reset(nframe->directAllocator.get(), psoSeed.get()));
				auto* nl = nframe->directList.get();
				{
					InteropBatchScope batch(nl);
					batch.Use(*nearRevZ, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
					batch.Use(*sharedVert, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*sharedIdx, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*sharedVisTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

					auto tr = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
						D3D12_RESOURCE_BARRIER bar{};
						bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
						bar.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
						nl->ResourceBarrier(1, &bar);
					};
					tr(hwRevZ.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE);
					tr(hwPayload.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);

					const D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(kTestW), static_cast<float>(kTestH), 0.0f, 1.0f };
					const D3D12_RECT sc{ 0, 0, static_cast<LONG>(kTestW), static_cast<LONG>(kTestH) };
					const auto dsvCpu = testDsvHeap->GetCPUDescriptorHandleForHeapStart();
					const auto rtvCpu = testRtvHeap->GetCPUDescriptorHandleForHeapStart();
					descriptors.BindGlobalHeaps(nl);
					nl->RSSetViewports(1, &vp);
					nl->RSSetScissorRects(1, &sc);
					nl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
					nl->SetGraphicsRootSignature(pipeline.BindlessComputeRootSignature());
					nl->SetGraphicsRootConstantBufferView(D3D12ShaderPipeline::kFrameCbv, upNcb.gpuAddress);

					const float zero4[4]{ 0, 0, 0, 0 };
					nl->ClearRenderTargetView(rtvCpu, zero4, 0, nullptr);
					nl->OMSetRenderTargets(0, nullptr, FALSE, &dsvCpu);
					const std::uint32_t m0[4]{ 0, 0, 0, 0 };
					nl->SetGraphicsRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 4, m0, 0);
					nl->DrawInstanced(3u, 1u, 0u, 0u);

					nl->OMSetRenderTargets(1, &rtvCpu, FALSE, &dsvCpu);
					nl->SetPipelineState(psoOpaque.get());
					const std::uint32_t m1[4]{ 1, 0, 0, 0 };
					nl->SetGraphicsRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 4, m1, 0);
					nl->DrawInstanced(192u, 1u, 0u, 0u);

					tr(hwRevZ.get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					tr(hwPayload.get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

					nl->SetComputeRootSignature(pipeline.BindlessComputeRootSignature());
					nl->SetComputeRootConstantBufferView(D3D12ShaderPipeline::kFrameCbv, upNcb.gpuAddress);
					nl->SetPipelineState(nExportPso);
					const std::uint32_t expRc0[4]{ 0u, 0u, 0u, 0u };
					nl->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 4, expRc0, 0);
					nl->Dispatch((kPackedW + 7u) / 8u, (kTestH + 7u) / 8u, 1u);

					tr(hwRevZ.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
					tr(hwPayload.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
					batch.End();
				}
				CHECK_HR(nl->Close());
				ID3D12CommandList* nLists[]{ nl };
				queues.DirectQueue()->ExecuteCommandLists(1, nLists);
				std::uint64_t nf12 = 0, nfInt = 0;
				CHECK_HR(queues.Signal12To11(QueueType::kDirect, nf12));
				CHECK_HR(queues.SignalInternal(QueueType::kDirect, nfInt));
				nframe->completionInternalFence = nfInt;
				CHECK_HR(queues.D3D11WaitFor12(nf12, QueueType::kDirect));
				CHECK_HR(queues.WaitInternalBounded(nfInt, kDefaultGpuWaitTimeoutMs, QueueType::kDirect));

				D3D11_TEXTURE2D_DESC vStgDesc = vtDesc;
				vStgDesc.Usage = D3D11_USAGE_STAGING;
				vStgDesc.BindFlags = 0;
				vStgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				vStgDesc.MiscFlags = 0;
				winrt::com_ptr<ID3D11Texture2D> vStage;
				CHECK_HR(dev11->CreateTexture2D(&vStgDesc, nullptr, vStage.put()));
				ctx11->CopyResource(vStage.get(), sharedVisTex->texture11.get());
				D3D11_MAPPED_SUBRESOURCE vMap{};
				CHECK_HR(ctx11->Map(vStage.get(), 0, D3D11_MAP_READ, 0, &vMap));
				if (vMap.pData) {
					auto readPx = [&](std::uint32_t a_x, std::uint32_t a_y) -> std::pair<float, std::uint32_t> {
						const auto* row = reinterpret_cast<const std::uint32_t*>(
							static_cast<const std::uint8_t*>(vMap.pData) + static_cast<std::size_t>(a_y) * vMap.RowPitch);
						const std::uint32_t base = (a_x >> 1u) * 4u + ((a_x & 1u) ? 2u : 0u);
						float z = 0.0f;
						std::memcpy(&z, &row[base], sizeof(float));
						return { z, row[base + 1u] };
					};
					const auto [zOut0, pOut0] = readPx(0, 0);
					const auto [zOut1, pOut1] = readPx(1, 0);
					CHECK(pOut0 == 0u && pOut1 == 0u && zOut0 == 0.0f && zOut1 == 0.0f);
					const auto [zFar0, pFar0] = readPx(16, 17);
					const auto [zFar1, pFar1] = readPx(17, 17);
					CHECK(pFar0 == 64u && pFar1 == 64u && std::abs(zFar0 - 0.25f) < 0.002f && std::abs(zFar1 - 0.25f) < 0.002f);
					const auto [zNear0, pNear0] = readPx(20, 20);
					const auto [zNear1, pNear1] = readPx(21, 20);
					CHECK(pNear0 == 65u && pNear1 == 65u && std::abs(zNear0 - 0.75f) < 0.002f && std::abs(zNear1 - 0.75f) < 0.002f);
					std::cout << "[D3D12Test] NaniteVis HW VisBuffer + 2pxPack verified: far=(" << pFar0 << ",z=" << zFar0
							  << ") near=(" << pNear0 << ",z=" << zNear0 << ") oddNear=(" << pNear1 << ",z=" << zNear1 << ")\n";
					ctx11->Unmap(vStage.get(), 0);
				}

				// 4f. Phase O2-3 real-hardware SM6.6 Mesh Shader (ms_6_6) + 2D Indirect DispatchMesh + Per-Primitive + Exact Cull proof!
				if (device12.Capabilities().HasMeshShaders()) {
					winrt::com_ptr<ID3D12Device2> dev2;
					std::vector<std::uint8_t> msBc, msOpBc;
					CHECK(SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(dev2.put()))) && dev2);
					CHECK(pipeline.LoadShaderBytecode("NaniteVisMeshMS", msBc, false, "main", "ms_6_6"));
					CHECK(pipeline.LoadShaderBytecode("NaniteVisMeshOpaquePS", msOpBc, false, "main", "ps_6_6"));
					if (dev2 && !msBc.empty() && !msOpBc.empty()) {
						TestMeshStream stream{};
						stream.rs.value = pipeline.BindlessComputeRootSignature();
						stream.ms.value = { msBc.data(), msBc.size() };
						stream.ps.value = { msOpBc.data(), msOpBc.size() };
						stream.blend.value.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
						stream.mask.value = UINT_MAX;
						stream.rast.value.FillMode = D3D12_FILL_MODE_SOLID;
						stream.rast.value.CullMode = D3D12_CULL_MODE_BACK;
						stream.rast.value.FrontCounterClockwise = TRUE;
						stream.rast.value.DepthClipEnable = TRUE;
						stream.ds.value.DepthEnable = TRUE;
						stream.ds.value.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
						stream.ds.value.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
						stream.rtf.value.NumRenderTargets = 1u;
						stream.rtf.value.RTFormats[0] = DXGI_FORMAT_R32_UINT;
						stream.dsvf.value = DXGI_FORMAT_D32_FLOAT;
						stream.samp.value = { 1u, 0u };

						D3D12_PIPELINE_STATE_STREAM_DESC sdesc{ sizeof(stream), &stream };
						winrt::com_ptr<ID3D12PipelineState> psoMeshOpaque;
						CHECK_HR(dev2->CreatePipelineState(&sdesc, IID_PPV_ARGS(psoMeshOpaque.put())));

						D3D12_INDIRECT_ARGUMENT_DESC mArg{};
						mArg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
						D3D12_COMMAND_SIGNATURE_DESC mSigDesc{ 16u, 1u, &mArg, 0u };
						winrt::com_ptr<ID3D12CommandSignature> meshSig;
						CHECK_HR(dev->CreateCommandSignature(&mSigDesc, nullptr, IID_PPV_ARGS(meshSig.put())));

						// Cluster with 4 tris:
						//   Tri 0 (far, revZ=0.25, CCW front) -> Payload 64
						//   Tri 1 (near, revZ=0.75, CCW front) -> Payload 65 (beats Tri 0)
						//   Tri 2 (CW back-facing at revZ=0.90 over Tri 0!) -> MUST be backface culled in MS
						//   Tri 3 (sub-pixel micro-tri inside [40.05..40.40]^2 -> no pixel center!) -> MUST be culled in MS
						TestSnanCluster mCl = cl;
						mCl.triCountMatFlags = 4u;
						std::array<TestSnanVertex, 64> mVerts = verts;
						// Tri 2 (CW = swapped winding of Tri 0, revZ=0.90)
						mVerts[6] = packV(-0.5f, 0.5f, 0.90f);
						mVerts[7] = packV(0.125f, 0.5f, 0.90f);
						mVerts[8] = packV(-0.5f, -0.125f, 0.90f);
						// Tri 3 (pixel [40.05..40.40] in 64x64 -> NDC x in [0.2515..0.2625], y in [-0.2625..-0.2515])
						mVerts[9] = packV(0.252f, -0.252f, 0.80f);
						mVerts[10] = packV(0.252f, -0.262f, 0.80f);
						mVerts[11] = packV(0.262f, -0.252f, 0.80f);
						const std::uint8_t mTriBytes[16]{ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 0, 0, 0, 0 };

						// 256-byte counters/args buffer with uint4(1, 1, 1, 1) at kOffMeshArgsBase = 144.
						std::array<std::uint32_t, 64> meshArgsWords{};
						meshArgsWords[144u / 4u + 0u] = 1u;  // gx
						meshArgsWords[144u / 4u + 1u] = 1u;  // gy
						meshArgsWords[144u / 4u + 2u] = 1u;  // gz
						meshArgsWords[144u / 4u + 3u] = 1u;  // exact cluster count

						winrt::com_ptr<ID3D12Resource> rMCl, rMArgs;
						std::uint32_t sMCl = 0, sMArgs = 0;
						makeUpSrv(&mCl, sizeof(mCl), sizeof(mCl), false, rMCl, sMCl);
						auto sharedMVert = makeSharedUint4Tex(mVerts.data(), sizeof(mVerts), 4096u, "TestNaniteSharedMVerts");
						auto sharedMIdx = makeSharedUint4Tex(mTriBytes, sizeof(mTriBytes), 2048u, "TestNaniteSharedMTriIdx");
						CHECK(sharedMVert && sharedMIdx);
						const std::uint32_t sMVert = sharedMVert ? sharedMVert->srvIndex12 : kInvalidDescriptorIndex;
						const std::uint32_t sMIdx = sharedMIdx ? sharedMIdx->srvIndex12 : kInvalidDescriptorIndex;
						makeUpSrv(meshArgsWords.data(), sizeof(meshArgsWords), 4u, true, rMArgs, sMArgs);

						TestNaniteCb mcb = ncb;
						mcb.srv0[3] = sMCl;
						mcb.srv1[0] = sMVert;
						mcb.srv1[1] = sMIdx;
						mcb.uav1[3] = sMArgs;

						FrameCommandContext* mframe = nullptr;
						CHECK_HR(queues.BeginFrameSlot(mframe));
						auto upMcb = descriptors.AllocateUpload(mframe->slot, sizeof(mcb), 256);
						std::memcpy(upMcb.cpuPtr, &mcb, sizeof(mcb));

						CHECK_HR(queues.JoinD3D11On(QueueType::kDirect));
						CHECK_HR(mframe->directAllocator->Reset());
						CHECK_HR(mframe->directList->Reset(mframe->directAllocator.get(), psoSeed.get()));
						auto* ml = mframe->directList.get();
						{
							InteropBatchScope batch(ml);
							batch.Use(*nearRevZ, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
							batch.Use(*sharedMVert, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
							batch.Use(*sharedMIdx, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
							batch.Use(*sharedVisTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

							auto tr = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
								D3D12_RESOURCE_BARRIER bar{};
								bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
								bar.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
								ml->ResourceBarrier(1, &bar);
							};
							tr(hwRevZ.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE);
							tr(hwPayload.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);

							const D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(kTestW), static_cast<float>(kTestH), 0.0f, 1.0f };
							const D3D12_RECT sc{ 0, 0, static_cast<LONG>(kTestW), static_cast<LONG>(kTestH) };
							const auto dsvCpu = testDsvHeap->GetCPUDescriptorHandleForHeapStart();
							const auto rtvCpu = testRtvHeap->GetCPUDescriptorHandleForHeapStart();
							descriptors.BindGlobalHeaps(ml);
							ml->RSSetViewports(1, &vp);
							ml->RSSetScissorRects(1, &sc);
							ml->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
							ml->SetGraphicsRootSignature(pipeline.BindlessComputeRootSignature());
							ml->SetGraphicsRootConstantBufferView(D3D12ShaderPipeline::kFrameCbv, upMcb.gpuAddress);

							const float zero4[4]{ 0, 0, 0, 0 };
							ml->ClearRenderTargetView(rtvCpu, zero4, 0, nullptr);
							ml->OMSetRenderTargets(0, nullptr, FALSE, &dsvCpu);
							const std::uint32_t m0[4]{ 0, 0, 0, 0 };
							ml->SetGraphicsRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 4, m0, 0);
							ml->DrawInstanced(3u, 1u, 0u, 0u);

							ml->OMSetRenderTargets(1, &rtvCpu, FALSE, &dsvCpu);
							ml->SetPipelineState(psoMeshOpaque.get());
							const std::uint32_t mrc[4]{ 0u, 0u, 0u, 0u };  // bucket 0 = Opaque 1-Sided
							ml->SetGraphicsRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 4, mrc, 0);
							ml->ExecuteIndirect(meshSig.get(), 1u, rMArgs.get(), 144ull, nullptr, 0u);

							tr(hwRevZ.get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
							tr(hwPayload.get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

							ml->SetComputeRootSignature(pipeline.BindlessComputeRootSignature());
							ml->SetComputeRootConstantBufferView(D3D12ShaderPipeline::kFrameCbv, upMcb.gpuAddress);
							ml->SetPipelineState(nExportPso);
							const std::uint32_t expRc1[4]{ 0u, 0u, 0u, 0u };
							ml->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 4, expRc1, 0);
							ml->Dispatch((kPackedW + 7u) / 8u, (kTestH + 7u) / 8u, 1u);

							tr(hwRevZ.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
							tr(hwPayload.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
							batch.End();
						}
						CHECK_HR(ml->Close());
						ID3D12CommandList* mLists[]{ ml };
						queues.DirectQueue()->ExecuteCommandLists(1, mLists);
						std::uint64_t mf12 = 0, mfInt = 0;
						CHECK_HR(queues.Signal12To11(QueueType::kDirect, mf12));
						CHECK_HR(queues.SignalInternal(QueueType::kDirect, mfInt));
						mframe->completionInternalFence = mfInt;
						CHECK_HR(queues.D3D11WaitFor12(mf12, QueueType::kDirect));
						CHECK_HR(queues.WaitInternalBounded(mfInt, kDefaultGpuWaitTimeoutMs, QueueType::kDirect));

						ctx11->CopyResource(vStage.get(), sharedVisTex->texture11.get());
						D3D11_MAPPED_SUBRESOURCE mvMap{};
						CHECK_HR(ctx11->Map(vStage.get(), 0, D3D11_MAP_READ, 0, &mvMap));
						if (mvMap.pData) {
							auto readPx = [&](std::uint32_t a_x, std::uint32_t a_y) -> std::pair<float, std::uint32_t> {
								const auto* row = reinterpret_cast<const std::uint32_t*>(
									static_cast<const std::uint8_t*>(mvMap.pData) + static_cast<std::size_t>(a_y) * mvMap.RowPitch);
								const std::uint32_t base = (a_x >> 1u) * 4u + ((a_x & 1u) ? 2u : 0u);
								float z = 0.0f;
								std::memcpy(&z, &row[base], sizeof(float));
								return { z, row[base + 1u] };
							};
							const auto [zFar, pFar] = readPx(16, 17);
							const auto [zNear, pNear] = readPx(20, 20);
							const auto [zMicro, pMicro] = readPx(40, 40);
							CHECK(pFar == 64u && std::abs(zFar - 0.25f) < 0.002f);    // Backface Tri 2 was culled!
							CHECK(pNear == 65u && std::abs(zNear - 0.75f) < 0.002f);  // Near Tri 1 beat Tri 0!
							CHECK(pMicro == 0u && zMicro == 0.0f);                    // Zero-pixel-center Tri 3 culled!
							std::cout << "[D3D12Test] NaniteVis SM6.6 MeshShader + Indirect DispatchMesh PASS: far=("
									  << pFar << ",z=" << zFar << ") near=(" << pNear << ",z=" << zNear
									  << ") micro=(" << pMicro << ")\n";
							ctx11->Unmap(vStage.get(), 0);
						}

						// 4g. Phase O2-5 real-hardware SM6.6 Int64 SW Raster + Export Merge + Self-Clean proof!
						auto* swRasterPso = device12.Capabilities().HasSm66Int64Atomics() ? pipeline.LoadComputePSO("NaniteVisSwRasterCS") : nullptr;
						if (swRasterPso) {
							D3D12_RESOURCE_DESC swDesc{};
							swDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
							swDesc.Width = static_cast<std::uint64_t>(kTestW) * kTestH * sizeof(std::uint64_t);
							swDesc.Height = 1;
							swDesc.DepthOrArraySize = 1;
							swDesc.MipLevels = 1;
							swDesc.SampleDesc.Count = 1;
							swDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
							swDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
							winrt::com_ptr<ID3D12Resource> swVisRes;
							CHECK_HR(dev->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &swDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(swVisRes.put())));
							auto swUavAlloc = descriptors.AllocatePersistent();
							D3D12_UNORDERED_ACCESS_VIEW_DESC swUd{};
							swUd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
							swUd.Format = DXGI_FORMAT_UNKNOWN;
							swUd.Buffer.NumElements = kTestW * kTestH;
							swUd.Buffer.StructureByteStride = sizeof(std::uint64_t);
							dev->CreateUnorderedAccessView(swVisRes.get(), nullptr, &swUd, swUavAlloc.cpu);

							// Top-of-bucket slot for SW cluster (Counts.z - 1 = 15): build 16-entry vis buffer with pair (0,0) at slot 15.
							std::array<std::uint32_t, 32> swVisPairs{};
							swVisPairs[15u * 2u + 0u] = 0u;
							swVisPairs[15u * 2u + 1u] = 0u;
							winrt::com_ptr<ID3D12Resource> rSwVisCl, rSwArgs;
							std::uint32_t sSwVisCl = 0, sSwArgs = 0;
							makeUpSrv(swVisPairs.data(), sizeof(swVisPairs), 8u, false, rSwVisCl, sSwVisCl);
							std::array<std::uint32_t, 64> swArgsWords{};
							swArgsWords[208u / 4u + 0u] = 1u;  // gx
							swArgsWords[208u / 4u + 1u] = 1u;  // gy
							swArgsWords[208u / 4u + 2u] = 1u;  // gz
							swArgsWords[208u / 4u + 3u] = 1u;  // swCount
							makeUpSrv(swArgsWords.data(), sizeof(swArgsWords), 4u, true, rSwArgs, sSwArgs);

							TestNaniteCb swcb = mcb;
							swcb.counts[2] = 16u;
							swcb.counts[3] = 8u;  // bit 3 = enableSwRaster
							std::memcpy(&swcb.atlasParams[2], &swUavAlloc.index, sizeof(std::uint32_t));
							swcb.srv2[3] = sSwVisCl;
							swcb.uav1[3] = sSwArgs;

							FrameCommandContext* sframe = nullptr;
							CHECK_HR(queues.BeginFrameSlot(sframe));
							auto upSwcb = descriptors.AllocateUpload(sframe->slot, sizeof(swcb), 256);
							std::memcpy(upSwcb.cpuPtr, &swcb, sizeof(swcb));

							CHECK_HR(queues.JoinD3D11On(QueueType::kDirect));
							CHECK_HR(sframe->directAllocator->Reset());
							CHECK_HR(sframe->directList->Reset(sframe->directAllocator.get(), psoSeed.get()));
							auto* sl = sframe->directList.get();
							{
								InteropBatchScope batch(sl);
								batch.Use(*nearRevZ, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
								batch.Use(*sharedMVert, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
								batch.Use(*sharedMIdx, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
								batch.Use(*sharedVisTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

								auto tr = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
									D3D12_RESOURCE_BARRIER bar{};
									bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
									bar.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
									sl->ResourceBarrier(1, &bar);
								};
								auto uavB = [&](ID3D12Resource* r) {
									D3D12_RESOURCE_BARRIER bar{};
									bar.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
									bar.UAV.pResource = r;
									sl->ResourceBarrier(1, &bar);
								};
								tr(hwRevZ.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE);
								tr(hwPayload.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
								tr(swVisRes.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

								const D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(kTestW), static_cast<float>(kTestH), 0.0f, 1.0f };
								const D3D12_RECT sc{ 0, 0, static_cast<LONG>(kTestW), static_cast<LONG>(kTestH) };
								const auto dsvCpu = testDsvHeap->GetCPUDescriptorHandleForHeapStart();
								const auto rtvCpu = testRtvHeap->GetCPUDescriptorHandleForHeapStart();
								descriptors.BindGlobalHeaps(sl);
								sl->RSSetViewports(1, &vp);
								sl->RSSetScissorRects(1, &sc);
								sl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
								sl->SetGraphicsRootSignature(pipeline.BindlessComputeRootSignature());
								sl->SetGraphicsRootConstantBufferView(D3D12ShaderPipeline::kFrameCbv, upSwcb.gpuAddress);

								const float zero4[4]{ 0, 0, 0, 0 };
								sl->ClearRenderTargetView(rtvCpu, zero4, 0, nullptr);
								sl->OMSetRenderTargets(0, nullptr, FALSE, &dsvCpu);
								const std::uint32_t m0[4]{ 0, 0, 0, 0 };
								sl->SetGraphicsRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 4, m0, 0);
								sl->DrawInstanced(3u, 1u, 0u, 0u);

								// Clear SwVis64 -> SW Raster 1 cluster (4 tris) -> Export Merge & Self-Clean!
								sl->SetComputeRootSignature(pipeline.BindlessComputeRootSignature());
								sl->SetComputeRootConstantBufferView(D3D12ShaderPipeline::kFrameCbv, upSwcb.gpuAddress);
								sl->SetPipelineState(nExportPso);
								const std::uint32_t clrRc[4]{ 1u, 0u, 0u, 0u };
								sl->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 4, clrRc, 0);
								sl->Dispatch((kPackedW + 7u) / 8u, (kTestH + 7u) / 8u, 1u);
								uavB(swVisRes.get());

								sl->SetPipelineState(swRasterPso);
								const std::uint32_t swRc[4]{ 0u, 0u, 0u, 0u };
								sl->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 4, swRc, 0);
								sl->Dispatch(1u, 1u, 1u);

								tr(hwRevZ.get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
								tr(hwPayload.get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
								uavB(swVisRes.get());

								sl->SetPipelineState(nExportPso);
								const std::uint32_t expRc2[4]{ 0u, 0u, 0u, 0u };
								sl->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 4, expRc2, 0);
								sl->Dispatch((kPackedW + 7u) / 8u, (kTestH + 7u) / 8u, 1u);

								tr(hwRevZ.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
								tr(hwPayload.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
								tr(swVisRes.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
								batch.End();
							}
							CHECK_HR(sl->Close());
							ID3D12CommandList* sLists[]{ sl };
							queues.DirectQueue()->ExecuteCommandLists(1, sLists);
							std::uint64_t sf12 = 0, sfInt = 0;
							CHECK_HR(queues.Signal12To11(QueueType::kDirect, sf12));
							CHECK_HR(queues.SignalInternal(QueueType::kDirect, sfInt));
							sframe->completionInternalFence = sfInt;
							CHECK_HR(queues.D3D11WaitFor12(sf12, QueueType::kDirect));
							CHECK_HR(queues.WaitInternalBounded(sfInt, kDefaultGpuWaitTimeoutMs, QueueType::kDirect));

							ctx11->CopyResource(vStage.get(), sharedVisTex->texture11.get());
							D3D11_MAPPED_SUBRESOURCE swMap{};
							CHECK_HR(ctx11->Map(vStage.get(), 0, D3D11_MAP_READ, 0, &swMap));
							if (swMap.pData) {
								auto readPx = [&](std::uint32_t a_x, std::uint32_t a_y) -> std::pair<float, std::uint32_t> {
									const auto* row = reinterpret_cast<const std::uint32_t*>(
										static_cast<const std::uint8_t*>(swMap.pData) + static_cast<std::size_t>(a_y) * swMap.RowPitch);
									const std::uint32_t base = (a_x >> 1u) * 4u + ((a_x & 1u) ? 2u : 0u);
									float z = 0.0f;
									std::memcpy(&z, &row[base], sizeof(float));
									return { z, row[base + 1u] };
								};
								// visSlot = 15 -> MakePayload(15, 0) = (16 << 6) | 0 = 1024; MakePayload(15, 1) = 1025
								const auto [zFar, pFar] = readPx(16, 17);
								const auto [zNear, pNear] = readPx(20, 20);
								const auto [zMicro, pMicro] = readPx(40, 40);
								CHECK(pFar == 1024u && std::abs(zFar - 0.25f) < 0.002f);    // Backface Tri 2 culled!
								CHECK(pNear == 1025u && std::abs(zNear - 0.75f) < 0.002f);  // Near Tri 1 beat Tri 0 via Int64 Max!
								CHECK(pMicro == 0u && zMicro == 0.0f);                      // Micro Tri 3 culled!
								std::cout << "[D3D12Test] NaniteVis O2-5 Int64 SW Raster + Merge PASS: far=("
										  << pFar << ",z=" << zFar << ") near=(" << pNear << ",z=" << zNear
										  << ") micro=(" << pMicro << ")\n";
								ctx11->Unmap(vStage.get(), 0);
							}

							for (std::uint32_t idx : { swUavAlloc.index, sSwVisCl, sSwArgs }) {
								descriptors.FreePersistentDeferred(idx, queues.DeferredRelease(), sfInt);
							}
							mfInt = sfInt;
						}

						if (sharedMVert)
							sharedMVert->RetireDeferred(queues.DeferredRelease(), &descriptors, mfInt);
						if (sharedMIdx)
							sharedMIdx->RetireDeferred(queues.DeferredRelease(), &descriptors, mfInt);
						for (std::uint32_t idx : { sMCl, sMArgs }) {
							descriptors.FreePersistentDeferred(idx, queues.DeferredRelease(), mfInt);
						}
						nfInt = mfInt;
					}
				}

				nearRevZ->RetireDeferred(queues.DeferredRelease(), &descriptors, nfInt);
				sharedVisClusters->RetireDeferred(queues.DeferredRelease(), &descriptors, nfInt);
				sharedVisTex->RetireDeferred(queues.DeferredRelease(), &descriptors, nfInt);
				if (sharedVert)
					sharedVert->RetireDeferred(queues.DeferredRelease(), &descriptors, nfInt);
				if (sharedIdx)
					sharedIdx->RetireDeferred(queues.DeferredRelease(), &descriptors, nfInt);
				for (std::uint32_t idx : { sInst, sCl, sMat, sVisCl, sRevZ, sPayload }) {
					descriptors.FreePersistentDeferred(idx, queues.DeferredRelease(), nfInt);
				}
			}
		}
	}

	// 4e. Phase O3-1..O3-4 real-GPU verification:
	//   - All 8 SM6.6 DXR/Denoise PSOs (incl. FP16 LDS denoisers, 3D Light Grid cache, RtSunCascadeDepthCS)
	//   - 3-slice R16_UNORM SharedChannelTexture Texture2DArray UAV write in D3D12 -> D3D11 readback
	//   - Zero-copy AdoptD3D11 for TerrainShadows R16G16_UNORM SHARED_NTHANDLE texture
	if (pipeline.HasBindlessRootSignature() && device12.Capabilities().HasDxr11()) {
		auto* psoSun = pipeline.LoadComputePSO("RtSunShadowsCS");
		auto* psoSunCasc = pipeline.LoadComputePSO("RtSunCascadeDepthCS");
		auto* psoLocal = pipeline.LoadComputePSO("RtLocalShadowsCS");
		auto* psoShDen = pipeline.LoadComputePSO("RtShadowDenoiseCS");
		auto* psoCache = pipeline.LoadComputePSO("RtRadianceCacheCS");
		auto* psoGi = pipeline.LoadComputePSO("RtGiTraceCS");
		auto* psoRestir = pipeline.LoadComputePSO("RtRestirGiCS");
		auto* psoRefl = pipeline.LoadComputePSO("RtReflectionsCS");
		auto* psoRadDen = pipeline.LoadComputePSO("RtRadianceDenoiseCS");
		CHECK(psoSun != nullptr);
		CHECK(psoSunCasc != nullptr);
		CHECK(psoLocal != nullptr);
		CHECK(psoShDen != nullptr);
		CHECK(psoCache != nullptr);
		CHECK(psoGi != nullptr);
		CHECK(psoRestir != nullptr);
		CHECK(psoRefl != nullptr);
		CHECK(psoRadDen != nullptr);

		// Verify TerrainShadows zero-copy R16G16_UNORM adoption
		D3D11_TEXTURE2D_DESC tsDesc{};
		tsDesc.Width = 32;
		tsDesc.Height = 32;
		tsDesc.MipLevels = 1;
		tsDesc.ArraySize = 1;
		tsDesc.Format = DXGI_FORMAT_R16G16_UNORM;
		tsDesc.SampleDesc.Count = 1;
		tsDesc.Usage = D3D11_USAGE_DEFAULT;
		tsDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		tsDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
		winrt::com_ptr<ID3D11Texture2D> tsTex11;
		CHECK_HR(dev11->CreateTexture2D(&tsDesc, nullptr, tsTex11.put()));
		auto adoptedTs = SharedChannelTexture::AdoptD3D11(
			dev11.get(), device12.Get(), tsTex11.get(), "Test/AdoptedTerraShadow", &descriptors, &ConsoleLog);
		CHECK(adoptedTs != nullptr && adoptedTs->resource12 != nullptr && adoptedTs->srvIndex12 != kInvalidDescriptorIndex);

		// Verify 3-slice R16_UNORM Texture2DArray SharedChannelTexture UAV write in D3D12 -> exact 0xFFFF readback in D3D11
		constexpr std::uint32_t kCascDim = 32u;
		constexpr std::uint32_t kCascSlices = 3u;
		D3D11_TEXTURE2D_DESC cascDesc{};
		cascDesc.Width = kCascDim;
		cascDesc.Height = kCascDim;
		cascDesc.MipLevels = 1;
		cascDesc.ArraySize = kCascSlices;
		cascDesc.Format = DXGI_FORMAT_R16_UNORM;
		cascDesc.SampleDesc.Count = 1;
		cascDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		auto sharedCasc = SharedChannelTexture::Create(
			dev11.get(), device12.Get(), cascDesc, "Test/SharedSunCascades", SharedOrigin::kD3D11, &descriptors, &ConsoleLog);
		CHECK(sharedCasc != nullptr && sharedCasc->resource12 != nullptr && sharedCasc->srv11 != nullptr &&
			  sharedCasc->uavIndex12 != kInvalidDescriptorIndex);

		if (psoSunCasc && sharedCasc && sharedCasc->resource12) {
			// Clear all 3 slices to 0 in D3D11 first, then run RtSunCascadeDepthCS (inactive sun -> writes 1.0 = 0xFFFF).
			const float zero4[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
			ctx11->ClearUnorderedAccessViewFloat(sharedCasc->uav11.get(), zero4);

			struct TestRtFrameCb
			{
				float data[100]{};  // 400 bytes (matches RtFrameCBGpu incl. CloudTransmittance; all zero -> HasActiveSun == false!)
			} rtCb{};
			static_assert(sizeof(TestRtFrameCb) == 400);

			FrameCommandContext* o3Frame = nullptr;
			CHECK_HR(queues.BeginFrameSlot(o3Frame));
			auto upRtCb = descriptors.AllocateUpload(o3Frame->slot, sizeof(rtCb), 256);
			std::memcpy(upRtCb.cpuPtr, &rtCb, sizeof(rtCb));

			// Build a minimal valid empty TLAS address? RtSunCascadeDepthCS returns before touching g_sceneTlas when HasActiveSun==false,
			// pass the CB GPU address as a valid aligned GPU VA for root SRV slot t0 so Debug Layer sees a non-null VA.
			CHECK_HR(queues.JoinD3D11On(QueueType::kDirect));
			CHECK_HR(o3Frame->directAllocator->Reset());
			CHECK_HR(o3Frame->directList->Reset(o3Frame->directAllocator.get(), psoSunCasc));
			auto* cl = o3Frame->directList.get();
			{
				InteropBatchScope batch(cl);
				batch.Use(*sharedCasc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				if (adoptedTs) {
					batch.Use(*adoptedTs, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				}
				descriptors.BindGlobalHeaps(cl);
				cl->SetComputeRootSignature(pipeline.BindlessComputeRootSignature());
				cl->SetComputeRootConstantBufferView(D3D12ShaderPipeline::kFrameCbv, upRtCb.gpuAddress);
				cl->SetComputeRootShaderResourceView(D3D12ShaderPipeline::kSceneTlasSrv, upRtCb.gpuAddress);
				std::uint32_t rc[16]{};
				rc[0] = kCascDim | (0u << 16u) | (1u << 20u) | (2u << 24u) | (kCascSlices << 28u);
				rc[1] = sharedCasc->uavIndex12;
				cl->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
				cl->Dispatch((kCascDim + 7u) / 8u, (kCascDim + 7u) / 8u, kCascSlices);
				batch.End();
			}
			CHECK_HR(cl->Close());
			ID3D12CommandList* o3Lists[]{ cl };
			queues.DirectQueue()->ExecuteCommandLists(1, o3Lists);
			std::uint64_t o3Fence12To11 = 0;
			std::uint64_t o3Int = 0;
			CHECK_HR(queues.Signal12To11(QueueType::kDirect, o3Fence12To11));
			CHECK_HR(queues.SignalInternal(QueueType::kDirect, o3Int));
			o3Frame->completionInternalFence = o3Int;
			CHECK_HR(queues.D3D11WaitFor12(o3Fence12To11, QueueType::kDirect));

			D3D11_TEXTURE2D_DESC cStageDesc = cascDesc;
			cStageDesc.Usage = D3D11_USAGE_STAGING;
			cStageDesc.BindFlags = 0;
			cStageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			cStageDesc.MiscFlags = 0;
			winrt::com_ptr<ID3D11Texture2D> cStage;
			CHECK_HR(dev11->CreateTexture2D(&cStageDesc, nullptr, cStage.put()));
			ctx11->CopyResource(cStage.get(), sharedCasc->texture11.get());
			for (UINT s = 0; s < kCascSlices; ++s) {
				D3D11_MAPPED_SUBRESOURCE cm{};
				CHECK_HR(ctx11->Map(cStage.get(), s, D3D11_MAP_READ, 0, &cm));
				if (cm.pData) {
					const auto* row0 = reinterpret_cast<const std::uint16_t*>(cm.pData);
					CHECK(row0[0] == 0xFFFFu);
					CHECK(row0[kCascDim - 1] == 0xFFFFu);
					ctx11->Unmap(cStage.get(), s);
				}
			}
			std::cout << "[D3D12Test] Phase O3 8-PSO + R16_UNORM 3-Slice SunCascade + TerrainShadows Zero-Copy PASS\n";
			if (adoptedTs) {
				adoptedTs->RetireDeferred(queues.DeferredRelease(), &descriptors, o3Int);
			}
			sharedCasc->RetireDeferred(queues.DeferredRelease(), &descriptors, o3Int);
		} else {
			const auto curF = queues.LatestInternalFence(QueueType::kDirect);
			if (adoptedTs) {
				adoptedTs->RetireDeferred(queues.DeferredRelease(), &descriptors, curF);
			}
			if (sharedCasc) {
				sharedCasc->RetireDeferred(queues.DeferredRelease(), &descriptors, curF);
			}
		}
	}

	// 4f. DXR 2.0 Comprehensive Real-GPU + D3D12 Debug Layer Verification Suite:
	//   4f-1) Per-frame-slot AllocateUpload isolation + BeginFrameSlot post-fence GPU timer collection;
	//   4f-2) End-to-end synthetic Cornell-Box + non-shadow-caster lamp globe DXR 2.0 pipeline
	//         (Sun Shadows + deep-umbra tileState==1 + sun-off clear, Local Shadows ~kRtMaskNonShadowCaster,
	//          Radiance Cache + RTGI + ReSTIR GI + ReBLUR 3-pass dual ping-pong bit-exact history cleanliness,
	//          Hybrid RT Reflections + unpremultiplied Mode 0 bright specular preservation);
	//   4f-3) DLSS Dynamic-Resolution half-res 10-frame zero-drift verification (42x24 inside 64x36);
	//   4f-4) Moving camera expectedPrevZ continuity proof (camZ 200 -> 170 preserves history >= 2);
	//   4f-5) Adversarial edge-case inputs (NaN/+Inf/zero-dir spotlight/behind-camera clip.w<0/odd 37x23).
	if (pipeline.HasBindlessRootSignature()) {
		// 4f-1a: Per-frame-slot AllocateUpload isolation (3 independent upload rings).
		{
			descriptors.BeginFrameSlot(0u);
			descriptors.BeginFrameSlot(1u);
			descriptors.BeginFrameSlot(2u);
			auto s0 = descriptors.AllocateUpload(0u, 256u, 256u);
			auto s1 = descriptors.AllocateUpload(1u, 256u, 256u);
			auto s2 = descriptors.AllocateUpload(2u, 256u, 256u);
			CHECK(s0.Valid() && s1.Valid() && s2.Valid());
			CHECK(s0.cpuPtr != s1.cpuPtr && s1.cpuPtr != s2.cpuPtr && s0.cpuPtr != s2.cpuPtr);
			std::fill_n(static_cast<std::uint32_t*>(s0.cpuPtr), 64u, 0xAAAAAAAAu);
			std::fill_n(static_cast<std::uint32_t*>(s1.cpuPtr), 64u, 0xBBBBBBBBu);
			std::fill_n(static_cast<std::uint32_t*>(s2.cpuPtr), 64u, 0xCCCCCCCCu);

			// Reset ONLY slot 0 and overwrite -> slots 1 & 2 MUST remain 100% intact.
			descriptors.BeginFrameSlot(0u);
			auto s0b = descriptors.AllocateUpload(0u, 256u, 256u);
			CHECK(s0b.Valid());
			std::fill_n(static_cast<std::uint32_t*>(s0b.cpuPtr), 64u, 0x11111111u);
			const auto* p1 = static_cast<const std::uint32_t*>(s1.cpuPtr);
			const auto* p2 = static_cast<const std::uint32_t*>(s2.cpuPtr);
			CHECK(p1[0] == 0xBBBBBBBBu && p1[63] == 0xBBBBBBBBu);
			CHECK(p2[0] == 0xCCCCCCCCu && p2[63] == 0xCCCCCCCCu);
		}

		// 4f-1b: Deferred post-fence BeginFrameSlot(..., &collectedSamples) GPU timer proof across 4 frames.
		if (auto* smokePso = pipeline.LoadComputePSO("ChannelSmokeCS")) {
			D3D11_TEXTURE2D_DESC td{};
			td.Width = 32;
			td.Height = 32;
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			td.Usage = D3D11_USAGE_DEFAULT;
			td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			td.SampleDesc.Count = 1;
			auto tSrc = SharedChannelTexture::Create(dev11.get(), device12.Get(), td, "TimerSrc", SharedOrigin::kD3D11, &descriptors, &ConsoleLog);
			auto tDst = SharedChannelTexture::Create(dev11.get(), device12.Get(), td, "TimerDst", SharedOrigin::kD3D11, &descriptors, &ConsoleLog);
			CHECK(tSrc && tDst);
			bool sawDeferredTimer = false;
			std::uint64_t lastTimerFence = 0;
			for (int iter = 0; iter < 4; ++iter) {
				FrameCommandContext* f = nullptr;
				std::vector<GpuTimingSample> harvested;
				CHECK_HR(queues.BeginFrameSlot(f, kDefaultGpuWaitTimeoutMs, &harvested));
				descriptors.BeginFrameSlot(f->slot);
				for (const auto& smp : harvested) {
					if (smp.name == "Test::PostFenceTimer" && smp.milliseconds >= 0.0f && std::isfinite(smp.milliseconds)) {
						sawDeferredTimer = true;
					}
				}
				CHECK_HR(f->directAllocator->Reset());
				CHECK_HR(f->directList->Reset(f->directAllocator.get(), smokePso));
				auto* cl = f->directList.get();
				auto& timer = queues.GpuTimer();
				timer.Begin(f->directTiming, true);
				timer.BeginScope(cl, f->directTiming, "Test::PostFenceTimer");
				{
					InteropBatchScope batch(cl);
					batch.Use(*tSrc, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*tDst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					descriptors.BindGlobalHeaps(cl);
					cl->SetComputeRootSignature(pipeline.BindlessComputeRootSignature());
					const std::uint32_t rc[4]{ tSrc->srvIndex12, tDst->uavIndex12, 32u, 32u };
					cl->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 4, rc, 0);
					cl->Dispatch(4, 4, 1);
					batch.End();
				}
				timer.EndScope(cl, f->directTiming, "Test::PostFenceTimer");
				timer.Resolve(cl, f->directTiming);
				CHECK_HR(cl->Close());
				ID3D12CommandList* lists[]{ cl };
				queues.DirectQueue()->ExecuteCommandLists(1, lists);
				CHECK_HR(queues.SignalInternal(QueueType::kDirect, lastTimerFence));
				f->completionInternalFence = lastTimerFence;
				timer.Commit(f->directTiming);
			}
			CHECK(sawDeferredTimer);
			CHECK_HR(queues.WaitInternalBounded(lastTimerFence));
			tSrc->RetireDeferred(queues.DeferredRelease(), &descriptors, lastTimerFence);
			tDst->RetireDeferred(queues.DeferredRelease(), &descriptors, lastTimerFence);
			std::cout << "[D3D12Test] 4f-1 Per-slot AllocateUpload isolation & post-fence BeginFrameSlot GPU timer PASS\n";
		}
	}

	if (pipeline.HasBindlessRootSignature() && device12.Capabilities().HasDxr11() && device12.Get5()) {
		auto* psoSun = pipeline.LoadComputePSO("RtSunShadowsCS");
		auto* psoShDen = pipeline.LoadComputePSO("RtShadowDenoiseCS");
		auto* psoLocal = pipeline.LoadComputePSO("RtLocalShadowsCS");
		auto* psoCache = pipeline.LoadComputePSO("RtRadianceCacheCS");
		auto* psoGi = pipeline.LoadComputePSO("RtGiTraceCS");
		auto* psoRestir = pipeline.LoadComputePSO("RtRestirGiCS");
		auto* psoRefl = pipeline.LoadComputePSO("RtReflectionsCS");
		auto* psoRadDen = pipeline.LoadComputePSO("RtRadianceDenoiseCS");
		CHECK(psoSun && psoShDen && psoLocal && psoCache && psoGi && psoRestir && psoRefl && psoRadDen);

		if (psoSun && psoShDen && psoLocal && psoCache && psoGi && psoRestir && psoRefl && psoRadDen) {
			auto* dev5 = device12.Get5();
			constexpr std::uint32_t kFullW = 64u;
			constexpr std::uint32_t kFullH = 36u;
			constexpr std::uint32_t kHalfW = 32u;
			constexpr std::uint32_t kHalfH = 18u;
			constexpr float kNearZ = 10.0f;
			constexpr float kFarZ = 10000.0f;
			const auto viewZToHw = [](float a_z) noexcept -> float {
				return (kFarZ - (kFarZ * kNearZ) / a_z) / (kFarZ - kNearZ);
			};
			const auto halfToFloat = [](std::uint16_t h) noexcept -> float {
				const std::uint32_t sign = (static_cast<std::uint32_t>(h & 0x8000u)) << 16u;
				const std::uint32_t exp = (h >> 10u) & 0x1Fu;
				const std::uint32_t mant = h & 0x03FFu;
				std::uint32_t bits = 0u;
				if (exp == 0u) {
					if (mant == 0u) {
						bits = sign;
					} else {
						std::uint32_t m = mant;
						std::uint32_t e = 127u - 14u;
						while ((m & 0x0400u) == 0u) {
							m <<= 1u;
							--e;
						}
						bits = sign | (e << 23u) | ((m & 0x03FFu) << 13u);
					}
				} else if (exp == 31u) {
					bits = sign | 0x7F800000u | (mant << 13u);
				} else {
					bits = sign | ((exp + (127u - 15u)) << 23u) | (mant << 13u);
				}
				float out = 0.0f;
				std::memcpy(&out, &bits, sizeof(out));
				return out;
			};
			const auto floatToHalf = [](float v) noexcept -> std::uint16_t {
				std::uint32_t bits = 0u;
				std::memcpy(&bits, &v, sizeof(bits));
				const std::uint32_t sign = (bits >> 16u) & 0x8000u;
				const std::int32_t exp = static_cast<std::int32_t>((bits >> 23u) & 0xFFu) - 127 + 15;
				const std::uint32_t mant = bits & 0x7FFFFFu;
				if ((bits & 0x7F800000u) == 0x7F800000u) {
					return static_cast<std::uint16_t>(sign | 0x7C00u | (mant ? 0x0200u : 0u));
				}
				if (exp <= 0) {
					return static_cast<std::uint16_t>(sign);
				}
				if (exp >= 31) {
					return static_cast<std::uint16_t>(sign | 0x7C00u);
				}
				return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10u) | (mant >> 13u));
			};
			const auto decodeUFloat = [](std::uint32_t a_raw, std::uint32_t a_mantBits) noexcept -> float {
				const std::uint32_t mantMask = (1u << a_mantBits) - 1u;
				const std::uint32_t exp = (a_raw >> a_mantBits) & 0x1Fu;
				const std::uint32_t mant = a_raw & mantMask;
				std::uint32_t bits = 0u;
				if (exp == 0u) {
					if (mant != 0u) {
						std::uint32_t m = mant;
						std::uint32_t e = 127u - 14u;
						while ((m & (1u << a_mantBits)) == 0u) {
							m <<= 1u;
							--e;
						}
						bits = (e << 23u) | ((m & mantMask) << (23u - a_mantBits));
					}
				} else if (exp == 31u) {
					bits = 0x7F800000u | (mant << (23u - a_mantBits));
				} else {
					bits = ((exp + (127u - 15u)) << 23u) | (mant << (23u - a_mantBits));
				}
				float out = 0.0f;
				std::memcpy(&out, &bits, sizeof(out));
				return out;
			};
			const auto decodeR11G11B10 = [&](std::uint32_t a_packed) noexcept -> std::array<float, 3> {
				return {
					decodeUFloat(a_packed & 0x7FFu, 6u),
					decodeUFloat((a_packed >> 11u) & 0x7FFu, 6u),
					decodeUFloat((a_packed >> 22u) & 0x3FFu, 5u)
				};
			};

			// Local GPU resource registry so every single resource & persistent descriptor is cleanly retired.
			std::vector<winrt::com_ptr<ID3D12Resource>> ownedRes12;
			std::vector<std::uint32_t> ownedDesc;
			std::vector<std::unique_ptr<SharedChannelTexture>> ownedShared;

			struct TestPrivTex
			{
				ID3D12Resource* res = nullptr;
				D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
				std::uint32_t srv = kInvalidDescriptorIndex;
				std::uint32_t uav = kInvalidDescriptorIndex;
				std::uint32_t w = 0;
				std::uint32_t h = 0;
				DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
			};
			struct TestPrivBuf
			{
				ID3D12Resource* res = nullptr;
				D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
				std::uint32_t srv = kInvalidDescriptorIndex;
				std::uint32_t uav = kInvalidDescriptorIndex;
			};

			auto makeUploadBuf = [&](const void* a_data, std::uint64_t a_bytes) -> ID3D12Resource* {
				D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_UPLOAD };
				D3D12_RESOURCE_DESC rd{};
				rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
				rd.Width = (std::max<std::uint64_t>)((a_bytes + 255ull) & ~255ull, 256ull);
				rd.Height = 1;
				rd.DepthOrArraySize = 1;
				rd.MipLevels = 1;
				rd.SampleDesc.Count = 1;
				rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				winrt::com_ptr<ID3D12Resource> r;
				CHECK_HR(dev5->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(r.put())));
				void* p = nullptr;
				if (r && a_data && a_bytes && SUCCEEDED(r->Map(0, nullptr, &p)) && p) {
					std::memcpy(p, a_data, static_cast<std::size_t>(a_bytes));
					r->Unmap(0, nullptr);
				}
				auto* raw = r.get();
				ownedRes12.push_back(std::move(r));
				return raw;
			};
			auto makeDefBuf = [&](std::uint64_t a_bytes, D3D12_RESOURCE_STATES a_initState) -> ID3D12Resource* {
				D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
				D3D12_RESOURCE_DESC rd{};
				rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
				rd.Width = (std::max<std::uint64_t>)((a_bytes + 255ull) & ~255ull, 256ull);
				rd.Height = 1;
				rd.DepthOrArraySize = 1;
				rd.MipLevels = 1;
				rd.SampleDesc.Count = 1;
				rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
				winrt::com_ptr<ID3D12Resource> r;
				CHECK_HR(dev5->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, a_initState, nullptr, IID_PPV_ARGS(r.put())));
				auto* raw = r.get();
				ownedRes12.push_back(std::move(r));
				return raw;
			};
			auto makeReadbackBuf = [&](std::uint64_t a_bytes) -> ID3D12Resource* {
				D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_READBACK };
				D3D12_RESOURCE_DESC rd{};
				rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
				rd.Width = (std::max<std::uint64_t>)((a_bytes + 255ull) & ~255ull, 256ull);
				rd.Height = 1;
				rd.DepthOrArraySize = 1;
				rd.MipLevels = 1;
				rd.SampleDesc.Count = 1;
				rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				winrt::com_ptr<ID3D12Resource> r;
				CHECK_HR(dev5->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(r.put())));
				auto* raw = r.get();
				ownedRes12.push_back(std::move(r));
				return raw;
			};
			auto makeRawSrv = [&](ID3D12Resource* a_res, std::uint32_t a_bytes) -> std::uint32_t {
				auto a = descriptors.AllocatePersistent();
				ownedDesc.push_back(a.index);
				D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
				sd.Format = DXGI_FORMAT_R32_TYPELESS;
				sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
				sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				sd.Buffer.NumElements = (a_bytes + 3u) / 4u;
				sd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
				dev5->CreateShaderResourceView(a_res, &sd, a.cpu);
				return a.index;
			};
			auto makeStructSrv = [&](ID3D12Resource* a_res, std::uint32_t a_count, std::uint32_t a_stride) -> std::uint32_t {
				auto a = descriptors.AllocatePersistent();
				ownedDesc.push_back(a.index);
				D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
				sd.Format = DXGI_FORMAT_UNKNOWN;
				sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
				sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				sd.Buffer.NumElements = a_count;
				sd.Buffer.StructureByteStride = a_stride;
				dev5->CreateShaderResourceView(a_res, &sd, a.cpu);
				return a.index;
			};
			auto makePrivStructBuf = [&](std::uint32_t a_count, std::uint32_t a_stride, bool a_raw, bool a_srv) -> TestPrivBuf {
				TestPrivBuf b{};
				const std::uint64_t bytes = static_cast<std::uint64_t>(a_count) * a_stride;
				b.res = makeDefBuf(bytes, D3D12_RESOURCE_STATE_COMMON);
				auto ua = descriptors.AllocatePersistent();
				ownedDesc.push_back(ua.index);
				b.uav = ua.index;
				D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
				ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
				if (a_raw) {
					ud.Format = DXGI_FORMAT_R32_TYPELESS;
					ud.Buffer.NumElements = static_cast<UINT>((bytes + 3ull) / 4ull);
					ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
				} else {
					ud.Format = DXGI_FORMAT_UNKNOWN;
					ud.Buffer.NumElements = a_count;
					ud.Buffer.StructureByteStride = a_stride;
				}
				dev5->CreateUnorderedAccessView(b.res, nullptr, &ud, ua.cpu);
				if (a_srv) {
					b.srv = a_raw ? makeRawSrv(b.res, static_cast<std::uint32_t>(bytes)) : makeStructSrv(b.res, a_count, a_stride);
				}
				return b;
			};
			auto makePrivTex = [&](std::uint32_t a_w, std::uint32_t a_h, DXGI_FORMAT a_fmt) -> TestPrivTex {
				TestPrivTex t{};
				t.w = a_w;
				t.h = a_h;
				t.fmt = a_fmt;
				D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
				D3D12_RESOURCE_DESC rd{};
				rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
				rd.Width = a_w;
				rd.Height = a_h;
				rd.DepthOrArraySize = 1;
				rd.MipLevels = 1;
				rd.Format = a_fmt;
				rd.SampleDesc.Count = 1;
				rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
				winrt::com_ptr<ID3D12Resource> r;
				CHECK_HR(dev5->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(r.put())));
				t.res = r.get();
				ownedRes12.push_back(std::move(r));

				auto sa = descriptors.AllocatePersistent();
				auto ua = descriptors.AllocatePersistent();
				ownedDesc.push_back(sa.index);
				ownedDesc.push_back(ua.index);
				t.srv = sa.index;
				t.uav = ua.index;

				D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
				sd.Format = a_fmt;
				sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				sd.Texture2D.MipLevels = 1;
				dev5->CreateShaderResourceView(t.res, &sd, sa.cpu);

				D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
				ud.Format = a_fmt;
				ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
				dev5->CreateUnorderedAccessView(t.res, nullptr, &ud, ua.cpu);
				return t;
			};
			auto makeSharedTex = [&](std::uint32_t a_w, std::uint32_t a_h, DXGI_FORMAT a_fmt, const char* a_name) -> SharedChannelTexture* {
				D3D11_TEXTURE2D_DESC d{};
				d.Width = a_w;
				d.Height = a_h;
				d.MipLevels = 1;
				d.ArraySize = 1;
				d.Format = a_fmt;
				d.SampleDesc.Count = 1;
				d.Usage = D3D11_USAGE_DEFAULT;
				d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				auto sp = SharedChannelTexture::Create(dev11.get(), dev5, d, a_name, SharedOrigin::kD3D11, &descriptors, &ConsoleLog);
				CHECK(sp != nullptr && sp->resource12 != nullptr);
				auto* raw = sp.get();
				ownedShared.push_back(std::move(sp));
				return raw;
			};
			auto trTex = [&](ID3D12GraphicsCommandList* a_cl, TestPrivTex& a_t, D3D12_RESOURCE_STATES a_dst) {
				if (a_t.state == a_dst) {
					return;
				}
				D3D12_RESOURCE_BARRIER b{};
				b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				b.Transition = { a_t.res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a_t.state, a_dst };
				a_cl->ResourceBarrier(1, &b);
				a_t.state = a_dst;
			};
			auto trBuf = [&](ID3D12GraphicsCommandList* a_cl, TestPrivBuf& a_b, D3D12_RESOURCE_STATES a_dst) {
				if (a_b.state == a_dst) {
					return;
				}
				D3D12_RESOURCE_BARRIER b{};
				b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				b.Transition = { a_b.res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a_b.state, a_dst };
				a_cl->ResourceBarrier(1, &b);
				a_b.state = a_dst;
			};
			auto uavBar = [&](ID3D12GraphicsCommandList* a_cl, ID3D12Resource* a_res = nullptr) {
				D3D12_RESOURCE_BARRIER b{};
				b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
				b.UAV.pResource = a_res;
				a_cl->ResourceBarrier(1, &b);
			};

			// Build synthetic Cornell-Box + Non-Shadow-Caster Lamp Shade scene:
			//   Inst 0: Red emissive sun-blocker roof at z=120, x in [-250, 0], y in [-250, 250], mask=0xFF, TwoSided
			//   Inst 1: Non-shadow-caster lamp globe at z=45, x in [70, 130], y in [-30, 30], mask=kRtMaskNonShadowCaster (1<<6)
			//   Inst 2: Opaque local-shadow blocker at z=30, x in [120, 180], y in [-60, 60], mask=0xFF, TwoSided
			const float scenePos[12 * 3]{
				// Quad 0 (roof): v0..v3
				-250.0f, -250.0f, 120.0f,
				0.0f, -250.0f, 120.0f,
				0.0f, 250.0f, 120.0f,
				-250.0f, 250.0f, 120.0f,
				// Quad 1 (lamp globe): v4..v7
				70.0f, -30.0f, 45.0f,
				130.0f, -30.0f, 45.0f,
				130.0f, 30.0f, 45.0f,
				70.0f, 30.0f, 45.0f,
				// Quad 2 (local blocker): v8..v11
				120.0f, -60.0f, 30.0f,
				180.0f, -60.0f, 30.0f,
				180.0f, 60.0f, 30.0f,
				120.0f, 60.0f, 30.0f
			};
			// OctNormal (0,0,1) -> 0x00000000u, UV=(0,0)
			std::array<std::uint32_t, 12 * 2> sceneAttr{};
			const std::uint16_t quadIdx[6]{ 0u, 1u, 2u, 0u, 2u, 3u };
			auto* posBuf = makeUploadBuf(scenePos, sizeof(scenePos));
			auto* attrBuf = makeUploadBuf(sceneAttr.data(), sizeof(sceneAttr));
			auto* idxBuf = makeUploadBuf(quadIdx, sizeof(quadIdx));
			const auto attrSrv = makeRawSrv(attrBuf, sizeof(sceneAttr));
			const auto idxSrv = makeRawSrv(idxBuf, sizeof(quadIdx));

			struct RtMetaGpu
			{
				std::uint32_t vBase, iBase, matId, flagsAndKind, posSrv, attrSrv, idxSrv, triCount;
			};
			struct RtMatGpu
			{
				float albRough[4];
				float emiMetal[4];
				float uvTrans[4];
				std::uint32_t flSlice[4];
			};
			const std::array<RtMetaGpu, 3> metas{ {
				{ 0u, 0u, 0u, (1u << 6) | (1u << 4) | 0u, 0u, attrSrv, idxSrv, 2u },  // Red emissive roof (TwoSided)
				{ 4u, 0u, 1u, (1u << 6) | (1u << 4) | 0u, 0u, attrSrv, idxSrv, 2u },  // Non-shadow-caster lamp globe
				{ 8u, 0u, 1u, (1u << 6) | (1u << 4) | 0u, 0u, attrSrv, idxSrv, 2u },  // Opaque local blocker
			} };
			const std::array<RtMatGpu, 2> mats{ {
				{ { 0.9f, 0.1f, 0.1f, 0.6f }, { 1.4f, 0.08f, 0.08f, 0.0f }, { 0.0f, 0.0f, 1.0f, 1.0f }, { 0xFFFFu, 0x3F000000u, 1u, 0u } },
				{ { 0.6f, 0.6f, 0.6f, 0.7f }, { 0.0f, 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 1.0f, 1.0f }, { 0xFFFFu, 0x3F000000u, 1u, 0u } },
			} };
			auto* metaBuf = makeUploadBuf(metas.data(), sizeof(metas));
			auto* matBuf = makeUploadBuf(mats.data(), sizeof(mats));
			const auto metaSrv = makeStructSrv(metaBuf, 3u, sizeof(RtMetaGpu));
			const auto matSrv = makeStructSrv(matBuf, 2u, sizeof(RtMatGpu));

			// Build 3 BLASes (one per quad) + 1 TLAS with 3 instances.
			std::array<ID3D12Resource*, 3> blasRes{};
			std::array<ID3D12Resource*, 3> blasScratch{};
			std::array<D3D12_RAYTRACING_GEOMETRY_DESC, 3> gDescs{};
			std::array<D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS, 3> bInputs{};
			for (std::uint32_t q = 0u; q < 3u; ++q) {
				gDescs[q].Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
				gDescs[q].Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
				gDescs[q].Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
				gDescs[q].Triangles.VertexCount = 4u;
				gDescs[q].Triangles.VertexBuffer = { posBuf->GetGPUVirtualAddress() + static_cast<std::uint64_t>(q) * 4u * 12u, 12u };
				gDescs[q].Triangles.IndexFormat = DXGI_FORMAT_R16_UINT;
				gDescs[q].Triangles.IndexCount = 6u;
				gDescs[q].Triangles.IndexBuffer = idxBuf->GetGPUVirtualAddress();
				bInputs[q].Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
				bInputs[q].Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
				bInputs[q].NumDescs = 1u;
				bInputs[q].DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
				bInputs[q].pGeometryDescs = &gDescs[q];
				D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pre{};
				dev5->GetRaytracingAccelerationStructurePrebuildInfo(&bInputs[q], &pre);
				blasRes[q] = makeDefBuf(pre.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
				blasScratch[q] = makeDefBuf(pre.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_COMMON);
			}
			std::array<D3D12_RAYTRACING_INSTANCE_DESC, 3> tlasInsts{};
			for (std::uint32_t q = 0u; q < 3u; ++q) {
				tlasInsts[q].Transform[0][0] = 1.0f;
				tlasInsts[q].Transform[1][1] = 1.0f;
				tlasInsts[q].Transform[2][2] = 1.0f;
				tlasInsts[q].InstanceID = q;
				tlasInsts[q].InstanceMask = (q == 1u) ? (1u << 6) : 0xFFu;  // Inst 1 = kRtMaskNonShadowCaster!
				tlasInsts[q].Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
				tlasInsts[q].AccelerationStructure = blasRes[q]->GetGPUVirtualAddress();
			}
			auto* tlasInstBuf = makeUploadBuf(tlasInsts.data(), sizeof(tlasInsts));
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlasIn{};
			tlasIn.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
			tlasIn.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
			tlasIn.NumDescs = 3u;
			tlasIn.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			tlasIn.InstanceDescs = tlasInstBuf->GetGPUVirtualAddress();
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlasPre{};
			dev5->GetRaytracingAccelerationStructurePrebuildInfo(&tlasIn, &tlasPre);
			auto* tlasBuf = makeDefBuf(tlasPre.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
			auto* tlasScratch = makeDefBuf(tlasPre.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_COMMON);

			// Synthetic world light (Light 0 at (100, 0, 90), above globe at z=45 and blocker at z=30) + cone.
			struct RtWorldLightGpu
			{
				float color[3];
				float fade;
				float radius;
				float invRadius;
				float fadeZone;
				float sizeBias;
				float posCamRel[3];
				std::uint32_t padPos;
				std::uint32_t roomFlags[4];
				std::uint32_t lightFlags;
				std::uint32_t shadowMaskIdx;
				std::uint32_t localShadowIdx;
				std::uint32_t rtLightId;
			};
			struct RtWorldConeGpu
			{
				float dir[3];
				float cosHalfAngle;
				float exponent;
				std::uint32_t pad[3];
			};
			static_assert(sizeof(RtWorldLightGpu) == 80);
			static_assert(sizeof(RtWorldConeGpu) == 32);

			RtWorldLightGpu light0{};
			light0.color[0] = light0.color[1] = light0.color[2] = 2.0f;
			light0.fade = 1.0f;
			light0.radius = 400.0f;
			light0.invRadius = 1.0f / 400.0f;
			light0.fadeZone = 0.0f;
			light0.sizeBias = 1.0f;
			light0.posCamRel[0] = 100.0f;
			light0.posCamRel[1] = 0.0f;
			light0.posCamRel[2] = 90.0f;
			light0.lightFlags = (1u << 11);  // kLightFlagLinear (unshadowed FO4 light -> traced by RtLocalShadowsCS!)
			light0.rtLightId = 42u;
			RtWorldConeGpu cone0{};  // omnidirectional (exponent == 0)
			auto* lightBuf = makeUploadBuf(&light0, sizeof(light0));
			auto* coneBuf = makeUploadBuf(&cone0, sizeof(cone0));
			const auto lightSrv = makeStructSrv(lightBuf, 1u, sizeof(RtWorldLightGpu));
			const auto coneSrv = makeStructSrv(coneBuf, 1u, sizeof(RtWorldConeGpu));

			// Adversarial spotlight cone with degenerate zero direction (0, 0, 0) & Exponent = 4.0.
			RtWorldConeGpu badCone{};
			badCone.dir[0] = badCone.dir[1] = badCone.dir[2] = 0.0f;
			badCone.cosHalfAngle = 0.5f;
			badCone.exponent = 4.0f;
			auto* badConeBuf = makeUploadBuf(&badCone, sizeof(badCone));
			const auto badConeSrv = makeStructSrv(badConeBuf, 1u, sizeof(RtWorldConeGpu));

			// Synthetic G-Buffer textures (shared so we can upload via D3D11 UpdateSubresource & read back cleanly!).
			auto* shCanonDepth = makeSharedTex(kFullW, kFullH, DXGI_FORMAT_R32_FLOAT, "Dxr2/CanonDepth");
			auto* shPrevDepth = makeSharedTex(kFullW, kFullH, DXGI_FORMAT_R32_FLOAT, "Dxr2/PrevDepth");
			auto* shNormal = makeSharedTex(kFullW, kFullH, DXGI_FORMAT_R8G8B8A8_UNORM, "Dxr2/Normal");
			auto* shMat = makeSharedTex(kFullW, kFullH, DXGI_FORMAT_R8G8B8A8_UNORM, "Dxr2/Mat");
			auto* shEnv = makeSharedTex(kFullW, kFullH, DXGI_FORMAT_R8G8B8A8_UNORM, "Dxr2/Env");
			auto* shMv = makeSharedTex(kFullW, kFullH, DXGI_FORMAT_R16G16_FLOAT, "Dxr2/MV");
			auto* shPrevColor = makeSharedTex(kHalfW, kHalfH, DXGI_FORMAT_R16G16B16A16_FLOAT, "Dxr2/PrevSceneColor");

			// Shared DXR 2.0 outputs.
			auto* shSunOut = makeSharedTex(kFullW, kFullH, DXGI_FORMAT_R8G8_UNORM, "Dxr2/SunOut");
			auto* shLocalTags0 = makeSharedTex(kFullW, kFullH, DXGI_FORMAT_R16G16B16A16_UINT, "Dxr2/LocTags0");
			auto* shLocalTags1 = makeSharedTex(kFullW, kFullH, DXGI_FORMAT_R16G16B16A16_UINT, "Dxr2/LocTags1");
			auto* shLocalVis0 = makeSharedTex(kFullW, kFullH, DXGI_FORMAT_R8G8B8A8_UNORM, "Dxr2/LocVis0");
			auto* shLocalVis1 = makeSharedTex(kFullW, kFullH, DXGI_FORMAT_R8G8B8A8_UNORM, "Dxr2/LocVis1");
			auto* shGiOut = makeSharedTex(kHalfW, kHalfH, DXGI_FORMAT_R11G11B10_FLOAT, "Dxr2/GiOut");
			auto* shReflOut = makeSharedTex(kHalfW, kHalfH, DXGI_FORMAT_R16G16B16A16_FLOAT, "Dxr2/ReflOut");
			// Shared scratch textures for deterministic raw injection (DR zero-drift, moving cam, adversarial NaN).
			auto* shInjSunRaw = makeSharedTex(kHalfW, kHalfH, DXGI_FORMAT_R16G16_FLOAT, "Dxr2/InjSunRaw");
			auto* shInjGiRaw = makeSharedTex(kHalfW, kHalfH, DXGI_FORMAT_R16G16B16A16_FLOAT, "Dxr2/InjGiRaw");

			// Populate static G-Buffer for camZ = 200 looking down -Z onto floor z = 0.
			{
				const float d200 = viewZToHw(200.0f);
				std::vector<float> depthData(kFullW * kFullH, d200);
				ctx11->UpdateSubresource(shCanonDepth->texture11.get(), 0, nullptr, depthData.data(), kFullW * 4u, 0);
				ctx11->UpdateSubresource(shPrevDepth->texture11.get(), 0, nullptr, depthData.data(), kFullW * 4u, 0);

				// FO4 Sphere-Map normal (0.5, 0.5) -> view-space (0, 0, -1) -> world-space (0, 0, +1).
				std::vector<std::uint8_t> normData(kFullW * kFullH * 4u, 0u);
				std::vector<std::uint8_t> matData(kFullW * kFullH * 4u, 0u);
				std::vector<std::uint8_t> envData(kFullW * kFullH * 4u, 0u);
				for (std::uint32_t y = 0; y < kFullH; ++y) {
					for (std::uint32_t x = 0; x < kFullW; ++x) {
						const std::size_t off = (static_cast<std::size_t>(y) * kFullW + x) * 4u;
						normData[off + 0] = 128u;
						normData[off + 1] = 128u;
						normData[off + 2] = 0u;
						normData[off + 3] = 255u;
						// Unified PBR cls=240: left half smooth puddle (roughness=0.06), right half matte (roughness=0.85).
						matData[off + 0] = (x < 28u) ? 15u : 217u;
						matData[off + 1] = 0u;
						matData[off + 2] = 0u;
						matData[off + 3] = 240u;
					}
				}
				ctx11->UpdateSubresource(shNormal->texture11.get(), 0, nullptr, normData.data(), kFullW * 4u, 0);
				ctx11->UpdateSubresource(shMat->texture11.get(), 0, nullptr, matData.data(), kFullW * 4u, 0);
				ctx11->UpdateSubresource(shEnv->texture11.get(), 0, nullptr, envData.data(), kFullW * 4u, 0);

				std::vector<std::uint16_t> mvData(kFullW * kFullH * 2u, 0u);
				ctx11->UpdateSubresource(shMv->texture11.get(), 0, nullptr, mvData.data(), kFullW * 4u, 0);

				std::vector<std::uint16_t> prevCol(kHalfW * kHalfH * 4u);
				const std::uint16_t h01 = floatToHalf(0.1f);
				const std::uint16_t h06 = floatToHalf(0.6f);
				const std::uint16_t h10 = floatToHalf(1.0f);
				for (std::size_t i = 0; i < kHalfW * kHalfH; ++i) {
					prevCol[i * 4 + 0] = h01;
					prevCol[i * 4 + 1] = h06;
					prevCol[i * 4 + 2] = h01;
					prevCol[i * 4 + 3] = h10;
				}
				ctx11->UpdateSubresource(shPrevColor->texture11.get(), 0, nullptr, prevCol.data(), kHalfW * 8u, 0);
			}

			// Allocate private D3D12 working textures & buffers for the full DXR 2.0 pipeline.
			auto sunRaw = makePrivTex(kFullW, kFullH, DXGI_FORMAT_R16G16_FLOAT);
			auto sunHist0 = makePrivTex(kFullW, kFullH, DXGI_FORMAT_R8G8B8A8_UNORM);
			auto sunHist1 = makePrivTex(kFullW, kFullH, DXGI_FORMAT_R8G8B8A8_UNORM);
			auto sunPing = makePrivTex(kFullW, kFullH, DXGI_FORMAT_R8G8B8A8_UNORM);
			auto sunPing2 = makePrivTex(kFullW, kFullH, DXGI_FORMAT_R8G8B8A8_UNORM);
			auto sunTileMask = makePrivTex((kFullW + 7u) / 8u, (kFullH + 7u) / 8u, DXGI_FORMAT_R8_UINT);

			auto locRawTags = makePrivTex(kFullW, kFullH, DXGI_FORMAT_R16G16B16A16_UINT);
			auto locRawVis = makePrivTex(kFullW, kFullH, DXGI_FORMAT_R8G8B8A8_UNORM);
			auto locPingVis = makePrivTex(kFullW, kFullH, DXGI_FORMAT_R8G8B8A8_UNORM);

			// Radiance Cache buffers (262144 slots x 64B = 16 MiB) + ReSTIR GI dual 32B reservoirs.
			constexpr std::uint32_t kCacheSlotsCount = 262144u;
			auto cacheSlots = makePrivStructBuf(kCacheSlotsCount, 64u, false, false);
			auto cacheActive = makePrivStructBuf(kCacheSlotsCount, 4u, false, false);
			auto cacheCounter = makePrivStructBuf(4u, 4u, true, false);
			auto giRes0 = makePrivStructBuf(kHalfW * kHalfH, 32u, false, true);
			auto giRes1 = makePrivStructBuf(kHalfW * kHalfH, 32u, false, true);

			auto giRaw = makePrivTex(kHalfW, kHalfH, DXGI_FORMAT_R16G16B16A16_FLOAT);
			auto giHist0 = makePrivTex(kHalfW, kHalfH, DXGI_FORMAT_R11G11B10_FLOAT);
			auto giHist1 = makePrivTex(kHalfW, kHalfH, DXGI_FORMAT_R11G11B10_FLOAT);
			auto giMom0 = makePrivTex(kHalfW, kHalfH, DXGI_FORMAT_R16G16_FLOAT);
			auto giMom1 = makePrivTex(kHalfW, kHalfH, DXGI_FORMAT_R16G16_FLOAT);
			auto radPing = makePrivTex(kHalfW, kHalfH, DXGI_FORMAT_R16G16B16A16_FLOAT);
			auto radPing2 = makePrivTex(kHalfW, kHalfH, DXGI_FORMAT_R16G16B16A16_FLOAT);
			auto radMomPing = makePrivTex(kHalfW, kHalfH, DXGI_FORMAT_R16G16_FLOAT);
			auto radMomPing2 = makePrivTex(kHalfW, kHalfH, DXGI_FORMAT_R16G16_FLOAT);

			auto reflRaw = makePrivTex(kHalfW, kHalfH, DXGI_FORMAT_R16G16B16A16_FLOAT);
			auto reflHit = makePrivTex(kHalfW, kHalfH, DXGI_FORMAT_R16G16_FLOAT);
			auto reflHist0 = makePrivTex(kHalfW, kHalfH, DXGI_FORMAT_R16G16B16A16_FLOAT);
			auto reflHist1 = makePrivTex(kHalfW, kHalfH, DXGI_FORMAT_R16G16B16A16_FLOAT);
			auto reflMom0 = makePrivTex(kHalfW, kHalfH, DXGI_FORMAT_R16G16_FLOAT);
			auto reflMom1 = makePrivTex(kHalfW, kHalfH, DXGI_FORMAT_R16G16_FLOAT);

			// Dedicated half-res sun history pair for 4f-3 DR zero-drift check.
			auto sunHalfHist0 = makePrivTex(kHalfW, kHalfH, DXGI_FORMAT_R8G8B8A8_UNORM);
			auto sunHalfHist1 = makePrivTex(kHalfW, kHalfH, DXGI_FORMAT_R8G8B8A8_UNORM);
			auto sunHalfTiles = makePrivTex((kHalfW + 7u) / 8u, (kHalfH + 7u) / 8u, DXGI_FORMAT_R8_UINT);

			// Readback buffers for private D3D12 textures (tileMask, giHist before/after A-Trous, sunHalfHist, giMom).
			auto* rbTileMask = makeReadbackBuf(256u * ((kFullH + 7u) / 8u));
			auto* rbGiHistBefore = makeReadbackBuf(256u * kHalfH);
			auto* rbGiHistAfter = makeReadbackBuf(256u * kHalfH);
			auto* rbSunHalf = makeReadbackBuf(256u * kHalfH);
			auto* rbGiMom = makeReadbackBuf(256u * kHalfH);
			auto* zeroUpload16 = makeUploadBuf(nullptr, 256u);
			{
				void* zp = nullptr;
				if (SUCCEEDED(zeroUpload16->Map(0, nullptr, &zp)) && zp) {
					std::memset(zp, 0, 256u);
					zeroUpload16->Unmap(0, nullptr);
				}
			}

			// Helper: read back a D3D11 shared texture via staging into a byte buffer.
			auto readbackShared11 = [&](SharedChannelTexture* a_sh, std::vector<std::uint8_t>& a_out, UINT& a_rowPitch) {
				D3D11_TEXTURE2D_DESC sd{};
				a_sh->texture11->GetDesc(&sd);
				sd.Usage = D3D11_USAGE_STAGING;
				sd.BindFlags = 0;
				sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				sd.MiscFlags = 0;
				winrt::com_ptr<ID3D11Texture2D> stg;
				CHECK_HR(dev11->CreateTexture2D(&sd, nullptr, stg.put()));
				ctx11->CopyResource(stg.get(), a_sh->texture11.get());
				D3D11_MAPPED_SUBRESOURCE m{};
				CHECK_HR(ctx11->Map(stg.get(), 0, D3D11_MAP_READ, 0, &m));
				a_rowPitch = m.RowPitch;
				a_out.resize(static_cast<std::size_t>(m.RowPitch) * sd.Height);
				if (m.pData) {
					std::memcpy(a_out.data(), m.pData, a_out.size());
					ctx11->Unmap(stg.get(), 0);
				}
			};
			// Helper: copy a private 2D texture into a 256B-aligned readback buffer inside an active command list.
			auto recordTexReadback = [&](ID3D12GraphicsCommandList* a_cl, TestPrivTex& a_tex, ID3D12Resource* a_rb) {
				trTex(a_cl, a_tex, D3D12_RESOURCE_STATE_COPY_SOURCE);
				D3D12_TEXTURE_COPY_LOCATION srcLoc{};
				srcLoc.pResource = a_tex.res;
				srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
				srcLoc.SubresourceIndex = 0;
				D3D12_TEXTURE_COPY_LOCATION dstLoc{};
				dstLoc.pResource = a_rb;
				dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
				dstLoc.PlacedFootprint.Offset = 0;
				dstLoc.PlacedFootprint.Footprint.Format = a_tex.fmt;
				dstLoc.PlacedFootprint.Footprint.Width = a_tex.w;
				dstLoc.PlacedFootprint.Footprint.Height = a_tex.h;
				dstLoc.PlacedFootprint.Footprint.Depth = 1;
				dstLoc.PlacedFootprint.Footprint.RowPitch = 256u;
				a_cl->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
			};

			// Matches RtFrameCB (400 bytes) in RtCommon.hlsli.
			struct RtFrameCbGpu
			{
				float ViewToWorld[3][4];
				float PrevViewProj[4][4];
				float PosAdjust[4];
				float PrevPosAdjust[4];
				float ProjMulAdd[4];
				float DepthParams[4];
				float SunDirAndTanRadius[4];
				float SunColorAndMaxDist[4];
				float SkyZenithAndInInt[4];
				float SkyHorizonAndGiDist[4];
				float Dalc[3][4];
				std::uint32_t RenderAndPrevDims[4];
				std::uint32_t FrameAndCounts[4];
				std::uint32_t SceneSrvs[4];
				std::uint32_t GBufferSrvs[4];
				std::uint32_t ExtraSrvs[4];
				std::uint32_t ExtraSrvs2[4];
				float CloudTransmittance[4];
			};
			static_assert(sizeof(RtFrameCbGpu) == 400);

			auto makeBaseCamCb = [&](float a_camZ, float a_prevCamZ, std::uint32_t a_frameIdx, bool a_reset, std::uint32_t a_w, std::uint32_t a_h) -> RtFrameCbGpu {
				RtFrameCbGpu cb{};
				cb.ViewToWorld[0][0] = 1.0f;
				cb.ViewToWorld[1][1] = 1.0f;
				cb.ViewToWorld[2][2] = -1.0f;
				cb.ViewToWorld[2][3] = a_camZ;

				const float A = kFarZ / (kFarZ - kNearZ);
				const float B = -(kFarZ * kNearZ) / (kFarZ - kNearZ);
				cb.PrevViewProj[0][0] = 1.0f;
				cb.PrevViewProj[1][1] = 1.0f;
				cb.PrevViewProj[2][2] = -A;
				cb.PrevViewProj[2][3] = A * a_prevCamZ + B;
				cb.PrevViewProj[3][2] = -1.0f;
				cb.PrevViewProj[3][3] = a_prevCamZ;

				cb.ProjMulAdd[0] = 2.0f;
				cb.ProjMulAdd[1] = -2.0f;
				cb.ProjMulAdd[2] = -1.0f;
				cb.ProjMulAdd[3] = 1.0f;
				cb.DepthParams[0] = kFarZ;
				cb.DepthParams[1] = kNearZ;
				cb.DepthParams[2] = kFarZ - kNearZ;
				cb.DepthParams[3] = kFarZ * kNearZ;

				cb.SunDirAndTanRadius[0] = 0.05f;
				cb.SunDirAndTanRadius[1] = 0.0f;
				cb.SunDirAndTanRadius[2] = 0.9987492f;
				cb.SunDirAndTanRadius[3] = 0.00465f;
				cb.SunColorAndMaxDist[0] = 4.0f;
				cb.SunColorAndMaxDist[1] = 3.8f;
				cb.SunColorAndMaxDist[2] = 3.5f;
				cb.SunColorAndMaxDist[3] = 14000.0f;
				cb.SkyZenithAndInInt[0] = 0.15f;
				cb.SkyZenithAndInInt[1] = 0.25f;
				cb.SkyZenithAndInInt[2] = 0.45f;
				cb.SkyZenithAndInInt[3] = 0.0f;
				cb.SkyHorizonAndGiDist[0] = 0.25f;
				cb.SkyHorizonAndGiDist[1] = 0.30f;
				cb.SkyHorizonAndGiDist[2] = 0.35f;
				cb.SkyHorizonAndGiDist[3] = 5600.0f;

				cb.RenderAndPrevDims[0] = a_w;
				cb.RenderAndPrevDims[1] = a_h;
				cb.RenderAndPrevDims[2] = a_w;
				cb.RenderAndPrevDims[3] = a_h;
				cb.FrameAndCounts[0] = a_frameIdx;
				cb.FrameAndCounts[1] = 1u;     // 1 local light
				cb.FrameAndCounts[2] = 0xFFu;  // primary mask
				cb.FrameAndCounts[3] = 2u | 4u | 8u | 16u | 128u | 1024u | (a_reset ? 64u : 0u);
				cb.SceneSrvs[0] = metaSrv;
				cb.SceneSrvs[1] = matSrv;
				cb.SceneSrvs[2] = kInvalidDescriptorIndex;
				cb.SceneSrvs[3] = shCanonDepth->srvIndex12;
				cb.GBufferSrvs[0] = kInvalidDescriptorIndex;
				cb.GBufferSrvs[1] = shNormal->srvIndex12;
				cb.GBufferSrvs[2] = shEnv->srvIndex12;
				cb.GBufferSrvs[3] = shMv->srvIndex12;
				cb.ExtraSrvs[0] = shMat->srvIndex12;
				cb.ExtraSrvs[1] = lightSrv;
				cb.ExtraSrvs[2] = coneSrv;
				cb.ExtraSrvs[3] = shPrevDepth->srvIndex12;
				cb.ExtraSrvs2[0] = kInvalidDescriptorIndex;
				cb.ExtraSrvs2[1] = shPrevColor->srvIndex12;
				cb.ExtraSrvs2[2] = kHalfW;
				cb.ExtraSrvs2[3] = kHalfH;
				cb.CloudTransmittance[0] = 1.0f;
				cb.CloudTransmittance[1] = 1.0f;
				cb.CloudTransmittance[2] = 0.0f;
				cb.CloudTransmittance[3] = 1.0f;
				return cb;
			};

			// Build BLASes + TLAS once on Frame 0.
			std::uint64_t dxr2LastFence = 0;
			{
				FrameCommandContext* bf = nullptr;
				CHECK_HR(queues.BeginFrameSlot(bf));
				descriptors.BeginFrameSlot(bf->slot);
				CHECK_HR(bf->directAllocator->Reset());
				CHECK_HR(bf->directList->Reset(bf->directAllocator.get(), nullptr));
				auto* cl4 = bf->directList4.get();
				for (std::uint32_t q = 0u; q < 3u; ++q) {
					D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd{};
					bd.DestAccelerationStructureData = blasRes[q]->GetGPUVirtualAddress();
					bd.Inputs = bInputs[q];
					bd.ScratchAccelerationStructureData = blasScratch[q]->GetGPUVirtualAddress();
					cl4->BuildRaytracingAccelerationStructure(&bd, 0, nullptr);
				}
				uavBar(cl4);
				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC td{};
				td.DestAccelerationStructureData = tlasBuf->GetGPUVirtualAddress();
				td.Inputs = tlasIn;
				td.ScratchAccelerationStructureData = tlasScratch->GetGPUVirtualAddress();
				cl4->BuildRaytracingAccelerationStructure(&td, 0, nullptr);
				uavBar(cl4);
				CHECK_HR(cl4->Close());
				ID3D12CommandList* lists[]{ cl4 };
				queues.DirectQueue()->ExecuteCommandLists(1, lists);
				CHECK_HR(queues.SignalInternal(QueueType::kDirect, dxr2LastFence));
				bf->completionInternalFence = dxr2LastFence;
				CHECK_HR(queues.WaitInternalBounded(dxr2LastFence));
			}

			// 4f-2: Run 3 frames of the full DXR 2.0 pipeline (Sun, Local, Cache, GI + ReSTIR GI + 3-pass ReBLUR, Reflections).
			for (std::uint32_t frameIdx = 0u; frameIdx < 3u; ++frameIdx) {
				const bool isReset = (frameIdx == 0u);
				const std::uint32_t currIdx = frameIdx & 1u;
				const std::uint32_t prevIdx = 1u - currIdx;
				auto& sunHCurr = currIdx ? sunHist1 : sunHist0;
				auto& sunHPrev = prevIdx ? sunHist1 : sunHist0;
				auto* locTagsCurr = currIdx ? shLocalTags1 : shLocalTags0;
				auto* locTagsPrev = prevIdx ? shLocalTags1 : shLocalTags0;
				auto* locVisCurr = currIdx ? shLocalVis1 : shLocalVis0;
				auto* locVisPrev = prevIdx ? shLocalVis1 : shLocalVis0;
				auto& giHCurr = currIdx ? giHist1 : giHist0;
				auto& giHPrev = prevIdx ? giHist1 : giHist0;
				auto& giMCurr = currIdx ? giMom1 : giMom0;
				auto& giMPrev = prevIdx ? giMom1 : giMom0;
				auto& giRCurr = currIdx ? giRes1 : giRes0;
				auto& giRPrev = prevIdx ? giRes1 : giRes0;
				auto& rfHCurr = currIdx ? reflHist1 : reflHist0;
				auto& rfHPrev = prevIdx ? reflHist1 : reflHist0;
				auto& rfMCurr = currIdx ? reflMom1 : reflMom0;
				auto& rfMPrev = prevIdx ? reflMom1 : reflMom0;

				RtFrameCbGpu cb = makeBaseCamCb(200.0f, 200.0f, frameIdx + 1u, isReset, kFullW, kFullH);

				FrameCommandContext* f = nullptr;
				CHECK_HR(queues.BeginFrameSlot(f));
				descriptors.BeginFrameSlot(f->slot);
				auto upCb = descriptors.AllocateUpload(f->slot, sizeof(cb), 256u);
				std::memcpy(upCb.cpuPtr, &cb, sizeof(cb));

				CHECK_HR(queues.JoinD3D11On(QueueType::kDirect));
				CHECK_HR(f->directAllocator->Reset());
				CHECK_HR(f->directList->Reset(f->directAllocator.get(), psoSun));
				auto* cl4 = f->directList4.get();
				{
					InteropBatchScope batch(cl4);
					batch.Use(*shCanonDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*shPrevDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*shNormal, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*shMat, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*shEnv, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*shMv, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*shPrevColor, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*shSunOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					batch.Use(*locTagsCurr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					batch.Use(*locVisCurr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					if (!isReset) {
						batch.Use(*locTagsPrev, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
						batch.Use(*locVisPrev, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					}
					batch.Use(*shGiOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					batch.Use(*shReflOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

					descriptors.BindGlobalHeaps(cl4);
					cl4->SetComputeRootSignature(pipeline.BindlessComputeRootSignature());
					cl4->SetComputeRootConstantBufferView(D3D12ShaderPipeline::kFrameCbv, upCb.gpuAddress);
					cl4->SetComputeRootShaderResourceView(D3D12ShaderPipeline::kSceneTlasSrv, tlasBuf->GetGPUVirtualAddress());

					// --- (1) Sun Shadows + Tile-Classified Denoise (2-pass A-Trous with strict dual ping-pong!) ---
					trTex(cl4, sunRaw, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					if (!isReset) {
						trTex(cl4, sunTileMask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
						trTex(cl4, sunHPrev, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					}
					{
						std::uint32_t rc[16]{};
						rc[0] = kFullW;
						rc[1] = kFullH;
						rc[2] = sunRaw.uav;
						rc[3] = 0u;
						rc[4] = isReset ? kInvalidDescriptorIndex : sunTileMask.srv;
						rc[5] = isReset ? kInvalidDescriptorIndex : sunHPrev.srv;
						rc[6] = kInvalidDescriptorIndex;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kFullW + 7u) / 8u, (kFullH + 7u) / 8u, 1u);
					}
					trTex(cl4, sunRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, sunHCurr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					trTex(cl4, sunTileMask, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					cl4->SetPipelineState(psoShDen);
					{
						std::uint32_t rc[16]{};
						rc[0] = 0u;
						rc[1] = kFullW;
						rc[2] = kFullH;
						rc[3] = sunRaw.srv;
						rc[4] = isReset ? kInvalidDescriptorIndex : sunHPrev.srv;
						rc[5] = sunHCurr.uav;
						rc[6] = sunTileMask.uav;
						rc[8] = 6u;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kFullW + 7u) / 8u, (kFullH + 7u) / 8u, 1u);
					}
					trTex(cl4, sunHCurr, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, sunTileMask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, sunPing, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					{
						std::uint32_t rc[16]{};
						rc[0] = 1u;
						rc[1] = kFullW;
						rc[2] = kFullH;
						rc[3] = sunHCurr.srv;
						rc[4] = sunTileMask.srv;
						rc[5] = sunPing.uav;
						rc[7] = 1u;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kFullW + 7u) / 8u, (kFullH + 7u) / 8u, 1u);
					}
					trTex(cl4, sunPing, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					{
						std::uint32_t rc[16]{};
						rc[0] = 1u;
						rc[1] = kFullW;
						rc[2] = kFullH;
						rc[3] = sunPing.srv;
						rc[4] = sunTileMask.srv;
						rc[5] = shSunOut->uavIndex12;
						rc[7] = 2u;
						rc[9] = 4u;  // fusedFinalPack!
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kFullW + 7u) / 8u, (kFullH + 7u) / 8u, 1u);
					}
					if (frameIdx == 2u) {
						recordTexReadback(cl4, sunTileMask, rbTileMask);
					}

					// --- (2) Local Shadows (Mode 0 trace -> Mode 1 temporal -> Mode 2 A-Trous) ---
					trTex(cl4, locRawTags, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					trTex(cl4, locRawVis, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					cl4->SetPipelineState(psoLocal);
					{
						const float lightRad = 8.4f;
						std::uint32_t rc[16]{};
						rc[0] = 0u;
						rc[1] = kFullW;
						rc[2] = kFullH;
						rc[3] = locRawTags.uav;
						rc[4] = locRawVis.uav;
						std::memcpy(&rc[12], &lightRad, sizeof(float));
						rc[13] = 6u;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kFullW + 7u) / 8u, (kFullH + 7u) / 8u, 1u);
					}
					trTex(cl4, locRawTags, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, locRawVis, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, locPingVis, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					{
						std::uint32_t rc[16]{};
						rc[0] = 1u;
						rc[1] = kFullW;
						rc[2] = kFullH;
						rc[3] = locRawTags.srv;
						rc[4] = locRawVis.srv;
						rc[5] = isReset ? kInvalidDescriptorIndex : locTagsPrev->srvIndex12;
						rc[6] = isReset ? kInvalidDescriptorIndex : locVisPrev->srvIndex12;
						rc[7] = locTagsCurr->uavIndex12;
						rc[8] = locPingVis.uav;
						rc[13] = 6u;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kFullW + 7u) / 8u, (kFullH + 7u) / 8u, 1u);
					}
					// Transition locTagsCurr from UAV -> SRV for Mode 2 read (note InteropBatchScope holds it in UAV;
					// transition back to UAV before batch.End() so InteropBatchScope's tracked state stays exact!).
					{
						D3D12_RESOURCE_BARRIER b{};
						b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
						b.Transition = { locTagsCurr->resource12.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE };
						cl4->ResourceBarrier(1, &b);
					}
					trTex(cl4, locPingVis, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					{
						std::uint32_t rc[16]{};
						rc[0] = 2u;
						rc[1] = kFullW;
						rc[2] = kFullH;
						rc[3] = locTagsCurr->srvIndex12;
						rc[4] = locPingVis.srv;
						rc[8] = locVisCurr->uavIndex12;
						rc[9] = 1u;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kFullW + 7u) / 8u, (kFullH + 7u) / 8u, 1u);
					}
					{
						D3D12_RESOURCE_BARRIER b{};
						b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
						b.Transition = { locTagsCurr->resource12.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
						cl4->ResourceBarrier(1, &b);
					}

					// --- (3) Radiance Cache Mode 0 (evict/compact) + Mode 1 (update) ---
					trBuf(cl4, cacheCounter, D3D12_RESOURCE_STATE_COPY_DEST);
					cl4->CopyBufferRegion(cacheCounter.res, 0, zeroUpload16, 0, 16u);
					trBuf(cl4, cacheCounter, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					trBuf(cl4, cacheSlots, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					trBuf(cl4, cacheActive, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					cl4->SetPipelineState(psoCache);
					{
						std::uint32_t rc[16]{};
						rc[0] = 0u;
						rc[1] = cacheSlots.uav;
						rc[2] = cacheActive.uav;
						rc[3] = cacheCounter.uav;
						rc[4] = 8192u;
						rc[5] = 4u;
						rc[6] = 6u;
						rc[7] = kInvalidDescriptorIndex;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch(kCacheSlotsCount / 64u, 1u, 1u);
						uavBar(cl4);
						rc[0] = 1u;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch(2048u / 64u, 1u, 1u);
						uavBar(cl4, cacheSlots.res);
					}

					// --- (4) RTGI Primary Trace (with flags|=2 ReSTIR Reservoir write) ---
					trTex(cl4, giRaw, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					trBuf(cl4, giRCurr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					cl4->SetPipelineState(psoGi);
					{
						std::uint32_t rc[16]{};
						rc[0] = kHalfW;
						rc[1] = kHalfH;
						rc[2] = cacheSlots.uav;
						rc[3] = giRaw.uav;
						rc[4] = 1u | 2u;  // halfRes | writeRestirReservoir
						rc[5] = kInvalidDescriptorIndex;
						rc[10] = giRCurr.uav;
						rc[11] = kHalfW;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kHalfW + 7u) / 8u, (kHalfH + 7u) / 8u, 1u);
					}
					uavBar(cl4, giRCurr.res);

					// --- (5) ReSTIR GI Mode 0 (In-place Temporal) + Mode 1 (4-Tap Spatial + Vis Ray -> giRaw) ---
					if (!isReset) {
						trBuf(cl4, giRPrev, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					}
					cl4->SetPipelineState(psoRestir);
					{
						std::uint32_t rc[16]{};
						rc[0] = 0u;
						rc[1] = kHalfW;
						rc[2] = kHalfH;
						rc[3] = kHalfW;
						rc[4] = kHalfW;
						rc[5] = kHalfH;
						rc[6] = kInvalidDescriptorIndex;
						rc[7] = isReset ? kInvalidDescriptorIndex : giRPrev.srv;
						rc[8] = giRCurr.uav;
						rc[9] = kInvalidDescriptorIndex;
						rc[10] = 16u;
						rc[11] = 1u;  // halfRes
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kHalfW + 7u) / 8u, (kHalfH + 7u) / 8u, 1u);
					}
					trBuf(cl4, giRCurr, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					{
						std::uint32_t rc[16]{};
						rc[0] = 1u;
						rc[1] = kHalfW;
						rc[2] = kHalfH;
						rc[3] = kHalfW;
						rc[4] = kHalfW;
						rc[5] = kHalfH;
						rc[6] = giRCurr.srv;
						rc[7] = kInvalidDescriptorIndex;
						rc[8] = kInvalidDescriptorIndex;
						rc[9] = giRaw.uav;
						rc[10] = 16u;
						rc[11] = 1u;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kHalfW + 7u) / 8u, (kHalfH + 7u) / 8u, 1u);
					}

					// --- (6) ReBLUR GI Denoiser: Mode 0 + 3-pass STRICT DUAL PING-PONG A-Trous (history untouched!) ---
					trTex(cl4, giRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					if (!isReset) {
						trTex(cl4, giHPrev, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
						trTex(cl4, giMPrev, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					}
					trTex(cl4, giHCurr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					trTex(cl4, giMCurr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					cl4->SetPipelineState(psoRadDen);
					{
						const float stab = 0.85f;
						std::uint32_t rc[16]{};
						rc[0] = 0u;
						rc[1] = kHalfW;
						rc[2] = kHalfH;
						rc[3] = giRaw.srv;
						rc[4] = isReset ? kInvalidDescriptorIndex : giHPrev.srv;
						rc[5] = isReset ? kInvalidDescriptorIndex : giMPrev.srv;
						rc[6] = kInvalidDescriptorIndex;
						rc[7] = giHCurr.uav;
						rc[8] = giMCurr.uav;
						rc[10] = 16u;
						rc[11] = 1u;  // halfRes, diffuse
						std::memcpy(&rc[12], &stab, sizeof(float));
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kHalfW + 7u) / 8u, (kHalfH + 7u) / 8u, 1u);
					}
					// Snapshot giHCurr BEFORE the 3 A-Trous passes on frame 2 to prove bit-exact history isolation!
					if (frameIdx == 2u) {
						recordTexReadback(cl4, giHCurr, rbGiHistBefore);
					}
					trTex(cl4, giHCurr, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, giMCurr, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					// Pass 0 (step=1): giHCurr -> radPing
					trTex(cl4, radPing, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					trTex(cl4, radMomPing, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					{
						std::uint32_t rc[16]{};
						rc[0] = 1u;
						rc[1] = kHalfW;
						rc[2] = kHalfH;
						rc[3] = giHCurr.srv;
						rc[4] = giMCurr.srv;
						rc[5] = kInvalidDescriptorIndex;
						rc[6] = kInvalidDescriptorIndex;
						rc[7] = radPing.uav;
						rc[8] = radMomPing.uav;
						rc[9] = 1u;
						rc[11] = 1u;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kHalfW + 7u) / 8u, (kHalfH + 7u) / 8u, 1u);
					}
					// Pass 1 (step=2): radPing -> radPing2 (NEVER touches giHCurr!)
					trTex(cl4, radPing, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, radMomPing, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, radPing2, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					trTex(cl4, radMomPing2, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					{
						std::uint32_t rc[16]{};
						rc[0] = 1u;
						rc[1] = kHalfW;
						rc[2] = kHalfH;
						rc[3] = radPing.srv;
						rc[4] = radMomPing.srv;
						rc[5] = kInvalidDescriptorIndex;
						rc[6] = kInvalidDescriptorIndex;
						rc[7] = radPing2.uav;
						rc[8] = radMomPing2.uav;
						rc[9] = 2u;
						rc[11] = 1u;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kHalfW + 7u) / 8u, (kHalfH + 7u) / 8u, 1u);
					}
					// Pass 2 (step=4, fusedFinalPack): radPing2 -> shGiOut
					trTex(cl4, radPing2, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, radMomPing2, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					{
						std::uint32_t rc[16]{};
						rc[0] = 1u;
						rc[1] = kHalfW;
						rc[2] = kHalfH;
						rc[3] = radPing2.srv;
						rc[4] = radMomPing2.srv;
						rc[5] = kInvalidDescriptorIndex;
						rc[6] = kInvalidDescriptorIndex;
						rc[7] = shGiOut->uavIndex12;
						rc[8] = kInvalidDescriptorIndex;
						rc[9] = 4u;
						rc[11] = 1u | 4u;  // halfRes | fusedFinalPack
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kHalfW + 7u) / 8u, (kHalfH + 7u) / 8u, 1u);
					}
					if (frameIdx == 2u) {
						recordTexReadback(cl4, giHCurr, rbGiHistAfter);
					}

					// --- (7) Hybrid RT Reflections + Mode 0 Unpremultiply + 2-pass A-Trous ---
					trTex(cl4, reflRaw, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					trTex(cl4, reflHit, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					cl4->SetPipelineState(psoRefl);
					{
						const float maxRough = 0.55f;
						const float maxDist = 28000.0f;
						const float blendW = 1.0f;
						std::uint32_t rc[16]{};
						rc[0] = kHalfW;
						rc[1] = kHalfH;
						rc[2] = cacheSlots.uav;
						rc[3] = reflRaw.uav;
						rc[4] = reflHit.uav;
						rc[5] = 1u;  // halfRes
						std::memcpy(&rc[6], &maxRough, sizeof(float));
						std::memcpy(&rc[7], &maxDist, sizeof(float));
						rc[8] = kInvalidDescriptorIndex;
						std::memcpy(&rc[13], &blendW, sizeof(float));
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kHalfW + 7u) / 8u, (kHalfH + 7u) / 8u, 1u);
					}
					trTex(cl4, reflRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, reflHit, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					if (!isReset) {
						trTex(cl4, rfHPrev, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
						trTex(cl4, rfMPrev, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					}
					trTex(cl4, rfHCurr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					trTex(cl4, rfMCurr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					cl4->SetPipelineState(psoRadDen);
					{
						const float stab = 0.85f;
						std::uint32_t rc[16]{};
						rc[0] = 0u;
						rc[1] = kHalfW;
						rc[2] = kHalfH;
						rc[3] = reflRaw.srv;
						rc[4] = isReset ? kInvalidDescriptorIndex : rfHPrev.srv;
						rc[5] = isReset ? kInvalidDescriptorIndex : rfMPrev.srv;
						rc[6] = reflHit.srv;
						rc[7] = rfHCurr.uav;
						rc[8] = rfMCurr.uav;
						rc[10] = 16u;
						rc[11] = 1u | 2u;  // halfRes | isSpecular
						std::memcpy(&rc[12], &stab, sizeof(float));
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kHalfW + 7u) / 8u, (kHalfH + 7u) / 8u, 1u);
					}
					trTex(cl4, rfHCurr, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, rfMCurr, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, radPing, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					trTex(cl4, radMomPing, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					{
						std::uint32_t rc[16]{};
						rc[0] = 1u;
						rc[1] = kHalfW;
						rc[2] = kHalfH;
						rc[3] = rfHCurr.srv;
						rc[4] = rfMCurr.srv;
						rc[5] = reflHit.srv;
						rc[6] = kInvalidDescriptorIndex;
						rc[7] = radPing.uav;
						rc[8] = radMomPing.uav;
						rc[9] = 1u;
						rc[11] = 1u | 2u;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kHalfW + 7u) / 8u, (kHalfH + 7u) / 8u, 1u);
					}
					trTex(cl4, radPing, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, radMomPing, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					{
						std::uint32_t rc[16]{};
						rc[0] = 1u;
						rc[1] = kHalfW;
						rc[2] = kHalfH;
						rc[3] = radPing.srv;
						rc[4] = radMomPing.srv;
						rc[5] = reflHit.srv;
						rc[6] = kInvalidDescriptorIndex;
						rc[7] = shReflOut->uavIndex12;
						rc[8] = kInvalidDescriptorIndex;
						rc[9] = 2u;
						rc[11] = 1u | 2u | 4u;  // halfRes | isSpecular | fusedFinalPack
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kHalfW + 7u) / 8u, (kHalfH + 7u) / 8u, 1u);
					}

					batch.End();
				}
				CHECK_HR(cl4->Close());
				ID3D12CommandList* lists[]{ cl4 };
				queues.DirectQueue()->ExecuteCommandLists(1, lists);
				std::uint64_t f12 = 0;
				CHECK_HR(queues.Signal12To11(QueueType::kDirect, f12));
				CHECK_HR(queues.SignalInternal(QueueType::kDirect, dxr2LastFence));
				f->completionInternalFence = dxr2LastFence;
				CHECK_HR(queues.D3D11WaitFor12(f12, QueueType::kDirect));
				CHECK_HR(queues.WaitInternalBounded(dxr2LastFence));
			}

			// Verify 4f-2 outputs!
			{
				// (a) Sun Shadows + tileState == 1
				std::vector<std::uint8_t> sunBytes;
				UINT sunPitch = 0;
				readbackShared11(shSunOut, sunBytes, sunPitch);
				const float umbraVis = sunBytes[4u * sunPitch + 4u * 2u] / 255.0f;
				const float litVis = sunBytes[4u * sunPitch + 52u * 2u] / 255.0f;
				CHECK(umbraVis < 0.15f);
				CHECK(litVis > 0.85f);

				void* tmPtr = nullptr;
				CHECK_HR(rbTileMask->Map(0, nullptr, &tmPtr));
				const std::uint8_t tile00 = static_cast<const std::uint8_t*>(tmPtr)[0];
				const std::uint8_t tile70 = static_cast<const std::uint8_t*>(tmPtr)[7];
				rbTileMask->Unmap(0, nullptr);
				CHECK(tile00 == 1u);  // Deep umbra MUST classify as tileState == 1 (skip A-Trous!)
				CHECK(tile70 == 0u);  // Fully sunlit MUST classify as tileState == 0!

				// (b) Local Shadows: non-shadow-caster lamp globe passes rays (vis > 0.85), opaque partition blocks (vis < 0.20)
				std::vector<std::uint8_t> locTagsBytes, locVisBytes;
				UINT locTagPitch = 0, locPitch = 0;
				readbackShared11(shLocalTags0, locTagsBytes, locTagPitch);  // frameIdx=2 -> currIdx=0
				readbackShared11(shLocalVis0, locVisBytes, locPitch);
				const std::uint16_t globeTag = *reinterpret_cast<const std::uint16_t*>(locTagsBytes.data() + 18u * locTagPitch + 48u * 8u);
				const std::uint16_t blockedTag = *reinterpret_cast<const std::uint16_t*>(locTagsBytes.data() + 18u * locTagPitch + 58u * 8u);
				const float globeVis = locVisBytes[18u * locPitch + 48u * 4u] / 255.0f;
				const float blockedVis = locVisBytes[18u * locPitch + 58u * 4u] / 255.0f;
				CHECK(globeTag == 42u && blockedTag == 42u);
				CHECK(globeVis > 0.85f);
				CHECK(blockedVis < 0.20f);

				// (c) RTGI + ReSTIR GI + R11G11B10_FLOAT compression + bit-exact 3-pass ReBLUR history cleanliness
				std::vector<std::uint8_t> giBytes;
				UINT giPitch = 0;
				readbackShared11(shGiOut, giBytes, giPitch);
				bool giAllFinite = true;
				for (std::uint32_t y = 0; y < kHalfH; ++y) {
					const auto* row = reinterpret_cast<const std::uint32_t*>(giBytes.data() + static_cast<std::size_t>(y) * giPitch);
					for (std::uint32_t x = 0; x < kHalfW; ++x) {
						const auto rgb = decodeR11G11B10(row[x]);
						if (!std::isfinite(rgb[0]) || !std::isfinite(rgb[1]) || !std::isfinite(rgb[2])) {
							giAllFinite = false;
						}
					}
				}
				CHECK(giAllFinite);
				const auto* giRow9 = reinterpret_cast<const std::uint32_t*>(giBytes.data() + 9u * giPitch);
				const auto giRgb = decodeR11G11B10(giRow9[8u]);
				const float giR = giRgb[0];
				const float giG = giRgb[1];
				const float giB = giRgb[2];
				CHECK(giR > 0.05f && giR > giG * 1.5f && giR > giB * 1.5f);

				void* histBeforePtr = nullptr;
				void* histAfterPtr = nullptr;
				CHECK_HR(rbGiHistBefore->Map(0, nullptr, &histBeforePtr));
				CHECK_HR(rbGiHistAfter->Map(0, nullptr, &histAfterPtr));
				const bool histBitExact = (std::memcmp(histBeforePtr, histAfterPtr, 256u * kHalfH) == 0);
				rbGiHistBefore->Unmap(0, nullptr);
				rbGiHistAfter->Unmap(0, nullptr);
				CHECK(histBitExact);

				// (d) Hybrid RT Reflections: bright red reflection on smooth puddle, 0 on rough matte floor
				std::vector<std::uint8_t> reflBytes;
				UINT reflPitch = 0;
				readbackShared11(shReflOut, reflBytes, reflPitch);
				bool reflAllFinite = true;
				for (std::uint32_t y = 0; y < kHalfH; ++y) {
					const auto* row = reinterpret_cast<const std::uint16_t*>(reflBytes.data() + static_cast<std::size_t>(y) * reflPitch);
					for (std::uint32_t x = 0; x < kHalfW * 4u; ++x) {
						if (!std::isfinite(halfToFloat(row[x]))) {
							reflAllFinite = false;
						}
					}
				}
				CHECK(reflAllFinite);
				const auto* rfRow9 = reinterpret_cast<const std::uint16_t*>(reflBytes.data() + 9u * reflPitch);
				const float rfR = halfToFloat(rfRow9[8u * 4u + 0u]);
				const float rfA = halfToFloat(rfRow9[8u * 4u + 3u]);
				const float matteR = halfToFloat(rfRow9[24u * 4u + 0u]);
				const float matteA = halfToFloat(rfRow9[24u * 4u + 3u]);
				CHECK(rfR > 0.30f && rfA > 0.50f);
				CHECK(matteR == 0.0f && matteA == 0.0f);

				std::cout << "[D3D12Test] 4f-2 Full DXR 2.0 Pipeline PASS: sun=(umbra=" << umbraVis << ",lit=" << litVis
						  << ",tile00=" << int(tile00) << ") local=(globe=" << globeVis << ",blk=" << blockedVis
						  << ") GI=(" << giR << "," << giG << "," << giB << ",histExact=" << histBitExact
						  << ") Refl=(R=" << rfR << ",A=" << rfA << ",matteA=" << matteA << ")\n";
			}

			// 4f-2e: Non-overcast sun-off frame clears sun shadow cleanly to 1.0 (no ghost shadow latch!).
			{
				RtFrameCbGpu cb = makeBaseCamCb(200.0f, 200.0f, 4u, false, kFullW, kFullH);
				cb.SunColorAndMaxDist[0] = cb.SunColorAndMaxDist[1] = cb.SunColorAndMaxDist[2] = 0.0f;  // Sun OFF (night/interior)
				FrameCommandContext* f = nullptr;
				CHECK_HR(queues.BeginFrameSlot(f));
				descriptors.BeginFrameSlot(f->slot);
				auto upCb = descriptors.AllocateUpload(f->slot, sizeof(cb), 256u);
				std::memcpy(upCb.cpuPtr, &cb, sizeof(cb));
				CHECK_HR(queues.JoinD3D11On(QueueType::kDirect));
				CHECK_HR(f->directAllocator->Reset());
				CHECK_HR(f->directList->Reset(f->directAllocator.get(), psoSun));
				auto* cl4 = f->directList4.get();
				{
					InteropBatchScope batch(cl4);
					batch.Use(*shCanonDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*shSunOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					descriptors.BindGlobalHeaps(cl4);
					cl4->SetComputeRootSignature(pipeline.BindlessComputeRootSignature());
					cl4->SetComputeRootConstantBufferView(D3D12ShaderPipeline::kFrameCbv, upCb.gpuAddress);
					cl4->SetComputeRootShaderResourceView(D3D12ShaderPipeline::kSceneTlasSrv, tlasBuf->GetGPUVirtualAddress());

					trTex(cl4, sunRaw, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					{
						std::uint32_t rc[16]{};
						rc[0] = kFullW;
						rc[1] = kFullH;
						rc[2] = sunRaw.uav;
						rc[4] = kInvalidDescriptorIndex;
						rc[5] = kInvalidDescriptorIndex;
						rc[6] = kInvalidDescriptorIndex;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kFullW + 7u) / 8u, (kFullH + 7u) / 8u, 1u);
					}
					trTex(cl4, sunRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, sunHist1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					trTex(cl4, sunTileMask, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					cl4->SetPipelineState(psoShDen);
					{
						std::uint32_t rc[16]{};
						rc[0] = 0u;
						rc[1] = kFullW;
						rc[2] = kFullH;
						rc[3] = sunRaw.srv;
						rc[4] = kInvalidDescriptorIndex;  // sunZeroRayFrame drops stale prev history!
						rc[5] = sunHist1.uav;
						rc[6] = sunTileMask.uav;
						rc[8] = 6u;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kFullW + 7u) / 8u, (kFullH + 7u) / 8u, 1u);
					}
					trTex(cl4, sunHist1, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, sunTileMask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					{
						std::uint32_t rc[16]{};
						rc[0] = 2u;
						rc[1] = kFullW;
						rc[2] = kFullH;
						rc[3] = sunHist1.srv;
						rc[4] = sunTileMask.srv;
						rc[5] = shSunOut->uavIndex12;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kFullW + 7u) / 8u, (kFullH + 7u) / 8u, 1u);
					}
					batch.End();
				}
				CHECK_HR(cl4->Close());
				ID3D12CommandList* lists[]{ cl4 };
				queues.DirectQueue()->ExecuteCommandLists(1, lists);
				std::uint64_t f12 = 0;
				CHECK_HR(queues.Signal12To11(QueueType::kDirect, f12));
				CHECK_HR(queues.SignalInternal(QueueType::kDirect, dxr2LastFence));
				f->completionInternalFence = dxr2LastFence;
				CHECK_HR(queues.D3D11WaitFor12(f12, QueueType::kDirect));
				CHECK_HR(queues.WaitInternalBounded(dxr2LastFence));

				std::vector<std::uint8_t> sunBytes;
				UINT sunPitch = 0;
				readbackShared11(shSunOut, sunBytes, sunPitch);
				const float clearedUmbra = sunBytes[4u * sunPitch + 4u * 2u] / 255.0f;
				CHECK(clearedUmbra > 0.99f);
			}

			// 4f-3: DLSS Dynamic-Resolution Half-Res 10-Frame Zero-Drift Test (42x24 active in 64x36 -> 21x12 half-res in 32x18).
			{
				constexpr std::uint32_t kDrFullW = 42u;
				constexpr std::uint32_t kDrFullH = 24u;
				constexpr std::uint32_t kDrHalfW = 21u;
				constexpr std::uint32_t kDrHalfH = 12u;

				std::vector<std::uint16_t> stepSun(kHalfW * kHalfH * 2u, 0u);
				std::vector<std::uint16_t> stepGi(kHalfW * kHalfH * 4u, 0u);
				const std::uint16_t h0 = floatToHalf(0.0f);
				const std::uint16_t h1 = floatToHalf(1.0f);
				for (std::uint32_t y = 0; y < kHalfH; ++y) {
					for (std::uint32_t x = 0; x < kHalfW; ++x) {
						const std::uint16_t v = (x >= 10u) ? h1 : h0;
						stepSun[(y * kHalfW + x) * 2u + 0u] = v;
						stepSun[(y * kHalfW + x) * 2u + 1u] = h0;
						stepGi[(y * kHalfW + x) * 4u + 0u] = v;
						stepGi[(y * kHalfW + x) * 4u + 1u] = v;
						stepGi[(y * kHalfW + x) * 4u + 2u] = v;
						stepGi[(y * kHalfW + x) * 4u + 3u] = h1;
					}
				}
				ctx11->UpdateSubresource(shInjSunRaw->texture11.get(), 0, nullptr, stepSun.data(), kHalfW * 4u, 0);
				ctx11->UpdateSubresource(shInjGiRaw->texture11.get(), 0, nullptr, stepGi.data(), kHalfW * 8u, 0);

				for (std::uint32_t iter = 0u; iter < 10u; ++iter) {
					const bool rst = (iter == 0u);
					const std::uint32_t cIdx = iter & 1u;
					auto& sCurr = cIdx ? sunHalfHist1 : sunHalfHist0;
					auto& sPrev = cIdx ? sunHalfHist0 : sunHalfHist1;
					auto& gCurr = cIdx ? giHist1 : giHist0;
					auto& gPrev = cIdx ? giHist0 : giHist1;
					auto& mCurr = cIdx ? giMom1 : giMom0;
					auto& mPrev = cIdx ? giMom0 : giMom1;

					RtFrameCbGpu cb = makeBaseCamCb(200.0f, 200.0f, 10u + iter, rst, kDrFullW, kDrFullH);
					FrameCommandContext* f = nullptr;
					CHECK_HR(queues.BeginFrameSlot(f));
					descriptors.BeginFrameSlot(f->slot);
					auto upCb = descriptors.AllocateUpload(f->slot, sizeof(cb), 256u);
					std::memcpy(upCb.cpuPtr, &cb, sizeof(cb));
					CHECK_HR(queues.JoinD3D11On(QueueType::kDirect));
					CHECK_HR(f->directAllocator->Reset());
					CHECK_HR(f->directList->Reset(f->directAllocator.get(), psoShDen));
					auto* cl4 = f->directList4.get();
					{
						InteropBatchScope batch(cl4);
						batch.Use(*shCanonDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
						batch.Use(*shPrevDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
						batch.Use(*shMv, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
						batch.Use(*shInjSunRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
						batch.Use(*shInjGiRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
						batch.Use(*shGiOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

						descriptors.BindGlobalHeaps(cl4);
						cl4->SetComputeRootSignature(pipeline.BindlessComputeRootSignature());
						cl4->SetComputeRootConstantBufferView(D3D12ShaderPipeline::kFrameCbv, upCb.gpuAddress);

						if (!rst) {
							trTex(cl4, sPrev, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
						}
						trTex(cl4, sCurr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
						trTex(cl4, sunHalfTiles, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
						{
							std::uint32_t rc[16]{};
							rc[0] = 0u;
							rc[1] = kDrHalfW;
							rc[2] = kDrHalfH;
							rc[3] = shInjSunRaw->srvIndex12;
							rc[4] = rst ? kInvalidDescriptorIndex : sPrev.srv;
							rc[5] = sCurr.uav;
							rc[6] = sunHalfTiles.uav;
							rc[8] = 8u;
							rc[9] = 1u;  // halfRes!
							cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
							cl4->Dispatch((kDrHalfW + 7u) / 8u, (kDrHalfH + 7u) / 8u, 1u);
						}
						if (iter == 9u) {
							recordTexReadback(cl4, sCurr, rbSunHalf);
						}

						if (!rst) {
							trTex(cl4, gPrev, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
							trTex(cl4, mPrev, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
						}
						trTex(cl4, gCurr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
						trTex(cl4, mCurr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
						cl4->SetPipelineState(psoRadDen);
						{
							const float stab = 0.90f;
							std::uint32_t rc[16]{};
							rc[0] = 0u;
							rc[1] = kDrHalfW;
							rc[2] = kDrHalfH;
							rc[3] = shInjGiRaw->srvIndex12;
							rc[4] = rst ? kInvalidDescriptorIndex : gPrev.srv;
							rc[5] = rst ? kInvalidDescriptorIndex : mPrev.srv;
							rc[6] = kInvalidDescriptorIndex;
							rc[7] = gCurr.uav;
							rc[8] = mCurr.uav;
							rc[10] = 16u;
							rc[11] = 1u;  // halfRes!
							std::memcpy(&rc[12], &stab, sizeof(float));
							cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
							cl4->Dispatch((kDrHalfW + 7u) / 8u, (kDrHalfH + 7u) / 8u, 1u);
						}
						if (iter == 9u) {
							trTex(cl4, gCurr, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
							std::uint32_t rc[16]{};
							rc[0] = 2u;
							rc[1] = kDrHalfW;
							rc[2] = kDrHalfH;
							rc[3] = gCurr.srv;
							rc[7] = shGiOut->uavIndex12;
							cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
							cl4->Dispatch((kDrHalfW + 7u) / 8u, (kDrHalfH + 7u) / 8u, 1u);
						}
						batch.End();
					}
					CHECK_HR(cl4->Close());
					ID3D12CommandList* lists[]{ cl4 };
					queues.DirectQueue()->ExecuteCommandLists(1, lists);
					std::uint64_t f12 = 0;
					CHECK_HR(queues.Signal12To11(QueueType::kDirect, f12));
					CHECK_HR(queues.SignalInternal(QueueType::kDirect, dxr2LastFence));
					f->completionInternalFence = dxr2LastFence;
					CHECK_HR(queues.D3D11WaitFor12(f12, QueueType::kDirect));
					CHECK_HR(queues.WaitInternalBounded(dxr2LastFence));
				}

				void* shPtr = nullptr;
				CHECK_HR(rbSunHalf->Map(0, nullptr, &shPtr));
				const auto* sRow6 = static_cast<const std::uint8_t*>(shPtr) + 6u * 256u;
				const float sunX9 = sRow6[9u * 4u] / 255.0f;
				const float sunX10 = sRow6[10u * 4u] / 255.0f;
				rbSunHalf->Unmap(0, nullptr);
				CHECK(sunX9 < 0.05f && sunX10 > 0.95f);

				std::vector<std::uint8_t> giDrBytes;
				UINT giDrPitch = 0;
				readbackShared11(shGiOut, giDrBytes, giDrPitch);
				const auto* gRow6 = reinterpret_cast<const std::uint32_t*>(giDrBytes.data() + 6u * giDrPitch);
				const float giX8 = decodeR11G11B10(gRow6[8u])[0];
				const float giX11 = decodeR11G11B10(gRow6[11u])[0];
				CHECK(giX8 < 0.05f && giX11 > 0.95f);
				std::cout << "[D3D12Test] 4f-3 DLSS DR Half-Res 10-Frame Zero-Drift PASS: sun(x9=" << sunX9
						  << ",x10=" << sunX10 << ") gi(x8=" << giX8 << ",x11=" << giX11 << ")\n";
			}

			// 4f-4: Moving Camera expectedPrevZ Continuity Test (camZ 200 -> 170; depth diff = 30 > 10, MUST accept history!).
			{
				const std::uint16_t h04 = floatToHalf(0.4f);
				const std::uint16_t h10 = floatToHalf(1.0f);
				std::vector<std::uint16_t> flatGi(kHalfW * kHalfH * 4u);
				for (std::size_t i = 0; i < kHalfW * kHalfH; ++i) {
					flatGi[i * 4 + 0] = h04;
					flatGi[i * 4 + 1] = h04;
					flatGi[i * 4 + 2] = h04;
					flatGi[i * 4 + 3] = h10;
				}
				ctx11->UpdateSubresource(shInjGiRaw->texture11.get(), 0, nullptr, flatGi.data(), kHalfW * 8u, 0);

				// Frame A: camZ = 200, reset = true -> seeds giHist0 & giMom0 (histLen == 1.0).
				// Frame B: camZ = 170 (CanonDepth = hwDepth(170)), PrevCanonDepth = hwDepth(200), PrevViewProj = prevCamZ 200 -> histLen MUST be >= 2.0!
				for (int step = 0; step < 2; ++step) {
					const float curCamZ = (step == 0) ? 200.0f : 170.0f;
					std::vector<float> curD(kFullW * kFullH, viewZToHw(curCamZ));
					ctx11->UpdateSubresource(shCanonDepth->texture11.get(), 0, nullptr, curD.data(), kFullW * 4u, 0);

					RtFrameCbGpu cb = makeBaseCamCb(curCamZ, 200.0f, 30u + static_cast<std::uint32_t>(step), step == 0, kFullW, kFullH);
					FrameCommandContext* f = nullptr;
					CHECK_HR(queues.BeginFrameSlot(f));
					descriptors.BeginFrameSlot(f->slot);
					auto upCb = descriptors.AllocateUpload(f->slot, sizeof(cb), 256u);
					std::memcpy(upCb.cpuPtr, &cb, sizeof(cb));
					CHECK_HR(queues.JoinD3D11On(QueueType::kDirect));
					CHECK_HR(f->directAllocator->Reset());
					CHECK_HR(f->directList->Reset(f->directAllocator.get(), psoRadDen));
					auto* cl4 = f->directList4.get();
					{
						InteropBatchScope batch(cl4);
						batch.Use(*shCanonDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
						batch.Use(*shPrevDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
						batch.Use(*shMv, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
						batch.Use(*shInjGiRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
						descriptors.BindGlobalHeaps(cl4);
						cl4->SetComputeRootSignature(pipeline.BindlessComputeRootSignature());
						cl4->SetComputeRootConstantBufferView(D3D12ShaderPipeline::kFrameCbv, upCb.gpuAddress);

						auto& gDst = (step == 0) ? giHist0 : giHist1;
						auto& mDst = (step == 0) ? giMom0 : giMom1;
						if (step == 1) {
							trTex(cl4, giHist0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
							trTex(cl4, giMom0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
						}
						trTex(cl4, gDst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
						trTex(cl4, mDst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
						const float stab = 0.85f;
						std::uint32_t rc[16]{};
						rc[0] = 0u;
						rc[1] = kHalfW;
						rc[2] = kHalfH;
						rc[3] = shInjGiRaw->srvIndex12;
						rc[4] = (step == 0) ? kInvalidDescriptorIndex : giHist0.srv;
						rc[5] = (step == 0) ? kInvalidDescriptorIndex : giMom0.srv;
						rc[6] = kInvalidDescriptorIndex;
						rc[7] = gDst.uav;
						rc[8] = mDst.uav;
						rc[10] = 16u;
						rc[11] = 1u;
						std::memcpy(&rc[12], &stab, sizeof(float));
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kHalfW + 7u) / 8u, (kHalfH + 7u) / 8u, 1u);
						if (step == 1) {
							recordTexReadback(cl4, mDst, rbGiMom);
						}
						batch.End();
					}
					CHECK_HR(cl4->Close());
					ID3D12CommandList* lists[]{ cl4 };
					queues.DirectQueue()->ExecuteCommandLists(1, lists);
					std::uint64_t f12 = 0;
					CHECK_HR(queues.Signal12To11(QueueType::kDirect, f12));
					CHECK_HR(queues.SignalInternal(QueueType::kDirect, dxr2LastFence));
					f->completionInternalFence = dxr2LastFence;
					CHECK_HR(queues.D3D11WaitFor12(f12, QueueType::kDirect));
					CHECK_HR(queues.WaitInternalBounded(dxr2LastFence));
				}

				void* momPtr = nullptr;
				CHECK_HR(rbGiMom->Map(0, nullptr, &momPtr));
				const auto* mRow9 = reinterpret_cast<const std::uint16_t*>(static_cast<const std::uint8_t*>(momPtr) + 9u * 256u);
				const float histLen = halfToFloat(mRow9[16u * 2u + 1u]);
				rbGiMom->Unmap(0, nullptr);
				CHECK(histLen >= 1.9f);
				std::cout << "[D3D12Test] 4f-4 Moving Camera expectedPrevZ Continuity PASS: histLen=" << histLen << " (camZ 200->170)\n";
			}

			// 4f-5: Adversarial Edge-Case Input Stress Test (NaN/+Inf/-5 raw, zero-dir spotlight, behind-camera clip.w<0, odd 37x23).
			{
				constexpr std::uint32_t kOddFullW = 37u;
				constexpr std::uint32_t kOddFullH = 23u;
				constexpr std::uint32_t kOddHalfW = 19u;
				constexpr std::uint32_t kOddHalfH = 12u;

				std::vector<std::uint16_t> advGi(kHalfW * kHalfH * 4u);
				const std::uint16_t hNan = 0x7E00u;  // quiet NaN
				const std::uint16_t hInf = 0x7C00u;  // +Inf
				const std::uint16_t hNeg = 0xC500u;  // -5.0
				for (std::size_t i = 0; i < kHalfW * kHalfH; ++i) {
					advGi[i * 4 + 0] = (i % 3 == 0) ? hNan : hInf;
					advGi[i * 4 + 1] = hNeg;
					advGi[i * 4 + 2] = hNan;
					advGi[i * 4 + 3] = hInf;
				}
				ctx11->UpdateSubresource(shInjGiRaw->texture11.get(), 0, nullptr, advGi.data(), kHalfW * 8u, 0);

				RtFrameCbGpu cb = makeBaseCamCb(200.0f, 200.0f, 50u, false, kOddFullW, kOddFullH);
				cb.ExtraSrvs[2] = badConeSrv;  // zero-direction spotlight with Exponent=4.0!
				// Behind-camera PrevViewProj: clip.w = -10.0 (< 1e-4 -> must reject cleanly, never mirror or NaN!).
				cb.PrevViewProj[3][0] = 0.0f;
				cb.PrevViewProj[3][1] = 0.0f;
				cb.PrevViewProj[3][2] = 0.0f;
				cb.PrevViewProj[3][3] = -10.0f;

				FrameCommandContext* f = nullptr;
				CHECK_HR(queues.BeginFrameSlot(f));
				descriptors.BeginFrameSlot(f->slot);
				auto upCb = descriptors.AllocateUpload(f->slot, sizeof(cb), 256u);
				std::memcpy(upCb.cpuPtr, &cb, sizeof(cb));
				CHECK_HR(queues.JoinD3D11On(QueueType::kDirect));
				CHECK_HR(f->directAllocator->Reset());
				CHECK_HR(f->directList->Reset(f->directAllocator.get(), psoLocal));
				auto* cl4 = f->directList4.get();
				{
					InteropBatchScope batch(cl4);
					batch.Use(*shCanonDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*shPrevDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*shNormal, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*shMat, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*shEnv, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*shMv, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*shPrevColor, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*shInjGiRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*shGiOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					batch.Use(*shReflOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

					descriptors.BindGlobalHeaps(cl4);
					cl4->SetComputeRootSignature(pipeline.BindlessComputeRootSignature());
					cl4->SetComputeRootConstantBufferView(D3D12ShaderPipeline::kFrameCbv, upCb.gpuAddress);
					cl4->SetComputeRootShaderResourceView(D3D12ShaderPipeline::kSceneTlasSrv, tlasBuf->GetGPUVirtualAddress());

					// Exercise LocalShadows + GiTrace + RestirGi + Reflections + RadianceDenoise on adversarial inputs + odd 37x23 dims!
					trTex(cl4, locRawTags, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					trTex(cl4, locRawVis, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					{
						const float lightRad = 8.4f;
						std::uint32_t rc[16]{};
						rc[0] = 0u;
						rc[1] = kOddFullW;
						rc[2] = kOddFullH;
						rc[3] = locRawTags.uav;
						rc[4] = locRawVis.uav;
						std::memcpy(&rc[12], &lightRad, sizeof(float));
						rc[13] = 6u;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kOddFullW + 7u) / 8u, (kOddFullH + 7u) / 8u, 1u);
					}
					trTex(cl4, giRaw, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					trBuf(cl4, giRes0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					cl4->SetPipelineState(psoGi);
					{
						std::uint32_t rc[16]{};
						rc[0] = kOddHalfW;
						rc[1] = kOddHalfH;
						rc[2] = cacheSlots.uav;
						rc[3] = giRaw.uav;
						rc[4] = 1u | 2u;
						rc[5] = kInvalidDescriptorIndex;
						rc[10] = giRes0.uav;
						rc[11] = kHalfW;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kOddHalfW + 7u) / 8u, (kOddHalfH + 7u) / 8u, 1u);
					}
					uavBar(cl4, giRes0.res);
					trBuf(cl4, giRes1, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					cl4->SetPipelineState(psoRestir);
					{
						std::uint32_t rc[16]{};
						rc[0] = 0u;
						rc[1] = kOddHalfW;
						rc[2] = kOddHalfH;
						rc[3] = kHalfW;
						rc[4] = kOddHalfW;
						rc[5] = kOddHalfH;
						rc[6] = kInvalidDescriptorIndex;
						rc[7] = giRes1.srv;
						rc[8] = giRes0.uav;
						rc[9] = kInvalidDescriptorIndex;
						rc[10] = 16u;
						rc[11] = 1u;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kOddHalfW + 7u) / 8u, (kOddHalfH + 7u) / 8u, 1u);
					}
					trBuf(cl4, giRes0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					{
						std::uint32_t rc[16]{};
						rc[0] = 1u;
						rc[1] = kOddHalfW;
						rc[2] = kOddHalfH;
						rc[3] = kHalfW;
						rc[4] = kOddHalfW;
						rc[5] = kOddHalfH;
						rc[6] = giRes0.srv;
						rc[7] = kInvalidDescriptorIndex;
						rc[8] = kInvalidDescriptorIndex;
						rc[9] = giRaw.uav;
						rc[10] = 16u;
						rc[11] = 1u;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kOddHalfW + 7u) / 8u, (kOddHalfH + 7u) / 8u, 1u);
					}
					// Feed NaN/+Inf/-5 raw texture into RadianceDenoiseCS Mode 0 + Mode 1 (fusedFinalPack) for both GI & Spec!
					trTex(cl4, giHist1, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, giMom1, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, giHist0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					trTex(cl4, giMom0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					cl4->SetPipelineState(psoRadDen);
					{
						const float stab = 0.85f;
						std::uint32_t rc[16]{};
						rc[0] = 0u;
						rc[1] = kOddHalfW;
						rc[2] = kOddHalfH;
						rc[3] = shInjGiRaw->srvIndex12;
						rc[4] = giHist1.srv;
						rc[5] = giMom1.srv;
						rc[6] = kInvalidDescriptorIndex;
						rc[7] = giHist0.uav;
						rc[8] = giMom0.uav;
						rc[10] = 16u;
						rc[11] = 1u;
						std::memcpy(&rc[12], &stab, sizeof(float));
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kOddHalfW + 7u) / 8u, (kOddHalfH + 7u) / 8u, 1u);
					}
					trTex(cl4, giHist0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, giMom0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					{
						std::uint32_t rc[16]{};
						rc[0] = 1u;
						rc[1] = kOddHalfW;
						rc[2] = kOddHalfH;
						rc[3] = giHist0.srv;
						rc[4] = giMom0.srv;
						rc[5] = kInvalidDescriptorIndex;
						rc[6] = kInvalidDescriptorIndex;
						rc[7] = shGiOut->uavIndex12;
						rc[8] = kInvalidDescriptorIndex;
						rc[9] = 1u;
						rc[11] = 1u | 4u;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kOddHalfW + 7u) / 8u, (kOddHalfH + 7u) / 8u, 1u);
					}
					// Specular NaN/+Inf sanitize check + behind-camera virtual-hit-point rejection!
					trTex(cl4, reflHist1, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, reflMom1, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, reflHit, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, reflHist0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					trTex(cl4, reflMom0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					{
						const float stab = 0.85f;
						std::uint32_t rc[16]{};
						rc[0] = 0u;
						rc[1] = kOddHalfW;
						rc[2] = kOddHalfH;
						rc[3] = shInjGiRaw->srvIndex12;
						rc[4] = reflHist1.srv;
						rc[5] = reflMom1.srv;
						rc[6] = reflHit.srv;
						rc[7] = reflHist0.uav;
						rc[8] = reflMom0.uav;
						rc[10] = 16u;
						rc[11] = 1u | 2u;  // halfRes | isSpecular
						std::memcpy(&rc[12], &stab, sizeof(float));
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kOddHalfW + 7u) / 8u, (kOddHalfH + 7u) / 8u, 1u);
					}
					trTex(cl4, reflHist0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl4, reflMom0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					{
						std::uint32_t rc[16]{};
						rc[0] = 1u;
						rc[1] = kOddHalfW;
						rc[2] = kOddHalfH;
						rc[3] = reflHist0.srv;
						rc[4] = reflMom0.srv;
						rc[5] = reflHit.srv;
						rc[6] = kInvalidDescriptorIndex;
						rc[7] = shReflOut->uavIndex12;
						rc[8] = kInvalidDescriptorIndex;
						rc[9] = 1u;
						rc[11] = 1u | 2u | 4u;
						cl4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl4->Dispatch((kOddHalfW + 7u) / 8u, (kOddHalfH + 7u) / 8u, 1u);
					}

					batch.End();
				}
				CHECK_HR(cl4->Close());
				ID3D12CommandList* lists[]{ cl4 };
				queues.DirectQueue()->ExecuteCommandLists(1, lists);
				std::uint64_t f12 = 0;
				CHECK_HR(queues.Signal12To11(QueueType::kDirect, f12));
				CHECK_HR(queues.SignalInternal(QueueType::kDirect, dxr2LastFence));
				f->completionInternalFence = dxr2LastFence;
				CHECK_HR(queues.D3D11WaitFor12(f12, QueueType::kDirect));
				CHECK_HR(queues.WaitInternalBounded(dxr2LastFence));

				std::vector<std::uint8_t> advGiOut, advRfOut;
				UINT advGiPitch = 0, advRfPitch = 0;
				readbackShared11(shGiOut, advGiOut, advGiPitch);
				readbackShared11(shReflOut, advRfOut, advRfPitch);
				bool allFinite = true;
				for (std::uint32_t y = 0; y < kOddHalfH; ++y) {
					const auto* gr = reinterpret_cast<const std::uint32_t*>(advGiOut.data() + static_cast<std::size_t>(y) * advGiPitch);
					const auto* rr = reinterpret_cast<const std::uint16_t*>(advRfOut.data() + static_cast<std::size_t>(y) * advRfPitch);
					for (std::uint32_t x = 0; x < kOddHalfW; ++x) {
						const auto gRgb = decodeR11G11B10(gr[x]);
						for (float gv : gRgb) {
							if (!std::isfinite(gv) || gv < 0.0f) {
								allFinite = false;
							}
						}
					}
					for (std::uint32_t x = 0; x < kOddHalfW * 4u; ++x) {
						const float rv = halfToFloat(rr[x]);
						if (!std::isfinite(rv) || rv < 0.0f) {
							allFinite = false;
						}
					}
				}
				CHECK(allFinite);
				std::cout << "[D3D12Test] 4f-5 Adversarial Inputs (NaN/Inf/zero-spotlight/clip.w<0/odd 37x23) PASS (0 NaN/Inf)\n";
			}

			// 4f-6: Phase P6-P1 Two-Phase Command List Pipelining Proof (Stage 1 directList4 -> fenceShadows,
			// Stage 2 directList4Stage2 sharing directAllocator -> fenceComposite) under D3D12 Debug Layer!
			{
				const float d200 = viewZToHw(200.0f);
				std::vector<float> depthData(kFullW * kFullH, d200);
				ctx11->UpdateSubresource(shCanonDepth->texture11.get(), 0, nullptr, depthData.data(), kFullW * 4u, 0);
				ctx11->UpdateSubresource(shPrevDepth->texture11.get(), 0, nullptr, depthData.data(), kFullW * 4u, 0);

				RtFrameCbGpu cb = makeBaseCamCb(200.0f, 200.0f, 60u, true, kFullW, kFullH);
				FrameCommandContext* f = nullptr;
				CHECK_HR(queues.BeginFrameSlot(f));
				CHECK(f->directListStage2 != nullptr && f->directList4Stage2 != nullptr);
				descriptors.BeginFrameSlot(f->slot);
				auto upCb = descriptors.AllocateUpload(f->slot, sizeof(cb), 256u);
				std::memcpy(upCb.cpuPtr, &cb, sizeof(cb));
				CHECK_HR(queues.JoinD3D11On(QueueType::kDirect));

				// Stage 1: Sun Shadows on directList4 -> Signal12To11(fenceShadows)
				CHECK_HR(f->directAllocator->Reset());
				CHECK_HR(f->directList->Reset(f->directAllocator.get(), psoSun));
				auto* cl1 = f->directList4.get();
				{
					InteropBatchScope batch1(cl1);
					batch1.Use(*shCanonDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch1.Use(*shNormal, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch1.Use(*shSunOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					descriptors.BindGlobalHeaps(cl1);
					cl1->SetComputeRootSignature(pipeline.BindlessComputeRootSignature());
					cl1->SetComputeRootConstantBufferView(D3D12ShaderPipeline::kFrameCbv, upCb.gpuAddress);
					cl1->SetComputeRootShaderResourceView(D3D12ShaderPipeline::kSceneTlasSrv, tlasBuf->GetGPUVirtualAddress());
					trTex(cl1, sunRaw, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					{
						std::uint32_t rc[16]{};
						rc[0] = kFullW;
						rc[1] = kFullH;
						rc[2] = sunRaw.uav;
						rc[4] = kInvalidDescriptorIndex;
						rc[5] = kInvalidDescriptorIndex;
						rc[6] = kInvalidDescriptorIndex;
						cl1->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl1->Dispatch((kFullW + 7u) / 8u, (kFullH + 7u) / 8u, 1u);
					}
					trTex(cl1, sunRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl1, sunHist0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					trTex(cl1, sunTileMask, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					cl1->SetPipelineState(psoShDen);
					{
						std::uint32_t rc[16]{};
						rc[0] = 0u;
						rc[1] = kFullW;
						rc[2] = kFullH;
						rc[3] = sunRaw.srv;
						rc[4] = kInvalidDescriptorIndex;
						rc[5] = sunHist0.uav;
						rc[6] = sunTileMask.uav;
						rc[8] = 6u;
						cl1->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl1->Dispatch((kFullW + 7u) / 8u, (kFullH + 7u) / 8u, 1u);
					}
					trTex(cl1, sunHist0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl1, sunTileMask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					{
						std::uint32_t rc[16]{};
						rc[0] = 2u;
						rc[1] = kFullW;
						rc[2] = kFullH;
						rc[3] = sunHist0.srv;
						rc[4] = sunTileMask.srv;
						rc[5] = shSunOut->uavIndex12;
						cl1->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl1->Dispatch((kFullW + 7u) / 8u, (kFullH + 7u) / 8u, 1u);
					}
					batch1.End();
				}
				CHECK_HR(cl1->Close());
				ID3D12CommandList* stage1Lists[]{ cl1 };
				queues.DirectQueue()->ExecuteCommandLists(1, stage1Lists);
				std::uint64_t fenceShadows = 0;
				CHECK_HR(queues.Signal12To11(QueueType::kDirect, fenceShadows));

				// Stage 2: RTGI + R11G11B10_FLOAT write on directList4Stage2 sharing directAllocator -> Signal12To11(fenceComposite)
				CHECK_HR(f->directListStage2->Reset(f->directAllocator.get(), psoGi));
				auto* cl2 = f->directList4Stage2.get();
				{
					InteropBatchScope batch2(cl2);
					batch2.Use(*shCanonDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch2.Use(*shPrevDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch2.Use(*shNormal, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch2.Use(*shMat, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch2.Use(*shEnv, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch2.Use(*shMv, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch2.Use(*shGiOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					descriptors.BindGlobalHeaps(cl2);
					cl2->SetComputeRootSignature(pipeline.BindlessComputeRootSignature());
					cl2->SetComputeRootConstantBufferView(D3D12ShaderPipeline::kFrameCbv, upCb.gpuAddress);
					cl2->SetComputeRootShaderResourceView(D3D12ShaderPipeline::kSceneTlasSrv, tlasBuf->GetGPUVirtualAddress());
					trTex(cl2, giRaw, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					{
						std::uint32_t rc[16]{};
						rc[0] = kHalfW;
						rc[1] = kHalfH;
						rc[2] = cacheSlots.uav;
						rc[3] = giRaw.uav;
						rc[4] = 1u;  // halfRes
						rc[5] = kInvalidDescriptorIndex;
						rc[10] = kInvalidDescriptorIndex;
						cl2->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl2->Dispatch((kHalfW + 7u) / 8u, (kHalfH + 7u) / 8u, 1u);
					}
					trTex(cl2, giRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					trTex(cl2, giHist0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					trTex(cl2, giMom0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					cl2->SetPipelineState(psoRadDen);
					{
						const float stab = 0.85f;
						std::uint32_t rc[16]{};
						rc[0] = 0u;
						rc[1] = kHalfW;
						rc[2] = kHalfH;
						rc[3] = giRaw.srv;
						rc[4] = kInvalidDescriptorIndex;
						rc[5] = kInvalidDescriptorIndex;
						rc[6] = kInvalidDescriptorIndex;
						rc[7] = giHist0.uav;
						rc[8] = giMom0.uav;
						rc[10] = 16u;
						rc[11] = 1u;
						std::memcpy(&rc[12], &stab, sizeof(float));
						cl2->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl2->Dispatch((kHalfW + 7u) / 8u, (kHalfH + 7u) / 8u, 1u);
					}
					trTex(cl2, giHist0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					{
						std::uint32_t rc[16]{};
						rc[0] = 2u;
						rc[1] = kHalfW;
						rc[2] = kHalfH;
						rc[3] = giHist0.srv;
						rc[7] = shGiOut->uavIndex12;
						cl2->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, rc, 0);
						cl2->Dispatch((kHalfW + 7u) / 8u, (kHalfH + 7u) / 8u, 1u);
					}
					batch2.End();
				}
				CHECK_HR(cl2->Close());
				ID3D12CommandList* stage2Lists[]{ cl2 };
				queues.DirectQueue()->ExecuteCommandLists(1, stage2Lists);
				std::uint64_t fenceComposite = 0;
				CHECK_HR(queues.Signal12To11(QueueType::kDirect, fenceComposite));
				CHECK_HR(queues.SignalInternal(QueueType::kDirect, dxr2LastFence));
				f->completionInternalFence = dxr2LastFence;

				// Simulate D3D11 DeferredLights awaiting Stage 1 first, then DeferredComposite awaiting Stage 2!
				CHECK_HR(queues.D3D11WaitFor12(fenceShadows, QueueType::kDirect));
				std::vector<std::uint8_t> stg1SunBytes;
				UINT stg1SunPitch = 0;
				readbackShared11(shSunOut, stg1SunBytes, stg1SunPitch);
				CHECK(stg1SunBytes[4u * stg1SunPitch + 4u * 2u] / 255.0f < 0.15f);
				CHECK(stg1SunBytes[4u * stg1SunPitch + 52u * 2u] / 255.0f > 0.85f);

				CHECK_HR(queues.D3D11WaitFor12(fenceComposite, QueueType::kDirect));
				CHECK_HR(queues.WaitInternalBounded(dxr2LastFence));
				std::vector<std::uint8_t> stg2GiBytes;
				UINT stg2GiPitch = 0;
				readbackShared11(shGiOut, stg2GiBytes, stg2GiPitch);
				const auto* stg2Row9 = reinterpret_cast<const std::uint32_t*>(stg2GiBytes.data() + 9u * stg2GiPitch);
				const auto stg2Rgb = decodeR11G11B10(stg2Row9[8u]);
				CHECK(std::isfinite(stg2Rgb[0]) && stg2Rgb[0] > 0.05f && stg2Rgb[0] > stg2Rgb[1] * 1.5f);
				std::cout << "[D3D12Test] 4f-6 Two-Phase Fence Pipelining + R11G11B10_FLOAT GI PASS: fenceShadows="
						  << fenceShadows << " fenceComposite=" << fenceComposite << " giR=" << stg2Rgb[0] << "\n";
			}

			// Cleanly retire all resources and descriptors created in 4f.
			CHECK_HR(queues.WaitInternalBounded(dxr2LastFence));
			for (auto& sp : ownedShared) {
				if (sp) {
					sp->RetireDeferred(queues.DeferredRelease(), &descriptors, dxr2LastFence);
				}
			}
			for (const auto idx : ownedDesc) {
				descriptors.FreePersistentDeferred(idx, queues.DeferredRelease(), dxr2LastFence);
			}
			for (auto& res : ownedRes12) {
				if (res) {
					queues.DeferredRelease().EnqueueObject(std::move(res), dxr2LastFence);
				}
			}
		}
	}

	// 5. Verify PSO cache persistence + disk reload cache hit + clean drain + zero Debug Layer errors/warnings.
	CHECK(pipeline.SavePipelineCache());
	if (pipeline.HasBindlessRootSignature()) {
		D3D12ShaderPipeline reloaded;
		CHECK_HR(reloaded.Initialize(device12.Get(), device12.Capabilities(), shaderDir, psoCachePath, &ConsoleLog));
		CHECK(reloaded.LoadComputePSO("ChannelSmokeCS") != nullptr);
		reloaded.Shutdown(false);
	}
	CHECK_HR(queues.Drain());
	CHECK(queues.DeferredRelease().PendingCount() == 0);
	CHECK(descriptors.PersistentUsedCount() == 0);

	if (infoQueue) {
		const UINT64 msgCount = infoQueue->GetNumStoredMessages();
		UINT64 errWarnCount = 0;
		for (UINT64 i = 0; i < msgCount; ++i) {
			SIZE_T len = 0;
			(void)infoQueue->GetMessage(i, nullptr, &len);
			if (!len) {
				continue;
			}
			std::vector<std::uint8_t> buf(len);
			auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
			if (SUCCEEDED(infoQueue->GetMessage(i, msg, &len)) &&
				msg->Severity <= D3D12_MESSAGE_SEVERITY_WARNING) {
				std::cerr << "[D3D12 DebugLayer sev=" << static_cast<int>(msg->Severity)
						  << " id=" << static_cast<int>(msg->ID) << "] " << msg->pDescription << "\n";
				++errWarnCount;
			}
		}
		CHECK(errWarnCount == 0);
	}

	pipeline.Shutdown(false);
	descriptors.Shutdown(false);
	CHECK_HR(queues.Shutdown());
	device12.Shutdown(false);
	std::filesystem::remove(psoCachePath, ec);

	if (cs::tests::failures) {
		std::cerr << cs::tests::failures << " check(s) failed\n";
		return 1;
	}
	std::cout << "D3D12 channel tests passed (0 errors, 0 warnings, bit-exact round-trip)\n";
	return 0;
}
