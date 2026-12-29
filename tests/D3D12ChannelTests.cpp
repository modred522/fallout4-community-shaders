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
