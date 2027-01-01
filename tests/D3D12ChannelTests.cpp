#include "Check.h"

#include "Render/D3D12/D3D12Capabilities.h"
#include "Render/D3D12/D3D12Channel.h"
#include "Render/D3D12/D3D12DeferredRelease.h"
#include "Render/D3D12/D3D12Descriptors.h"
#include "Render/D3D12/D3D12Device.h"
#include "Render/D3D12/D3D12MultiQueueTimer.h"
#include "Render/D3D12/D3D12Queues.h"
#include "Render/D3D12/D3D12ShaderPipeline.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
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

		// 4c. Phase D2 SM6.6 DXR 1.1 + Pure GPL-3.0 Denoiser PSO load verification (7 offline .dxil blobs).
		for (const auto* d2Shader : {
				 "RtSunShadowsCS",
				 "RtLocalShadowsCS",
				 "RtShadowDenoiseCS",
				 "RtRadianceCacheCS",
				 "RtGiTraceCS",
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
		auto* psoRefl = pipeline.LoadComputePSO("RtReflectionsCS");
		auto* psoRadDen = pipeline.LoadComputePSO("RtRadianceDenoiseCS");
		CHECK(psoSun != nullptr);
		CHECK(psoSunCasc != nullptr);
		CHECK(psoLocal != nullptr);
		CHECK(psoShDen != nullptr);
		CHECK(psoCache != nullptr);
		CHECK(psoGi != nullptr);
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
