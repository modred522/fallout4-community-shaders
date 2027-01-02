// SPDX-License-Identifier: GPL-3.0-only
#include "RtDenoiser.h"

#include "Atmosphere.h"
#include "AtmosphereConstants.h"
#include "ImageBasedLighting.h"
#include "Log.h"
#include "LogThrottle.h"
#include "Render/Annotation.h"
#include "Render/CanonicalDepth.h"
#include "Render/D3D12/D3D12Backend.h"
#include "Render/D3D12/D3D12DeferredRelease.h"
#include "Render/D3D12/D3D12Descriptors.h"
#include "Render/D3D12/D3D12ShaderPipeline.h"
#include "Render/D3D12/RayTracingScene.h"
#include "Render/ScopedContextState.h"
#include "TerrainShadows.h"
#include "Utils/CSUtil.h"

#include <RE/P/PlayerCamera.h>

#include <DirectXPackedVector.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>

namespace cs::features::ray_tracing
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.raytracing.denoiser");

		constexpr float kUnitsPerMeter = 70.0f;
		constexpr float kSunAngularTanRadius = 0.004651f;  // tan(0.2665 deg), matches PhysicalShadows
		constexpr std::uint32_t kCacheNumSlots = 262144u;  // 2^18 entries x 64 B = 16.0 MiB
		constexpr std::uint32_t kCacheSlotBytes = 64u;
		constexpr const wchar_t* kDebugBlitCSPath = L"Data\\Shaders\\FO4\\DX12\\RtDebugBlitD3D11CS.hlsl";

		using namespace cs::render::d3d12;

		struct alignas(16) RtFrameCBGpu
		{
			DirectX::XMFLOAT4 ViewToWorld[3];
			DirectX::XMFLOAT4 PrevViewProj[4];
			DirectX::XMFLOAT4 PosAdjust;
			DirectX::XMFLOAT4 PrevPosAdjust;
			DirectX::XMFLOAT4 ProjMulAdd;
			DirectX::XMFLOAT4 DepthParams;
			DirectX::XMFLOAT4 SunDirAndTanRadius;
			DirectX::XMFLOAT4 SunColorAndMaxDist;
			DirectX::XMFLOAT4 SkyZenithAndInInt;
			DirectX::XMFLOAT4 SkyHorizonAndGiDist;
			DirectX::XMFLOAT4 Dalc[3];
			std::uint32_t RenderAndPrevDims[4];
			std::uint32_t FrameAndCounts[4];
			std::uint32_t SceneSrvs[4];
			std::uint32_t GBufferSrvs[4];
			std::uint32_t ExtraSrvs[4];
			std::uint32_t ExtraSrvs2[4];           // x = skyIblSrv, y = prevSceneColorSrv, z = prevSceneColorActiveW, w = prevSceneColorActiveH
			DirectX::XMFLOAT4 CloudTransmittance;  // x = directBeamTrans, y = skyTrans, z = deckShare, w = cloudShadowStrength
		};
		static_assert(sizeof(RtFrameCBGpu) == 400);

		struct SunShadowRC
		{
			std::uint32_t width = 0;
			std::uint32_t height = 0;
			std::uint32_t outRawUav = kInvalidDescriptorIndex;
			std::uint32_t flags = 0;
			std::uint32_t prevTileMaskSrv = kInvalidDescriptorIndex;
			std::uint32_t prevSunHistSrv = kInvalidDescriptorIndex;
			std::uint32_t terraShadowSrv = kInvalidDescriptorIndex;
			std::uint32_t pad0 = 0;
			float terraScaleOffset[4]{};
			float terraZRangeBlur[4]{};
		};
		static_assert(sizeof(SunShadowRC) == 64);

		struct SunCascadeDepthRC
		{
			std::uint32_t dimAndSlices = 0;
			std::uint32_t outDepthUav = kInvalidDescriptorIndex;
			float halfDepth = 18000.0f;
			float centerZ = 0.0f;
			float cascade0[4]{};
			float cascade1[4]{};
			float cascade2[4]{};
		};
		static_assert(sizeof(SunCascadeDepthRC) == 64);

		struct LightGridCellGpu
		{
			std::uint32_t countAndFlags = 0;
			std::uint32_t packedIdx[7]{};
		};
		static_assert(sizeof(LightGridCellGpu) == 32);

		constexpr std::uint32_t kSunCascadeDim = 384u;
		constexpr std::uint32_t kSunCascadeSlices = 3u;
		constexpr float kSunCascadeHalfDepth = 18000.0f;  // 257 m half-depth -> 514 m span (7.8 mm 16-bit depth precision)
		constexpr float kLightGridCellSize = 560.0f;      // 8.0 m cells -> 128 m XY x 64 m Z camera-centered grid
		constexpr std::uint32_t kLightGridMaxPerCell = 14u;

		// Exact branchless Duff 2017 ONB matching HLSL BuildOrthonormalBasis in RtCommon.hlsli!
		void BuildDuffOrthonormalBasis(
			const DirectX::XMFLOAT3& a_n,
			DirectX::XMFLOAT3& a_t,
			DirectX::XMFLOAT3& a_b) noexcept
		{
			const float s = (a_n.z >= 0.0f) ? 1.0f : -1.0f;
			const float a = -1.0f / (s + a_n.z);
			const float c = a_n.x * a_n.y * a;
			a_t = { 1.0f + s * a_n.x * a_n.x * a, s * c, -s * a_n.x };
			a_b = { c, s + a_n.y * a_n.y * a, -a_n.y };
		}

		struct LocalShadowRC
		{
			std::uint32_t mode = 0;  // 0 = trace raw, 1 = tag-matched temporal + 3x3 variance clamp, 2 = geo-normal A-Trous
			std::uint32_t width = 0;
			std::uint32_t height = 0;
			std::uint32_t rawTagsSrvOrUav = kInvalidDescriptorIndex;
			std::uint32_t rawVisSrvOrUav = kInvalidDescriptorIndex;
			std::uint32_t prevTagsSrv = kInvalidDescriptorIndex;
			std::uint32_t prevVisSrv = kInvalidDescriptorIndex;
			std::uint32_t outTagsUav = kInvalidDescriptorIndex;
			std::uint32_t outVisUav = kInvalidDescriptorIndex;
			std::uint32_t stepSize = 1u;
			std::uint32_t reserved1 = 0;
			std::uint32_t flags = 0;
			float lightRadiusUnits = 8.4f;
			std::uint32_t maxHistFrames = 6u;
			std::uint32_t pad0 = 0;
			std::uint32_t pad1 = 0;
		};
		static_assert(sizeof(LocalShadowRC) == 64);

		struct ShadowDenoiseRC
		{
			std::uint32_t mode = 0;
			std::uint32_t width = 0;
			std::uint32_t height = 0;
			std::uint32_t src0Srv = kInvalidDescriptorIndex;
			std::uint32_t src1Srv = kInvalidDescriptorIndex;
			std::uint32_t dst0Uav = kInvalidDescriptorIndex;
			std::uint32_t dst1Uav = kInvalidDescriptorIndex;
			std::uint32_t stepSize = 1u;
			std::uint32_t maxHistFrames = 6u;
			std::uint32_t flags = 0;
			std::uint32_t pad[6]{};
		};
		static_assert(sizeof(ShadowDenoiseRC) == 64);

		struct CacheRC
		{
			std::uint32_t mode = 0;
			std::uint32_t cacheSlotsUav = kInvalidDescriptorIndex;
			std::uint32_t activeListUav = kInvalidDescriptorIndex;
			std::uint32_t counterUav = kInvalidDescriptorIndex;
			std::uint32_t maxRaysPerFrame = 49152u;
			std::uint32_t raysPerCell = 4u;
			std::uint32_t maxHistory = 6u;
			std::uint32_t lightGridSrv = kInvalidDescriptorIndex;
			float gridOriginX = 0.0f;
			float gridOriginY = 0.0f;
			float gridOriginZ = 0.0f;
			float gridInvCellSize = 0.0f;
			std::uint32_t pad[4]{};
		};
		static_assert(sizeof(CacheRC) == 64);

		struct GiTraceRC
		{
			std::uint32_t width = 0;
			std::uint32_t height = 0;
			std::uint32_t cacheSlotsUav = kInvalidDescriptorIndex;
			std::uint32_t outRawUav = kInvalidDescriptorIndex;
			std::uint32_t flags = 0;
			std::uint32_t lightGridSrv = kInvalidDescriptorIndex;
			float gridOriginX = 0.0f;
			float gridOriginY = 0.0f;
			float gridOriginZ = 0.0f;
			float gridInvCellSize = 0.0f;
			std::uint32_t outReservoirUav = kInvalidDescriptorIndex;
			std::uint32_t reservoirStride = 0u;
			std::uint32_t pad[4]{};
		};
		static_assert(sizeof(GiTraceRC) == 64);

		struct RestirGiRC
		{
			std::uint32_t mode = 0;
			std::uint32_t width = 0;
			std::uint32_t height = 0;
			std::uint32_t stride = 0;
			std::uint32_t prevWidth = 0;
			std::uint32_t prevHeight = 0;
			std::uint32_t initReservoirSrv = kInvalidDescriptorIndex;
			std::uint32_t prevReservoirSrv = kInvalidDescriptorIndex;
			std::uint32_t outReservoirUav = kInvalidDescriptorIndex;
			std::uint32_t outRawUav = kInvalidDescriptorIndex;
			std::uint32_t maxTemporalM = 16u;
			std::uint32_t flags = 0;
			std::uint32_t pad[4]{};
		};
		static_assert(sizeof(RestirGiRC) == 64);
		constexpr std::uint32_t kGiReservoirBytes = 32u;

		struct ReflTraceRC
		{
			std::uint32_t width = 0;
			std::uint32_t height = 0;
			std::uint32_t cacheSlotsUav = kInvalidDescriptorIndex;
			std::uint32_t outRawUav = kInvalidDescriptorIndex;
			std::uint32_t outHitDataUav = kInvalidDescriptorIndex;
			std::uint32_t flags = 0;
			float maxRoughness = 0.55f;
			float maxDistUnits = 28000.0f;
			std::uint32_t lightGridSrv = kInvalidDescriptorIndex;
			float gridOriginX = 0.0f;
			float gridOriginY = 0.0f;
			float gridOriginZ = 0.0f;
			float gridInvCellSize = 0.0f;
			float blendWeight = 1.0f;
			std::uint32_t pad[2]{};
		};
		static_assert(sizeof(ReflTraceRC) == 64);

		struct RadianceDenoiseRC
		{
			std::uint32_t mode = 0;
			std::uint32_t width = 0;
			std::uint32_t height = 0;
			std::uint32_t src0Srv = kInvalidDescriptorIndex;
			std::uint32_t src1Srv = kInvalidDescriptorIndex;
			std::uint32_t src2Srv = kInvalidDescriptorIndex;
			std::uint32_t src3Srv = kInvalidDescriptorIndex;
			std::uint32_t dst0Uav = kInvalidDescriptorIndex;
			std::uint32_t dst1Uav = kInvalidDescriptorIndex;
			std::uint32_t stepSize = 1u;
			std::uint32_t maxHistFrames = 18u;
			std::uint32_t flags = 0;
			float temporalStability = 0.90f;
			std::uint32_t pad[3]{};
		};
		static_assert(sizeof(RadianceDenoiseRC) == 64);

		struct alignas(16) DebugBlitCB
		{
			std::uint32_t DstAndSrcDims[4];
			std::uint32_t ModeAndFlags[4];
		};
		static_assert(sizeof(DebugBlitCB) == 32);

		std::uint64_t FormatBytesPerPixel(DXGI_FORMAT a_fmt) noexcept
		{
			switch (a_fmt) {
			case DXGI_FORMAT_R8_UINT:
			case DXGI_FORMAT_R8_UNORM:
				return 1u;
			case DXGI_FORMAT_R8G8_UNORM:
			case DXGI_FORMAT_R16_UNORM:
			case DXGI_FORMAT_R16_FLOAT:
				return 2u;
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R11G11B10_FLOAT:
			case DXGI_FORMAT_R16G16_FLOAT:
			case DXGI_FORMAT_R32_FLOAT:
				return 4u;
			case DXGI_FORMAT_R16G16B16A16_FLOAT:
			case DXGI_FORMAT_R16G16B16A16_UINT:
				return 8u;
			default:
				return 4u;
			}
		}

		// Phase O3-3: Targeted per-resource UAV barriers avoid full-GPU global UAV stalls!
		void EmitTargetedUavBarriers(
			ID3D12GraphicsCommandList* a_list,
			std::initializer_list<ID3D12Resource*> a_resources) noexcept
		{
			D3D12_RESOURCE_BARRIER barriers[8]{};
			UINT count = 0;
			for (auto* res : a_resources) {
				if (res && count < 8u) {
					barriers[count].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
					barriers[count].UAV.pResource = res;
					++count;
				}
			}
			if (count > 0u) {
				a_list->ResourceBarrier(count, barriers);
			}
		}

		// Phase P5-D (C-7): Stack-allocated transition barrier batch collapses ~35 single ResourceBarrier(1) calls into ~10 batched calls!
		struct BarrierBatch
		{
			static constexpr UINT kCap = 12u;
			D3D12_RESOURCE_BARRIER barriers[kCap]{};
			UINT count = 0u;

			void AddRaw(ID3D12Resource* a_res, D3D12_RESOURCE_STATES a_before, D3D12_RESOURCE_STATES a_after) noexcept
			{
				if (!a_res || a_before == a_after || count >= kCap)
					return;
				auto& b = barriers[count++];
				b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
				b.Transition.pResource = a_res;
				b.Transition.StateBefore = a_before;
				b.Transition.StateAfter = a_after;
				b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			}

			template <typename TTracked>
			void Add(TTracked& a_tracked, D3D12_RESOURCE_STATES a_target) noexcept
			{
				if (!a_tracked.resource || a_tracked.state == a_target)
					return;
				AddRaw(a_tracked.resource.get(), a_tracked.state, a_target);
				a_tracked.state = a_target;
			}

			void Flush(ID3D12GraphicsCommandList* a_list) noexcept
			{
				if (count > 0u) {
					a_list->ResourceBarrier(count, barriers);
					count = 0u;
				}
			}
		};

		DirectX::XMFLOAT3 EvaluateDalcLinearCpu(const DirectX::XMFLOAT4 (&a_dalc)[3], float a_nx, float a_ny, float a_nz) noexcept
		{
			auto evalRow = [&](const DirectX::XMFLOAT4& row) noexcept -> float {
				const float v = (std::max)(0.0f, row.x * a_nx + row.y * a_ny + row.z * a_nz + row.w);
				return std::pow(v, 2.2f);
			};
			return { evalRow(a_dalc[0]), evalRow(a_dalc[1]), evalRow(a_dalc[2]) };
		}

		std::uint64_t SharedTextureBytes(const std::unique_ptr<SharedChannelTexture>& a_tex) noexcept
		{
			if (!a_tex || !a_tex->resource12)
				return 0u;
			return static_cast<std::uint64_t>(a_tex->desc11.Width) *
			       static_cast<std::uint64_t>(a_tex->desc11.Height) *
			       static_cast<std::uint64_t>((std::max)(a_tex->desc11.ArraySize, 1u)) *
			       FormatBytesPerPixel(a_tex->desc11.Format);
		}
	}  // namespace

	void RtDenoiser::PrivateTexture::Transition(ID3D12GraphicsCommandList* a_list, D3D12_RESOURCE_STATES a_target) noexcept
	{
		if (!resource || state == a_target)
			return;
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = resource.get();
		b.Transition.StateBefore = state;
		b.Transition.StateAfter = a_target;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		a_list->ResourceBarrier(1, &b);
		state = a_target;
	}

	void RtDenoiser::PrivateBuffer::Transition(ID3D12GraphicsCommandList* a_list, D3D12_RESOURCE_STATES a_target) noexcept
	{
		if (!resource || state == a_target)
			return;
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = resource.get();
		b.Transition.StateBefore = state;
		b.Transition.StateAfter = a_target;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		a_list->ResourceBarrier(1, &b);
		state = a_target;
	}

	RtDenoiser::~RtDenoiser()
	{
		Shutdown(false);
	}

	bool RtDenoiser::LoadPipelines(bool a_preferRuntimeDxc, std::string* a_error) noexcept
	{
		if (!_backend || !_backend->IsReady())
			return false;
		auto& pipe = _backend->ShaderPipeline();
		auto* sunPso = pipe.LoadComputePSO("RtSunShadowsCS", a_preferRuntimeDxc);
		auto* sunCascPso = pipe.LoadComputePSO("RtSunCascadeDepthCS", a_preferRuntimeDxc);
		auto* locPso = pipe.LoadComputePSO("RtLocalShadowsCS", a_preferRuntimeDxc);
		auto* shDenPso = pipe.LoadComputePSO("RtShadowDenoiseCS", a_preferRuntimeDxc);
		auto* cachePso = pipe.LoadComputePSO("RtRadianceCacheCS", a_preferRuntimeDxc);
		auto* giPso = pipe.LoadComputePSO("RtGiTraceCS", a_preferRuntimeDxc);
		auto* restirPso = pipe.LoadComputePSO("RtRestirGiCS", a_preferRuntimeDxc);
		auto* reflPso = pipe.LoadComputePSO("RtReflectionsCS", a_preferRuntimeDxc);
		auto* radDenPso = pipe.LoadComputePSO("RtRadianceDenoiseCS", a_preferRuntimeDxc);

		if (!sunPso || !locPso || !shDenPso || !cachePso || !giPso || !reflPso || !radDenPso) {
			if (a_error) {
				*a_error = std::format(
					"Failed loading D2 DX12 PSOs (sun={} local={} shDen={} cache={} gi={} restir={} refl={} radDen={})",
					sunPso != nullptr, locPso != nullptr, shDenPso != nullptr,
					cachePso != nullptr, giPso != nullptr, restirPso != nullptr, reflPso != nullptr, radDenPso != nullptr);
			}
			return false;
		}
		_sunTracePso = sunPso;
		_sunCascadeDepthPso = sunCascPso;
		_localTracePso = locPso;
		_shadowDenoisePso = shDenPso;
		_radianceCachePso = cachePso;
		_giTracePso = giPso;
		_restirGiPso = restirPso;
		_reflTracePso = reflPso;
		_radianceDenoisePso = radDenPso;
		return true;
	}

	bool RtDenoiser::CompileDebugBlitD3D11(std::string* a_error) noexcept
	{
		auto cs = cs::util::CompileShaderAs<ID3D11ComputeShader>(kDebugBlitCSPath, {}, "main");
		auto ds = cs::util::CompileShaderAs<ID3D11ComputeShader>(kDebugBlitCSPath, {}, "CS_DownsamplePrevSceneColor");
		if (!cs || !ds) {
			if (a_error)
				*a_error = "RtDebugBlitD3D11CS compilation failed";
			return false;
		}
		cs::render::annotation::SetName(cs.get(), "RayTracing/DebugBlitD3D11.CS");
		cs::render::annotation::SetName(ds.get(), "RayTracing/DownsamplePrevSceneColor.CS");
		_debugBlitCS = std::move(cs);
		_downsamplePrevColorCS = std::move(ds);
		return true;
	}

	bool RtDenoiser::Initialize(render::D3D12Backend& a_backend) noexcept
	{
		if (_initialized && _backend == &a_backend)
			return true;
		Shutdown(false);

		if (!a_backend.IsReady() || !a_backend.Capabilities().HasDxr11())
			return false;

		_backend = &a_backend;
		std::string err;
		if (!LoadPipelines(false, &err)) {
			L->error("RtDenoiser Initialize failed: {}", err);
			Shutdown(false);
			return false;
		}
		(void)CompileDebugBlitD3D11(nullptr);

		auto* dev11 = _backend->GetD3D11Device();
		auto* dev12 = _backend->GetD3D12Device();
		if (dev11) {
			D3D11_BUFFER_DESC cbDesc{};
			cbDesc.ByteWidth = sizeof(DebugBlitCB);
			cbDesc.Usage = D3D11_USAGE_DYNAMIC;
			cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			(void)dev11->CreateBuffer(&cbDesc, nullptr, _debugBlitCB.put());
		}

		// Create tiny 4-byte zero upload buffer for resetting the Radiance Cache active counter each frame.
		const D3D12_HEAP_PROPERTIES uploadHeap{ D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
		D3D12_RESOURCE_DESC zeroDesc{};
		zeroDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		zeroDesc.Width = 256;
		zeroDesc.Height = 1;
		zeroDesc.DepthOrArraySize = 1;
		zeroDesc.MipLevels = 1;
		zeroDesc.SampleDesc.Count = 1;
		zeroDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		if (SUCCEEDED(dev12->CreateCommittedResource(
				&uploadHeap, D3D12_HEAP_FLAG_NONE, &zeroDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
				IID_PPV_ARGS(_zeroCounterUpload.put())))) {
			void* mapped = nullptr;
			const D3D12_RANGE r{ 0, 0 };
			if (SUCCEEDED(_zeroCounterUpload->Map(0, &r, &mapped)) && mapped) {
				std::memset(mapped, 0, 256);
				_zeroCounterUpload->Unmap(0, nullptr);
			}
			SetD3D12ObjectName(_zeroCounterUpload.get(), "RT/ZeroCounterUpload");
		}

		// Create 3-frame mapped upload buffers for world lights (512 x 80 B) + cones (512 x 32 B) +
		// O3-2 16x16x8 3D light grid (2048 x 32 B = 64 KiB) = 120 KiB/slot.
		constexpr std::uint32_t kLightBytes = kMaxUploadedLights * sizeof(light_limit_fix::LightData);
		constexpr std::uint32_t kConeOffset = ((kLightBytes + 255u) & ~255u);
		constexpr std::uint32_t kConeBytes = kMaxUploadedLights * sizeof(light_limit_fix::ConeData);
		constexpr std::uint32_t kGridOffset = ((kConeOffset + kConeBytes + 255u) & ~255u);
		constexpr std::uint32_t kGridBytes = kLightGridCellCount * sizeof(LightGridCellGpu);
		constexpr std::uint32_t kTotalSlotBytes = kGridOffset + kGridBytes;
		static_assert(sizeof(light_limit_fix::LightData) == 80);
		static_assert(sizeof(light_limit_fix::ConeData) == 32);
		static_assert((kGridOffset % sizeof(LightGridCellGpu)) == 0u);

		for (std::uint32_t i = 0; i < kFramesInFlight; ++i) {
			D3D12_RESOURCE_DESC ld = zeroDesc;
			ld.Width = kTotalSlotBytes;
			if (FAILED(dev12->CreateCommittedResource(
					&uploadHeap, D3D12_HEAP_FLAG_NONE, &ld, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
					IID_PPV_ARGS(_lightUploadBuf[i].put())))) {
				Shutdown(false);
				return false;
			}
			SetD3D12ObjectName(_lightUploadBuf[i].get(), std::format("RT/WorldLightUpload[{}]", i));
			void* mapped = nullptr;
			const D3D12_RANGE r{ 0, 0 };
			if (FAILED(_lightUploadBuf[i]->Map(0, &r, &mapped)) || !mapped) {
				Shutdown(false);
				return false;
			}
			_lightUploadPtr[i] = static_cast<std::uint8_t*>(mapped);

			const auto lAlloc = _backend->Descriptors().AllocatePersistent();
			const auto cAlloc = _backend->Descriptors().AllocatePersistent();
			const auto gAlloc = _backend->Descriptors().AllocatePersistent();
			if (!lAlloc.Valid() || !cAlloc.Valid() || !gAlloc.Valid()) {
				Shutdown(false);
				return false;
			}
			_lightUploadSrv[i] = lAlloc.index;
			_coneUploadSrv[i] = cAlloc.index;
			_lightGridSrv[i] = gAlloc.index;

			D3D12_SHADER_RESOURCE_VIEW_DESC lSrv{};
			lSrv.Format = DXGI_FORMAT_UNKNOWN;
			lSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			lSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			lSrv.Buffer.FirstElement = 0;
			lSrv.Buffer.NumElements = kMaxUploadedLights;
			lSrv.Buffer.StructureByteStride = sizeof(light_limit_fix::LightData);
			dev12->CreateShaderResourceView(_lightUploadBuf[i].get(), &lSrv, lAlloc.cpu);

			D3D12_SHADER_RESOURCE_VIEW_DESC cSrv{};
			cSrv.Format = DXGI_FORMAT_UNKNOWN;
			cSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			cSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			cSrv.Buffer.FirstElement = kConeOffset / sizeof(light_limit_fix::ConeData);
			cSrv.Buffer.NumElements = kMaxUploadedLights;
			cSrv.Buffer.StructureByteStride = sizeof(light_limit_fix::ConeData);
			dev12->CreateShaderResourceView(_lightUploadBuf[i].get(), &cSrv, cAlloc.cpu);

			D3D12_SHADER_RESOURCE_VIEW_DESC gSrv{};
			gSrv.Format = DXGI_FORMAT_UNKNOWN;
			gSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			gSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			gSrv.Buffer.FirstElement = kGridOffset / sizeof(LightGridCellGpu);
			gSrv.Buffer.NumElements = kLightGridCellCount;
			gSrv.Buffer.StructureByteStride = sizeof(LightGridCellGpu);
			dev12->CreateShaderResourceView(_lightUploadBuf[i].get(), &gSrv, gAlloc.cpu);
		}

		_initialized = true;
		_resetPending = true;
		_prevDepthValid = false;
		L->info("RtDenoiser initialized (9 SM6.6 DXR 2.0/Denoise PSOs ready, SunCascadeDepth={}, ReSTIR_GI={}, 0 MiB allocated until active).",
			_sunCascadeDepthPso != nullptr, _restirGiPso != nullptr);
		return true;
	}

	bool RtDenoiser::ReloadShaders(std::string* a_error) noexcept
	{
		if (!_initialized || !_backend || !_backend->IsReady())
			return false;
		_backend->ShaderPipeline().ClearCachedPipelines();
		const bool ok12 = LoadPipelines(true, a_error);
		const bool ok11 = CompileDebugBlitD3D11(a_error);
		_resetPending = true;
		return ok12 && ok11;
	}

	void RtDenoiser::RetirePrivateTexture(PrivateTexture& a_tex, bool a_abandonOnFault) noexcept
	{
		if (!_backend) {
			a_tex = {};
			return;
		}
		if (a_abandonOnFault) {
			if (a_tex.resource)
				render::D3D12Backend::AbandonOnFault(a_tex.resource.detach());
		} else {
			const auto fence = _backend->NextRetireFenceValue();
			if (a_tex.resource)
				_backend->DeferredRelease().EnqueueObject(a_tex.resource.get(), fence);
			if (a_tex.srv != kInvalidDescriptorIndex)
				_backend->Descriptors().FreePersistentDeferred(a_tex.srv, _backend->DeferredRelease(), fence);
			if (a_tex.uav != kInvalidDescriptorIndex)
				_backend->Descriptors().FreePersistentDeferred(a_tex.uav, _backend->DeferredRelease(), fence);
		}
		a_tex = {};
	}

	void RtDenoiser::RetireSharedTexture(std::unique_ptr<SharedChannelTexture>& a_tex, bool a_abandonOnFault) noexcept
	{
		if (!a_tex)
			return;
		if (!_backend || a_abandonOnFault) {
			if (a_abandonOnFault)
				render::D3D12Backend::AbandonOnFault(a_tex);
			a_tex.reset();
			return;
		}
		a_tex->RetireDeferred(_backend->DeferredRelease(), &_backend->Descriptors(), _backend->NextRetireFenceValue());
		a_tex.reset();
	}

	void RtDenoiser::RetirePrivateBuffer(PrivateBuffer& a_buf, bool a_abandonOnFault) noexcept
	{
		if (!_backend) {
			a_buf = {};
			return;
		}
		if (a_abandonOnFault) {
			if (a_buf.resource)
				render::D3D12Backend::AbandonOnFault(a_buf.resource.detach());
		} else {
			const auto fence = _backend->NextRetireFenceValue();
			if (a_buf.resource)
				_backend->DeferredRelease().EnqueueObject(a_buf.resource.get(), fence);
			if (a_buf.srv != kInvalidDescriptorIndex)
				_backend->Descriptors().FreePersistentDeferred(a_buf.srv, _backend->DeferredRelease(), fence);
			if (a_buf.uav != kInvalidDescriptorIndex)
				_backend->Descriptors().FreePersistentDeferred(a_buf.uav, _backend->DeferredRelease(), fence);
		}
		a_buf = {};
	}

	void RtDenoiser::Shutdown(bool a_abandonOnFault) noexcept
	{
		const bool abandon = a_abandonOnFault || !_backend || !_backend->IsReady() || _backend->IsFaulted();
		RetirePrivateTexture(_prevCanonDepth, abandon);
		RetireSharedTexture(_sharedSunMask, abandon);
		RetireSharedTexture(_sharedSunCascades, abandon);
		_sunCascValid = false;
		_sunOvercastClean = false;
		_sunOvercastW = 0;
		_sunOvercastH = 0;
		_sunOvercastHalf = false;
		RetireSharedTexture(_adoptedTerraShadow, abandon);
		_adoptedTerraShadowRes11 = nullptr;
		RetirePrivateTexture(_sunRaw, abandon);
		RetirePrivateTexture(_sunHist[0], abandon);
		RetirePrivateTexture(_sunHist[1], abandon);
		RetirePrivateTexture(_sunPing, abandon);
		RetirePrivateTexture(_sunPing2, abandon);
		RetirePrivateTexture(_sunTileMask, abandon);

		for (auto& t : _sharedLocalTags) RetireSharedTexture(t, abandon);
		for (auto& v : _sharedLocalVis) RetireSharedTexture(v, abandon);
		RetirePrivateTexture(_localRawTags, abandon);
		RetirePrivateTexture(_localRawVis, abandon);
		RetirePrivateTexture(_localPingVis, abandon);

		RetireSharedTexture(_sharedSkyIbl, abandon);
		RetireSharedTexture(_sharedPrevSceneColor, abandon);
		_skyIblValid = false;
		_cloudOccStaging[0] = nullptr;
		_cloudOccStaging[1] = nullptr;
		_cloudOccInFlight = { false, false };
		_cloudOccWriteSlot = 0u;
		_volCloudOccCenter = 0.0f;
		_volCloudOccMin5x5 = 0.0f;
		_volCloudOccValid = false;
		_prevSceneColorValid = false;
		_prevSceneColorW = 0;
		_prevSceneColorH = 0;
		_rtTargetW = 0;
		_rtTargetH = 0;
		_rtShrinkFrames = 0;

		RetirePrivateBuffer(_cacheSlots, abandon);
		RetirePrivateBuffer(_cacheActiveList, abandon);
		RetirePrivateBuffer(_cacheCounter, abandon);

		RetireSharedTexture(_sharedGiOut, abandon);
		RetirePrivateTexture(_giRaw, abandon);
		RetirePrivateTexture(_giHist[0], abandon);
		RetirePrivateTexture(_giHist[1], abandon);
		RetirePrivateTexture(_giMom[0], abandon);
		RetirePrivateTexture(_giMom[1], abandon);
		RetirePrivateBuffer(_giReservoirs[0], abandon);
		RetirePrivateBuffer(_giReservoirs[1], abandon);
		_giResStride = 0;
		_prevGiActW = 0;
		_prevGiActH = 0;
		_giResValid = false;

		RetireSharedTexture(_sharedReflOut, abandon);
		RetirePrivateTexture(_reflRaw, abandon);
		RetirePrivateTexture(_reflHit, abandon);
		RetirePrivateTexture(_reflHist[0], abandon);
		RetirePrivateTexture(_reflHist[1], abandon);
		RetirePrivateTexture(_reflMom[0], abandon);
		RetirePrivateTexture(_reflMom[1], abandon);

		RetirePrivateTexture(_radiancePing, abandon);
		RetirePrivateTexture(_radiancePing2, abandon);
		RetirePrivateTexture(_radianceMomPing, abandon);
		RetirePrivateTexture(_radianceMomPing2, abandon);

		if (_backend) {
			const auto fence = !abandon ? _backend->NextRetireFenceValue() : 0ull;
			if (_canonDepthSrv != kInvalidDescriptorIndex) {
				if (!abandon)
					_backend->Descriptors().FreePersistentDeferred(_canonDepthSrv, _backend->DeferredRelease(), fence);
				_canonDepthSrv = kInvalidDescriptorIndex;
			}
			for (std::uint32_t i = 0; i < kFramesInFlight; ++i) {
				if (_lightUploadBuf[i]) {
					if (abandon)
						render::D3D12Backend::AbandonOnFault(_lightUploadBuf[i].detach());
					else
						_backend->DeferredRelease().EnqueueObject(_lightUploadBuf[i].get(), fence);
					_lightUploadBuf[i] = nullptr;
				}
				_lightUploadPtr[i] = nullptr;
				if (_lightUploadSrv[i] != kInvalidDescriptorIndex) {
					if (!abandon)
						_backend->Descriptors().FreePersistentDeferred(_lightUploadSrv[i], _backend->DeferredRelease(), fence);
					_lightUploadSrv[i] = kInvalidDescriptorIndex;
				}
				if (_coneUploadSrv[i] != kInvalidDescriptorIndex) {
					if (!abandon)
						_backend->Descriptors().FreePersistentDeferred(_coneUploadSrv[i], _backend->DeferredRelease(), fence);
					_coneUploadSrv[i] = kInvalidDescriptorIndex;
				}
				if (_lightGridSrv[i] != kInvalidDescriptorIndex) {
					if (!abandon)
						_backend->Descriptors().FreePersistentDeferred(_lightGridSrv[i], _backend->DeferredRelease(), fence);
					_lightGridSrv[i] = kInvalidDescriptorIndex;
				}
			}
			if (_zeroCounterUpload) {
				if (abandon)
					render::D3D12Backend::AbandonOnFault(_zeroCounterUpload.detach());
				else
					_backend->DeferredRelease().EnqueueObject(_zeroCounterUpload.get(), fence);
				_zeroCounterUpload = nullptr;
			}
		}

		if (_cachedCanonDepthRes) {
			if (abandon)
				render::D3D12Backend::AbandonOnFault(_cachedCanonDepthRes.detach());
			else if (_backend)
				_backend->DeferredRelease().EnqueueObject(_cachedCanonDepthRes.get(), _backend->NextRetireFenceValue());
			_cachedCanonDepthRes = nullptr;
		}
		_debugBlitCS = nullptr;
		_downsamplePrevColorCS = nullptr;
		_debugBlitCB = nullptr;
		_debugTempUav = nullptr;
		_debugTempTex = nullptr;
		_sunTracePso = nullptr;
		_sunCascadeDepthPso = nullptr;
		_localTracePso = nullptr;
		_shadowDenoisePso = nullptr;
		_radianceCachePso = nullptr;
		_giTracePso = nullptr;
		_restirGiPso = nullptr;
		_reflTracePso = nullptr;
		_radianceDenoisePso = nullptr;
		_initialized = false;
		_prevDepthValid = false;
		_backend = nullptr;
	}

	bool RtDenoiser::CreatePrivateTexture(
		PrivateTexture& a_out,
		std::uint32_t a_w,
		std::uint32_t a_h,
		DXGI_FORMAT a_format,
		std::string_view a_name) noexcept
	{
		if (a_out.Valid() && a_out.width == a_w && a_out.height == a_h && a_out.format == a_format)
			return true;
		RetirePrivateTexture(a_out, false);
		if (!_backend || a_w == 0u || a_h == 0u)
			return false;

		auto* dev12 = _backend->GetD3D12Device();
		const D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		desc.Width = a_w;
		desc.Height = a_h;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.Format = a_format;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

		winrt::com_ptr<ID3D12Resource> res;
		if (FAILED(dev12->CreateCommittedResource(
				&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(res.put())))) {
			return false;
		}
		SetD3D12ObjectName(res.get(), a_name);

		const auto srvAlloc = _backend->Descriptors().AllocatePersistent();
		const auto uavAlloc = _backend->Descriptors().AllocatePersistent();
		if (!srvAlloc.Valid() || !uavAlloc.Valid()) {
			if (srvAlloc.Valid())
				_backend->Descriptors().FreePersistent(srvAlloc.index);
			if (uavAlloc.Valid())
				_backend->Descriptors().FreePersistent(uavAlloc.index);
			return false;
		}

		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = a_format;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MipLevels = 1;
		dev12->CreateShaderResourceView(res.get(), &srvDesc, srvAlloc.cpu);

		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = a_format;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		dev12->CreateUnorderedAccessView(res.get(), nullptr, &uavDesc, uavAlloc.cpu);

		a_out.resource = std::move(res);
		a_out.state = D3D12_RESOURCE_STATE_COMMON;
		a_out.srv = srvAlloc.index;
		a_out.uav = uavAlloc.index;
		a_out.width = a_w;
		a_out.height = a_h;
		a_out.format = a_format;
		a_out.bytes = static_cast<std::uint64_t>(a_w) * static_cast<std::uint64_t>(a_h) * FormatBytesPerPixel(a_format);
		return true;
	}

	bool RtDenoiser::CreatePrivateBuffer(
		PrivateBuffer& a_out,
		std::uint64_t a_bytes,
		std::uint32_t a_structStride,
		std::string_view a_name,
		bool a_createSrv) noexcept
	{
		if (a_out.Valid() && a_out.bytes == a_bytes && (!a_createSrv || a_out.srv != kInvalidDescriptorIndex))
			return true;
		RetirePrivateBuffer(a_out, false);
		if (!_backend || a_bytes == 0u)
			return false;

		auto* dev12 = _backend->GetD3D12Device();
		const D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = (a_bytes + 255ull) & ~255ull;
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

		winrt::com_ptr<ID3D12Resource> res;
		if (FAILED(dev12->CreateCommittedResource(
				&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(res.put())))) {
			return false;
		}
		SetD3D12ObjectName(res.get(), a_name);

		const auto uavAlloc = _backend->Descriptors().AllocatePersistent();
		if (!uavAlloc.Valid())
			return false;

		std::uint32_t srvIdx = kInvalidDescriptorIndex;
		if (a_createSrv) {
			const auto srvAlloc = _backend->Descriptors().AllocatePersistent();
			if (!srvAlloc.Valid()) {
				_backend->Descriptors().FreePersistent(uavAlloc.index);
				return false;
			}
			D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			if (a_structStride == 0u) {
				srvDesc.Format = DXGI_FORMAT_R32_TYPELESS;
				srvDesc.Buffer.NumElements = static_cast<UINT>(desc.Width / 4u);
				srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
			} else {
				srvDesc.Format = DXGI_FORMAT_UNKNOWN;
				srvDesc.Buffer.NumElements = static_cast<UINT>(a_bytes / a_structStride);
				srvDesc.Buffer.StructureByteStride = a_structStride;
			}
			dev12->CreateShaderResourceView(res.get(), &srvDesc, srvAlloc.cpu);
			srvIdx = srvAlloc.index;
		}

		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		if (a_structStride == 0u) {
			// Raw ByteAddressBuffer
			uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
			uavDesc.Buffer.NumElements = static_cast<UINT>(desc.Width / 4u);
			uavDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		} else {
			uavDesc.Format = DXGI_FORMAT_UNKNOWN;
			uavDesc.Buffer.NumElements = static_cast<UINT>(a_bytes / a_structStride);
			uavDesc.Buffer.StructureByteStride = a_structStride;
		}
		dev12->CreateUnorderedAccessView(res.get(), nullptr, &uavDesc, uavAlloc.cpu);

		a_out.resource = std::move(res);
		a_out.state = D3D12_RESOURCE_STATE_COMMON;
		a_out.srv = srvIdx;
		a_out.uav = uavAlloc.index;
		a_out.bytes = a_bytes;
		return true;
	}

	void RtDenoiser::RefreshCanonicalDepthSrv12() noexcept
	{
		if (!_backend)
			return;
		auto* res12 = render::GetCanonicalSceneDepthResource12();
		if (res12 == _cachedCanonDepthRes.get())
			return;
		const auto retire = _backend->NextRetireFenceValue();
		if (_cachedCanonDepthRes) {
			_backend->DeferredRelease().EnqueueObject(_cachedCanonDepthRes.get(), retire);
			_cachedCanonDepthRes = nullptr;
		}
		if (_canonDepthSrv != kInvalidDescriptorIndex) {
			_backend->Descriptors().FreePersistentDeferred(_canonDepthSrv, _backend->DeferredRelease(), retire);
			_canonDepthSrv = kInvalidDescriptorIndex;
		}
		if (!res12)
			return;
		const auto alloc = _backend->Descriptors().AllocatePersistent();
		if (!alloc.Valid())
			return;
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = DXGI_FORMAT_R32_FLOAT;
		srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Texture2D.MipLevels = 1;
		_backend->GetD3D12Device()->CreateShaderResourceView(res12, &srv, alloc.cpu);
		_cachedCanonDepthRes.copy_from(res12);
		_canonDepthSrv = alloc.index;
	}

	void RtDenoiser::EnsurePrevDepthResources(std::uint32_t a_allocW, std::uint32_t a_allocH) noexcept
	{
		if (_prevCanonDepth.Valid() && _prevCanonDepth.width == a_allocW && _prevCanonDepth.height == a_allocH)
			return;
		_prevDepthValid = false;
		(void)CreatePrivateTexture(_prevCanonDepth, a_allocW, a_allocH, DXGI_FORMAT_R32_FLOAT, "RT/PrevCanonDepth");
	}

	void RtDenoiser::EnsureSunResources(bool a_needed, std::uint32_t a_w, std::uint32_t a_h) noexcept
	{
		if (!a_needed) {
			RetireSharedTexture(_sharedSunMask, false);
			RetirePrivateTexture(_sunRaw, false);
			RetirePrivateTexture(_sunHist[0], false);
			RetirePrivateTexture(_sunHist[1], false);
			RetirePrivateTexture(_sunPing, false);
			RetirePrivateTexture(_sunPing2, false);
			RetirePrivateTexture(_sunTileMask, false);
			return;
		}
		if (!_sharedSunMask || _sharedSunMask->desc11.Width != a_w || _sharedSunMask->desc11.Height != a_h) {
			RetireSharedTexture(_sharedSunMask, false);
			D3D11_TEXTURE2D_DESC d{};
			d.Width = a_w;
			d.Height = a_h;
			d.MipLevels = 1;
			d.ArraySize = 1;
			d.Format = DXGI_FORMAT_R8G8_UNORM;
			d.SampleDesc.Count = 1;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			_sharedSunMask = _backend->CreateSharedChannelTexture(d, "RT/SharedSunMask", SharedOrigin::kD3D11, true);
			_resetPending = true;
		}
		(void)CreatePrivateTexture(_sunRaw, a_w, a_h, DXGI_FORMAT_R16G16_FLOAT, "RT/SunRaw");
		(void)CreatePrivateTexture(_sunHist[0], a_w, a_h, DXGI_FORMAT_R8G8B8A8_UNORM, "RT/SunHist0");
		(void)CreatePrivateTexture(_sunHist[1], a_w, a_h, DXGI_FORMAT_R8G8B8A8_UNORM, "RT/SunHist1");
		(void)CreatePrivateTexture(_sunPing, a_w, a_h, DXGI_FORMAT_R8G8B8A8_UNORM, "RT/SunPing");
		(void)CreatePrivateTexture(_sunPing2, a_w, a_h, DXGI_FORMAT_R8G8B8A8_UNORM, "RT/SunPing2");
		(void)CreatePrivateTexture(_sunTileMask, (a_w + 7u) / 8u, (a_h + 7u) / 8u, DXGI_FORMAT_R8_UINT, "RT/SunTileMask");
	}

	void RtDenoiser::EnsureSunCascadeResources(bool a_needed) noexcept
	{
		if (!a_needed) {
			RetireSharedTexture(_sharedSunCascades, false);
			_sunCascValid = false;
			return;
		}
		if (!_sharedSunCascades || _sharedSunCascades->desc11.Width != kSunCascadeDim ||
			_sharedSunCascades->desc11.Height != kSunCascadeDim || _sharedSunCascades->desc11.ArraySize != kSunCascadeSlices) {
			RetireSharedTexture(_sharedSunCascades, false);
			D3D11_TEXTURE2D_DESC d{};
			d.Width = kSunCascadeDim;
			d.Height = kSunCascadeDim;
			d.MipLevels = 1;
			d.ArraySize = kSunCascadeSlices;
			d.Format = DXGI_FORMAT_R16_UNORM;
			d.SampleDesc.Count = 1;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			_sharedSunCascades = _backend->CreateSharedChannelTexture(d, "RT/SharedSunCascades", SharedOrigin::kD3D11, true);
			_sunCascValid = false;
		}
	}

	void RtDenoiser::RefreshTerrainShadowAdoption() noexcept
	{
		if (!_backend)
			return;
		auto* ts = TerrainShadows::GetSingleton();
		auto* srv = ts ? ts->GetShadowHeightSRV() : nullptr;
		if (!srv) {
			if (_adoptedTerraShadow) {
				RetireSharedTexture(_adoptedTerraShadow, false);
				_adoptedTerraShadowRes11 = nullptr;
			}
			return;
		}
		winrt::com_ptr<ID3D11Resource> res;
		srv->GetResource(res.put());
		auto tex11 = res.try_as<ID3D11Texture2D>();
		if (!tex11) {
			return;
		}
		if (tex11.get() == _adoptedTerraShadowRes11 && _adoptedTerraShadow &&
			_adoptedTerraShadow->resource12 && _adoptedTerraShadow->srvIndex12 != kInvalidDescriptorIndex) {
			return;
		}
		RetireSharedTexture(_adoptedTerraShadow, false);
		_adoptedTerraShadowRes11 = tex11.get();
		_adoptedTerraShadow = SharedChannelTexture::AdoptD3D11(
			_backend->GetD3D11Device(),
			_backend->GetD3D12Device(),
			tex11.get(),
			"RT/AdoptedTerrainShadows",
			&_backend->Descriptors());
	}

	void RtDenoiser::EnsureLocalResources(bool a_needed, std::uint32_t a_w, std::uint32_t a_h) noexcept
	{
		if (!a_needed) {
			for (auto& t : _sharedLocalTags) RetireSharedTexture(t, false);
			for (auto& v : _sharedLocalVis) RetireSharedTexture(v, false);
			RetirePrivateTexture(_localRawTags, false);
			RetirePrivateTexture(_localRawVis, false);
			RetirePrivateTexture(_localPingVis, false);
			return;
		}
		for (std::uint32_t i = 0; i < 2u; ++i) {
			if (!_sharedLocalTags[i] || _sharedLocalTags[i]->desc11.Width != a_w || _sharedLocalTags[i]->desc11.Height != a_h) {
				RetireSharedTexture(_sharedLocalTags[i], false);
				D3D11_TEXTURE2D_DESC d{};
				d.Width = a_w;
				d.Height = a_h;
				d.MipLevels = 1;
				d.ArraySize = 1;
				d.Format = DXGI_FORMAT_R16G16B16A16_UINT;
				d.SampleDesc.Count = 1;
				d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				_sharedLocalTags[i] = _backend->CreateSharedChannelTexture(
					d, std::format("RT/SharedLocalTags[{}]", i), SharedOrigin::kD3D11, true);
				_resetPending = true;
			}
			if (!_sharedLocalVis[i] || _sharedLocalVis[i]->desc11.Width != a_w || _sharedLocalVis[i]->desc11.Height != a_h) {
				RetireSharedTexture(_sharedLocalVis[i], false);
				D3D11_TEXTURE2D_DESC d{};
				d.Width = a_w;
				d.Height = a_h;
				d.MipLevels = 1;
				d.ArraySize = 1;
				d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
				d.SampleDesc.Count = 1;
				d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				_sharedLocalVis[i] = _backend->CreateSharedChannelTexture(
					d, std::format("RT/SharedLocalVis[{}]", i), SharedOrigin::kD3D11, true);
				_resetPending = true;
			}
		}
		(void)CreatePrivateTexture(_localRawTags, a_w, a_h, DXGI_FORMAT_R16G16B16A16_UINT, "RT/LocalRawTags");
		(void)CreatePrivateTexture(_localRawVis, a_w, a_h, DXGI_FORMAT_R8G8B8A8_UNORM, "RT/LocalRawVis");
		(void)CreatePrivateTexture(_localPingVis, a_w, a_h, DXGI_FORMAT_R8G8B8A8_UNORM, "RT/LocalPingVis");
	}

	void RtDenoiser::EnsureCacheResources(bool a_needed) noexcept
	{
		if (!a_needed) {
			RetirePrivateBuffer(_cacheSlots, false);
			RetirePrivateBuffer(_cacheActiveList, false);
			RetirePrivateBuffer(_cacheCounter, false);
			return;
		}
		const bool newlyCreated = !_cacheSlots.Valid();
		(void)CreatePrivateBuffer(_cacheSlots, static_cast<std::uint64_t>(kCacheNumSlots) * kCacheSlotBytes, kCacheSlotBytes, "RT/RadianceCacheSlots");
		(void)CreatePrivateBuffer(_cacheActiveList, static_cast<std::uint64_t>(kCacheNumSlots) * 4u, 4u, "RT/RadianceCacheActiveList");
		(void)CreatePrivateBuffer(_cacheCounter, 256u, 0u, "RT/RadianceCacheCounter");
		if (newlyCreated) {
			_resetPending = true;
		}
	}

	void RtDenoiser::EnsureGiResources(bool a_needed, bool a_needRestir, std::uint32_t a_w, std::uint32_t a_h) noexcept
	{
		if (!a_needed) {
			RetireSharedTexture(_sharedGiOut, false);
			RetirePrivateTexture(_giRaw, false);
			RetirePrivateTexture(_giHist[0], false);
			RetirePrivateTexture(_giHist[1], false);
			RetirePrivateTexture(_giMom[0], false);
			RetirePrivateTexture(_giMom[1], false);
			RetirePrivateBuffer(_giReservoirs[0], false);
			RetirePrivateBuffer(_giReservoirs[1], false);
			_giResStride = 0;
			_giResValid = false;
			return;
		}
		if (!_sharedGiOut || _sharedGiOut->desc11.Width != a_w || _sharedGiOut->desc11.Height != a_h ||
			_sharedGiOut->desc11.Format != DXGI_FORMAT_R11G11B10_FLOAT) {
			RetireSharedTexture(_sharedGiOut, false);
			D3D11_TEXTURE2D_DESC d{};
			d.Width = a_w;
			d.Height = a_h;
			d.MipLevels = 1;
			d.ArraySize = 1;
			// Phase P6-P2: Diffuse GI stores strictly non-negative RGB irradiance (.a unused) -> R11G11B10F halves VRAM & BW!
			d.Format = DXGI_FORMAT_R11G11B10_FLOAT;
			d.SampleDesc.Count = 1;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			_sharedGiOut = _backend->CreateSharedChannelTexture(d, "RT/SharedGiOut", SharedOrigin::kD3D11, true);
			_resetPending = true;
		}
		(void)CreatePrivateTexture(_giRaw, a_w, a_h, DXGI_FORMAT_R16G16B16A16_FLOAT, "RT/GiRaw");
		(void)CreatePrivateTexture(_giHist[0], a_w, a_h, DXGI_FORMAT_R11G11B10_FLOAT, "RT/GiHist0");
		(void)CreatePrivateTexture(_giHist[1], a_w, a_h, DXGI_FORMAT_R11G11B10_FLOAT, "RT/GiHist1");
		(void)CreatePrivateTexture(_giMom[0], a_w, a_h, DXGI_FORMAT_R16G16_FLOAT, "RT/GiMom0");
		(void)CreatePrivateTexture(_giMom[1], a_w, a_h, DXGI_FORMAT_R16G16_FLOAT, "RT/GiMom1");

		if (!a_needRestir) {
			RetirePrivateBuffer(_giReservoirs[0], false);
			RetirePrivateBuffer(_giReservoirs[1], false);
			_giResStride = 0;
			_giResValid = false;
		} else {
			const std::uint64_t resBytes = static_cast<std::uint64_t>(a_w) * static_cast<std::uint64_t>(a_h) * kGiReservoirBytes;
			if (_giResStride != a_w || !_giReservoirs[0].Valid() || _giReservoirs[0].bytes != resBytes) {
				_giResValid = false;
				_giResStride = a_w;
			}
			(void)CreatePrivateBuffer(_giReservoirs[0], resBytes, kGiReservoirBytes, "RT/GiReservoir0", /*a_createSrv=*/true);
			(void)CreatePrivateBuffer(_giReservoirs[1], resBytes, kGiReservoirBytes, "RT/GiReservoir1", /*a_createSrv=*/true);
		}
	}

	void RtDenoiser::EnsureReflResources(bool a_needed, std::uint32_t a_w, std::uint32_t a_h) noexcept
	{
		if (!a_needed) {
			RetireSharedTexture(_sharedReflOut, false);
			RetirePrivateTexture(_reflRaw, false);
			RetirePrivateTexture(_reflHit, false);
			RetirePrivateTexture(_reflHist[0], false);
			RetirePrivateTexture(_reflHist[1], false);
			RetirePrivateTexture(_reflMom[0], false);
			RetirePrivateTexture(_reflMom[1], false);
			return;
		}
		if (!_sharedReflOut || _sharedReflOut->desc11.Width != a_w || _sharedReflOut->desc11.Height != a_h) {
			RetireSharedTexture(_sharedReflOut, false);
			D3D11_TEXTURE2D_DESC d{};
			d.Width = a_w;
			d.Height = a_h;
			d.MipLevels = 1;
			d.ArraySize = 1;
			d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			d.SampleDesc.Count = 1;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			_sharedReflOut = _backend->CreateSharedChannelTexture(d, "RT/SharedReflOut", SharedOrigin::kD3D11, true);
			_resetPending = true;
		}
		(void)CreatePrivateTexture(_reflRaw, a_w, a_h, DXGI_FORMAT_R16G16B16A16_FLOAT, "RT/ReflRaw");
		(void)CreatePrivateTexture(_reflHit, a_w, a_h, DXGI_FORMAT_R16G16_FLOAT, "RT/ReflHit");
		(void)CreatePrivateTexture(_reflHist[0], a_w, a_h, DXGI_FORMAT_R16G16B16A16_FLOAT, "RT/ReflHist0");
		(void)CreatePrivateTexture(_reflHist[1], a_w, a_h, DXGI_FORMAT_R16G16B16A16_FLOAT, "RT/ReflHist1");
		(void)CreatePrivateTexture(_reflMom[0], a_w, a_h, DXGI_FORMAT_R16G16_FLOAT, "RT/ReflMom0");
		(void)CreatePrivateTexture(_reflMom[1], a_w, a_h, DXGI_FORMAT_R16G16_FLOAT, "RT/ReflMom1");
	}

	void RtDenoiser::EnsureHalfScratchResources(bool a_needed, std::uint32_t a_w, std::uint32_t a_h) noexcept
	{
		if (!a_needed) {
			RetirePrivateTexture(_radiancePing, false);
			RetirePrivateTexture(_radiancePing2, false);
			RetirePrivateTexture(_radianceMomPing, false);
			RetirePrivateTexture(_radianceMomPing2, false);
			return;
		}
		(void)CreatePrivateTexture(_radiancePing, a_w, a_h, DXGI_FORMAT_R16G16B16A16_FLOAT, "RT/RadiancePing");
		(void)CreatePrivateTexture(_radiancePing2, a_w, a_h, DXGI_FORMAT_R16G16B16A16_FLOAT, "RT/RadiancePing2");
		(void)CreatePrivateTexture(_radianceMomPing, a_w, a_h, DXGI_FORMAT_R16G16_FLOAT, "RT/RadianceMomPing");
		(void)CreatePrivateTexture(_radianceMomPing2, a_w, a_h, DXGI_FORMAT_R16G16_FLOAT, "RT/RadianceMomPing2");
	}

	void RtDenoiser::EnsurePrevSceneColorResources(bool a_needed, std::uint32_t a_halfAllocW, std::uint32_t a_halfAllocH) noexcept
	{
		if (!a_needed || a_halfAllocW == 0u || a_halfAllocH == 0u) {
			RetireSharedTexture(_sharedPrevSceneColor, false);
			_prevSceneColorValid = false;
			_prevSceneColorW = 0;
			_prevSceneColorH = 0;
			return;
		}
		if (!_sharedPrevSceneColor ||
			_sharedPrevSceneColor->desc11.Width != a_halfAllocW ||
			_sharedPrevSceneColor->desc11.Height != a_halfAllocH) {
			RetireSharedTexture(_sharedPrevSceneColor, false);
			D3D11_TEXTURE2D_DESC d{};
			d.Width = a_halfAllocW;
			d.Height = a_halfAllocH;
			d.MipLevels = 1;
			d.ArraySize = 1;
			d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			d.SampleDesc.Count = 1;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			_sharedPrevSceneColor = _backend->CreateSharedChannelTexture(
				d, "RT/SharedPrevSceneColor", SharedOrigin::kD3D11, true);
			_prevSceneColorValid = false;
			_prevSceneColorW = 0;
			_prevSceneColorH = 0;
		}
	}

	void RtDenoiser::PrepareD3D11Inputs(
		ID3D11DeviceContext* a_context11,
		bool a_needSkyIbl,
		bool a_inInterior,
		const DirectX::XMFLOAT3* a_sunDir) noexcept
	{
		_skyIblValid = false;
		if (!_initialized || !_backend || !a_context11) {
			return;
		}

		// 1. Zero-stall 2-slot async 5x5 R16_FLOAT readback of Atmosphere's 64x64x6 3D CloudOcclusionCube along sunDir
		//    (matches CloudTraceCS.hlsl CS_CloudShadowCube CubeDirection & 0.7 deg horizon clamp 1:1).
		if (a_inInterior || !a_sunDir) {
			_volCloudOccValid = false;
			_volCloudOccCenter = 0.0f;
			_volCloudOccMin5x5 = 0.0f;
		} else if (auto* atmo = Atmosphere::GetSingleton()) {
			ID3D11ShaderResourceView* cloudSrv = atmo->GetCloudShadowsSRV();
			if (!cloudSrv) {
				_volCloudOccValid = false;
				_volCloudOccCenter = 0.0f;
				_volCloudOccMin5x5 = 0.0f;
			} else {
				winrt::com_ptr<ID3D11Resource> occRes;
				cloudSrv->GetResource(occRes.put());
				auto occTex = occRes.try_as<ID3D11Texture2D>();
				if (occTex) {
					D3D11_TEXTURE2D_DESC occDesc{};
					occTex->GetDesc(&occDesc);
					if (occDesc.Width >= 8u && occDesc.Height >= 8u && occDesc.ArraySize >= 6u &&
						occDesc.Format == DXGI_FORMAT_R16_FLOAT) {
						auto* dev11 = _backend->GetD3D11Device();
						if (dev11 && !_cloudOccStaging[0]) {
							D3D11_TEXTURE2D_DESC sd{};
							sd.Width = 5u;
							sd.Height = 5u;
							sd.MipLevels = 1u;
							sd.ArraySize = 1u;
							sd.Format = DXGI_FORMAT_R16_FLOAT;
							sd.SampleDesc.Count = 1u;
							sd.Usage = D3D11_USAGE_STAGING;
							sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
							(void)dev11->CreateTexture2D(&sd, nullptr, _cloudOccStaging[0].put());
							(void)dev11->CreateTexture2D(&sd, nullptr, _cloudOccStaging[1].put());
						}

						// Harvest previous slot without blocking the pipeline.
						const std::uint32_t readSlot = _cloudOccWriteSlot ^ 1u;
						if (_cloudOccInFlight[readSlot] && _cloudOccStaging[readSlot]) {
							D3D11_MAPPED_SUBRESOURCE mapped{};
							if (a_context11->Map(_cloudOccStaging[readSlot].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) == S_OK && mapped.pData) {
								float sum3x3 = 0.0f;
								float min5x5 = 1.0f;
								const auto* base = static_cast<const std::uint8_t*>(mapped.pData);
								for (int ry = 0; ry < 5; ++ry) {
									const auto* row = reinterpret_cast<const DirectX::PackedVector::HALF*>(base + static_cast<std::size_t>(ry) * mapped.RowPitch);
									for (int rx = 0; rx < 5; ++rx) {
										const float v = std::clamp(DirectX::PackedVector::XMConvertHalfToFloat(row[rx]), 0.0f, 1.0f);
										min5x5 = (std::min)(min5x5, v);
										if (rx >= 1 && rx <= 3 && ry >= 1 && ry <= 3) {
											sum3x3 += v;
										}
									}
								}
								a_context11->Unmap(_cloudOccStaging[readSlot].get(), 0);
								_volCloudOccCenter = sum3x3 * (1.0f / 9.0f);
								_volCloudOccMin5x5 = min5x5;
								_volCloudOccValid = true;
								_cloudOccInFlight[readSlot] = false;
							}
						}

						// Schedule non-blocking 5x5 subresource copy around sunDir onto writeSlot.
						const float sx = a_sunDir->x;
						const float sy = a_sunDir->y;
						const float sz = a_sunDir->z;
						const float slen = std::sqrt(sx * sx + sy * sy + sz * sz);
						if (slen > 0.25f && _cloudOccStaging[_cloudOccWriteSlot]) {
							float dx = sx / slen;
							float dy = sy / slen;
							float dz = sz / slen;
							if (dz <= 0.012f) {
								const float hLen = (std::max)(std::sqrt(dx * dx + dy * dy), 1e-4f);
								constexpr float kSinMin = 0.012f;
								constexpr float kCosMin = 0.999928f;
								dx = dx * (kCosMin / hLen);
								dy = dy * (kCosMin / hLen);
								dz = kSinMin;
							}
							const float ax = std::abs(dx);
							const float ay = std::abs(dy);
							const float az = std::abs(dz);
							UINT face = 4u;
							float u = 0.0f;
							float v = 0.0f;
							if (ax >= ay && ax >= az) {
								if (dx >= 0.0f) {
									face = 0u;
									u = -dz / ax;
									v = -dy / ax;
								} else {
									face = 1u;
									u = dz / ax;
									v = -dy / ax;
								}
							} else if (ay >= ax && ay >= az) {
								if (dy >= 0.0f) {
									face = 2u;
									u = dx / ay;
									v = dz / ay;
								} else {
									face = 3u;
									u = dx / ay;
									v = -dz / ay;
								}
							} else {
								if (dz >= 0.0f) {
									face = 4u;
									u = dx / az;
									v = -dy / az;
								} else {
									face = 5u;
									u = -dx / az;
									v = -dy / az;
								}
							}
							const int dim = static_cast<int>(occDesc.Width);
							const int tx = std::clamp(static_cast<int>((u * 0.5f + 0.5f) * static_cast<float>(dim)), 0, dim - 1);
							const int ty = std::clamp(static_cast<int>((v * 0.5f + 0.5f) * static_cast<float>(dim)), 0, dim - 1);
							const UINT x0 = static_cast<UINT>(std::clamp(tx - 2, 0, dim - 5));
							const UINT y0 = static_cast<UINT>(std::clamp(ty - 2, 0, dim - 5));
							const D3D11_BOX srcBox{ x0, y0, 0u, x0 + 5u, y0 + 5u, 1u };
							const UINT srcSub = D3D11CalcSubresource(0u, face, occDesc.MipLevels);
							a_context11->CopySubresourceRegion(
								_cloudOccStaging[_cloudOccWriteSlot].get(), 0u, 0u, 0u, 0u, occTex.get(), srcSub, &srcBox);
							_cloudOccInFlight[_cloudOccWriteSlot] = true;
							_cloudOccWriteSlot ^= 1u;
						}
					}
				}
			}
		}

		// 2. Copy ImageBasedLighting's 4x1 SkyIBL SH texture into a tiny 32-byte shared texture.
		if (!a_needSkyIbl) {
			if (_sharedSkyIbl) {
				RetireSharedTexture(_sharedSkyIbl, false);
			}
			return;
		}
		auto* ibl = ImageBasedLighting::GetSingleton();
		ID3D11ShaderResourceView* skySrv = ibl ? ibl->GetSkyIBLSRV() : nullptr;
		if (!skySrv) {
			return;
		}
		winrt::com_ptr<ID3D11Resource> srcRes;
		skySrv->GetResource(srcRes.put());
		auto srcTex = srcRes.try_as<ID3D11Texture2D>();
		if (!srcTex) {
			return;
		}
		D3D11_TEXTURE2D_DESC srcDesc{};
		srcTex->GetDesc(&srcDesc);
		if (srcDesc.Width != 4u || srcDesc.Height != 1u || srcDesc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) {
			return;
		}
		if (!_sharedSkyIbl) {
			D3D11_TEXTURE2D_DESC d{};
			d.Width = 4u;
			d.Height = 1u;
			d.MipLevels = 1u;
			d.ArraySize = 1u;
			d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			d.SampleDesc.Count = 1u;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			_sharedSkyIbl = _backend->CreateSharedChannelTexture(d, "RT/SharedSkyIBL", SharedOrigin::kD3D11, true);
		}
		if (_sharedSkyIbl && _sharedSkyIbl->texture11 && _sharedSkyIbl->srvIndex12 != kInvalidDescriptorIndex) {
			a_context11->CopyResource(_sharedSkyIbl->texture11.get(), srcTex.get());
			_skyIblValid = true;
		}
	}

	void RtDenoiser::CapturePrevSceneColorD3D11(
		ID3D11DeviceContext* a_context11,
		ID3D11ShaderResourceView* a_mainColorSrv,
		std::uint32_t a_allocWidth,
		std::uint32_t a_allocHeight,
		std::uint32_t a_renderWidth,
		std::uint32_t a_renderHeight) noexcept
	{
		if (!_initialized || !_backend || !a_context11 || !a_mainColorSrv ||
			!_downsamplePrevColorCS || !_debugBlitCB ||
			a_allocWidth == 0u || a_allocHeight == 0u || a_renderWidth == 0u || a_renderHeight == 0u) {
			return;
		}
		const std::uint32_t halfActW = (a_renderWidth + 1u) >> 1u;
		const std::uint32_t halfActH = (a_renderHeight + 1u) >> 1u;
		const std::uint32_t targetBaseW = (_rtTargetW >= a_renderWidth) ? _rtTargetW : a_renderWidth;
		const std::uint32_t targetBaseH = (_rtTargetH >= a_renderHeight) ? _rtTargetH : a_renderHeight;
		const std::uint32_t halfAllocW = (targetBaseW + 1u) >> 1u;
		const std::uint32_t halfAllocH = (targetBaseH + 1u) >> 1u;
		(void)a_allocWidth;
		(void)a_allocHeight;
		EnsurePrevSceneColorResources(true, halfAllocW, halfAllocH);
		if (!_sharedPrevSceneColor || !_sharedPrevSceneColor->uav11) {
			return;
		}

		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(a_context11->Map(_debugBlitCB.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			DebugBlitCB cb{};
			cb.DstAndSrcDims[0] = halfActW;
			cb.DstAndSrcDims[1] = halfActH;
			cb.DstAndSrcDims[2] = a_renderWidth;
			cb.DstAndSrcDims[3] = a_renderHeight;
			std::memcpy(mapped.pData, &cb, sizeof(cb));
			a_context11->Unmap(_debugBlitCB.get(), 0);
		}

		cs::engine::ComputeOMScope scope(a_context11, 1, 1, 1, 0);
		ID3D11Buffer* cbs[1]{ _debugBlitCB.get() };
		ID3D11UnorderedAccessView* uavs[1]{ _sharedPrevSceneColor->uav11.get() };
		a_context11->CSSetShader(_downsamplePrevColorCS.get(), nullptr, 0);
		a_context11->CSSetConstantBuffers(0, 1, cbs);
		a_context11->CSSetShaderResources(0, 1, &a_mainColorSrv);
		a_context11->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		a_context11->Dispatch((halfActW + 7u) / 8u, (halfActH + 7u) / 8u, 1);

		ID3D11UnorderedAccessView* nullUav[1]{ nullptr };
		ID3D11ShaderResourceView* nullSrv[1]{ nullptr };
		a_context11->CSSetUnorderedAccessViews(0, 1, nullUav, nullptr);
		a_context11->CSSetShaderResources(0, 1, nullSrv);
		a_context11->CSSetShader(nullptr, nullptr, 0);

		_prevSceneColorW = halfActW;
		_prevSceneColorH = halfActH;
		_prevSceneColorValid = true;
	}

	RtPassOutputs RtDenoiser::RecordPasses(
		ID3D12GraphicsCommandList4* a_list4,
		std::uint32_t a_frameSlot,
		RayTracingScene& a_scene,
		const engine::WorldCameraRecord& a_camera,
		const render::FrameDataCB& a_frameData,
		const render::SharedDataCB& a_sharedData,
		const render::FO4SharedDataCB& a_fo4Data,
		std::uint32_t a_allocWidth,
		std::uint32_t a_allocHeight,
		std::uint32_t a_renderWidth,
		std::uint32_t a_renderHeight,
		std::span<const light_limit_fix::LightData> a_worldLights,
		std::span<const light_limit_fix::ConeData> a_worldCones,
		const Settings& a_s,
		InteropBatchScope& a_batch,
		D3D12MultiQueueTimer& a_timer,
		D3D12MultiQueueTimer::Record& a_timing,
		float a_reflBlendWeight) noexcept
	{
		RtStageContext stage{};
		return RecordShadowStage(
			a_list4,
			a_frameSlot,
			a_scene,
			a_camera,
			a_frameData,
			a_sharedData,
			a_fo4Data,
			a_allocWidth,
			a_allocHeight,
			a_renderWidth,
			a_renderHeight,
			a_worldLights,
			a_worldCones,
			a_s,
			a_batch,
			a_timer,
			a_timing,
			a_reflBlendWeight,
			/*a_splitStage2=*/false,
			stage);
	}

	RtPassOutputs RtDenoiser::RecordShadowStage(
		ID3D12GraphicsCommandList4* a_list4,
		std::uint32_t a_frameSlot,
		RayTracingScene& a_scene,
		const engine::WorldCameraRecord& a_camera,
		const render::FrameDataCB& a_frameData,
		const render::SharedDataCB& a_sharedData,
		const render::FO4SharedDataCB& a_fo4Data,
		std::uint32_t a_allocWidth,
		std::uint32_t a_allocHeight,
		std::uint32_t a_renderWidth,
		std::uint32_t a_renderHeight,
		std::span<const light_limit_fix::LightData> a_worldLights,
		std::span<const light_limit_fix::ConeData> a_worldCones,
		const Settings& a_s,
		InteropBatchScope& a_batch,
		D3D12MultiQueueTimer& a_timer,
		D3D12MultiQueueTimer::Record& a_timing,
		float a_reflBlendWeight,
		bool a_splitStage2,
		RtStageContext& a_outStage) noexcept
	{
		RtPassOutputs out{};
		a_outStage = {};
		if (!_initialized || !_backend || !a_list4 || !a_scene.HasValidTlas() ||
			a_allocWidth == 0u || a_allocHeight == 0u || a_renderWidth == 0u || a_renderHeight == 0u) {
			return out;
		}

		const bool doSun = a_s.EnableRtSunShadows && _sunTracePso && _shadowDenoisePso;
		const bool doLocal = a_s.EnableRtLocalShadows && _localTracePso;
		const bool doGi = a_s.EnableRtGi && _giTracePso && _radianceCachePso && _radianceDenoisePso;
		const bool doRestirGi = doGi && a_s.EnableRestirGi && _restirGiPso;
		const bool doRefl = a_s.EnableRtReflections && _reflTracePso && _radianceDenoisePso;
		if (!doSun && !doLocal && !doGi && !doRefl) {
			EnsureSunResources(false, 0, 0);
			EnsureSunCascadeResources(false);
			EnsureLocalResources(false, 0, 0);
			EnsureCacheResources(false);
			EnsureGiResources(false, false, 0, 0);
			EnsureReflResources(false, 0, 0);
			EnsureHalfScratchResources(false, 0, 0);
			EnsurePrevSceneColorResources(false, 0, 0);
			return out;
		}

		// Phase O4-3: Allocate RT denoiser & shared outputs at active renderWidth/renderHeight (with 60-frame shrink
		// hysteresis so dynamic resolution scaling never thrashes). All D3D12 denoisers (GetDimensions + PrevRenderUVToTexUV)
		// and all 4 D3D11 consumers (t48/t62/t63/t123/t46) use GetDimensions + Load(int3(px,0)), saving ~148 MiB VRAM under DLSS Quality!
		if (_rtTargetW == 0u || _rtTargetH == 0u || a_renderWidth > _rtTargetW || a_renderHeight > _rtTargetH) {
			_rtTargetW = a_renderWidth;
			_rtTargetH = a_renderHeight;
			_rtShrinkFrames = 0u;
		} else if (a_renderWidth < _rtTargetW || a_renderHeight < _rtTargetH) {
			if (++_rtShrinkFrames >= 60u) {
				_rtTargetW = a_renderWidth;
				_rtTargetH = a_renderHeight;
				_rtShrinkFrames = 0u;
			}
		} else {
			_rtShrinkFrames = 0u;
		}
		const std::uint32_t effAllocW = (std::min)(_rtTargetW, a_allocWidth);
		const std::uint32_t effAllocH = (std::min)(_rtTargetH, a_allocHeight);

		const auto calcDim = [](std::uint32_t a_v, bool a_half) noexcept -> std::uint32_t {
			return a_half ? ((a_v + 1u) >> 1u) : a_v;
		};
		const std::uint32_t sunAllocW = calcDim(effAllocW, a_s.HalfResSunShadows);
		const std::uint32_t sunAllocH = calcDim(effAllocH, a_s.HalfResSunShadows);
		const std::uint32_t sunActW = calcDim(a_renderWidth, a_s.HalfResSunShadows);
		const std::uint32_t sunActH = calcDim(a_renderHeight, a_s.HalfResSunShadows);

		const std::uint32_t localAllocW = calcDim(effAllocW, a_s.HalfResLocalShadows);
		const std::uint32_t localAllocH = calcDim(effAllocH, a_s.HalfResLocalShadows);
		const std::uint32_t localActW = calcDim(a_renderWidth, a_s.HalfResLocalShadows);
		const std::uint32_t localActH = calcDim(a_renderHeight, a_s.HalfResLocalShadows);

		const std::uint32_t giAllocW = calcDim(effAllocW, a_s.HalfResGi);
		const std::uint32_t giAllocH = calcDim(effAllocH, a_s.HalfResGi);
		const std::uint32_t giActW = calcDim(a_renderWidth, a_s.HalfResGi);
		const std::uint32_t giActH = calcDim(a_renderHeight, a_s.HalfResGi);

		const std::uint32_t reflAllocW = calcDim(effAllocW, a_s.HalfResReflections);
		const std::uint32_t reflAllocH = calcDim(effAllocH, a_s.HalfResReflections);
		const std::uint32_t reflActW = calcDim(a_renderWidth, a_s.HalfResReflections);
		const std::uint32_t reflActH = calcDim(a_renderHeight, a_s.HalfResReflections);

		EnsurePrevDepthResources(effAllocW, effAllocH);
		EnsureSunResources(doSun, sunAllocW, sunAllocH);
		EnsureSunCascadeResources(doSun && _sunCascadeDepthPso != nullptr);
		EnsureLocalResources(doLocal, localAllocW, localAllocH);
		EnsureCacheResources(doGi || doRefl);
		EnsureGiResources(doGi, doRestirGi, giAllocW, giAllocH);
		EnsureReflResources(doRefl, reflAllocW, reflAllocH);
		if (!doGi && !doRefl) {
			EnsurePrevSceneColorResources(false, 0, 0);
		}
		const std::uint32_t scratchW = (std::max)(doGi ? giAllocW : 0u, doRefl ? reflAllocW : 0u);
		const std::uint32_t scratchH = (std::max)(doGi ? giAllocH : 0u, doRefl ? reflAllocH : 0u);
		EnsureHalfScratchResources(doGi || doRefl, scratchW, scratchH);

		// Refresh zero-copy CanonicalDepth & 5 adopted G-Buffer MRTs.
		RefreshCanonicalDepthSrv12();
		const bool hasCanonDepth = (_cachedCanonDepthRes != nullptr) && (_canonDepthSrv != kInvalidDescriptorIndex);
		if (hasCanonDepth) {
			D3D12_RESOURCE_BARRIER toSrv{};
			toSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			toSrv.Transition.pResource = _cachedCanonDepthRes.get();
			toSrv.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
			toSrv.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			toSrv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			a_list4->ResourceBarrier(1, &toSrv);
		}

		std::array<std::uint32_t, 5> gbufSrvs{
			kInvalidDescriptorIndex, kInvalidDescriptorIndex, kInvalidDescriptorIndex,
			kInvalidDescriptorIndex, kInvalidDescriptorIndex
		};
		for (std::uint32_t i = 0; i < 5u; ++i) {
			if (auto* gb = _backend->GetAdoptedGBufferTarget(i); gb && gb->resource12 && gb->srvIndex12 != kInvalidDescriptorIndex) {
				a_batch.Use(*gb, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				gbufSrvs[i] = gb->srvIndex12;
			}
		}

		// Prioritize & upload up to 512 nearest/brightest world lights + O3-2 16x16x8 3D coarse light grid!
		const std::size_t rawLightCount = (std::min)(a_worldLights.size(), a_worldCones.size());
		const std::uint32_t lightCount = static_cast<std::uint32_t>((std::min<std::size_t>)(rawLightCount, kMaxUploadedLights));
		_lastLightCount = lightCount;
		constexpr std::uint32_t kConeOffset = ((kMaxUploadedLights * sizeof(light_limit_fix::LightData) + 255u) & ~255u);
		constexpr std::uint32_t kGridOffset = ((kConeOffset + kMaxUploadedLights * sizeof(light_limit_fix::ConeData) + 255u) & ~255u);
		const float camRelX = a_camera.ViewToWorld[0].w;
		const float camRelY = a_camera.ViewToWorld[1].w;
		const float camRelZ = a_camera.ViewToWorld[2].w;
		const float gridOriginX = camRelX - (static_cast<float>(kLightGridDimX) * 0.5f) * kLightGridCellSize;
		const float gridOriginY = camRelY - (static_cast<float>(kLightGridDimY) * 0.5f) * kLightGridCellSize;
		const float gridOriginZ = camRelZ - (static_cast<float>(kLightGridDimZ) * 0.5f) * kLightGridCellSize;
		const float gridInvCell = 1.0f / kLightGridCellSize;
		bool lightGridBuilt = false;

		if (lightCount > 0u && _lightUploadPtr[a_frameSlot]) {
			_lightOrder.clear();
			_lightOrder.reserve(rawLightCount);
			for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(rawLightCount); ++i) {
				const auto& lt = a_worldLights[i];
				const float dx = lt.positionWS.data.x - camRelX;
				const float dy = lt.positionWS.data.y - camRelY;
				const float dz = lt.positionWS.data.z - camRelZ;
				const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
				// Score by inverse distance outside radius + brightness so nearby room lights ALWAYS land in slots 0..N!
				const float effDist = (std::max)(dist - lt.radius * 0.5f, 35.0f);
				const float luma = (std::max)(lt.color.x, 0.0f) * 0.2126f +
				                   (std::max)(lt.color.y, 0.0f) * 0.7152f +
				                   (std::max)(lt.color.z, 0.0f) * 0.0722f;
				const float disabledMul = ((lt.lightFlags & static_cast<std::uint32_t>(light_limit_fix::LightFlags::kDisabled)) != 0u) ? 0.0f : 1.0f;
				const float score = disabledMul * (luma * (std::max)(lt.fade, 0.0f) + 0.05f) * (std::max)(lt.radius, 1.0f) / (effDist * effDist);
				_lightOrder.emplace_back(score, i);
			}
			if (rawLightCount > kMaxUploadedLights) {
				std::nth_element(_lightOrder.begin(), _lightOrder.begin() + lightCount, _lightOrder.end(),
					[](const auto& a, const auto& b) { return a.first > b.first; });
			}
			std::sort(_lightOrder.begin(), _lightOrder.begin() + lightCount,
				[](const auto& a, const auto& b) { return a.first > b.first; });

			_sortedLights.resize(lightCount);
			_sortedCones.resize(lightCount);
			for (std::uint32_t i = 0; i < lightCount; ++i) {
				const std::uint32_t srcIdx = _lightOrder[i].second;
				_sortedLights[i] = a_worldLights[srcIdx];
				_sortedCones[i] = a_worldCones[srcIdx];
			}
			std::memcpy(_lightUploadPtr[a_frameSlot], _sortedLights.data(), lightCount * sizeof(light_limit_fix::LightData));
			std::memcpy(_lightUploadPtr[a_frameSlot] + kConeOffset, _sortedCones.data(), lightCount * sizeof(light_limit_fix::ConeData));

			// Phase O3-2: Populate 16x16x8 camera-centered 3D coarse light grid directly into mapped upload memory (< 0.015 ms CPU!).
			if (doGi || doRefl) {
				auto* gridCells = reinterpret_cast<LightGridCellGpu*>(_lightUploadPtr[a_frameSlot] + kGridOffset);
				std::memset(gridCells, 0, kLightGridCellCount * sizeof(LightGridCellGpu));
				constexpr std::uint32_t kSkipGridFlags =
					static_cast<std::uint32_t>(light_limit_fix::LightFlags::kDisabled) |
					static_cast<std::uint32_t>(light_limit_fix::LightFlags::kFO4FakeFill);
				for (std::uint32_t li = 0; li < lightCount; ++li) {
					const auto& lt = _sortedLights[li];
					if ((lt.lightFlags & kSkipGridFlags) != 0u || lt.radius <= 1.0f || lt.fade <= 1e-4f)
						continue;
					const float lx = lt.positionWS.data.x;
					const float ly = lt.positionWS.data.y;
					const float lz = lt.positionWS.data.z;
					const float r = lt.radius;
					const int minX = std::clamp(static_cast<int>(std::floor((lx - r - gridOriginX) * gridInvCell)), 0, static_cast<int>(kLightGridDimX) - 1);
					const int maxX = std::clamp(static_cast<int>(std::floor((lx + r - gridOriginX) * gridInvCell)), 0, static_cast<int>(kLightGridDimX) - 1);
					const int minY = std::clamp(static_cast<int>(std::floor((ly - r - gridOriginY) * gridInvCell)), 0, static_cast<int>(kLightGridDimY) - 1);
					const int maxY = std::clamp(static_cast<int>(std::floor((ly + r - gridOriginY) * gridInvCell)), 0, static_cast<int>(kLightGridDimY) - 1);
					const int minZ = std::clamp(static_cast<int>(std::floor((lz - r - gridOriginZ) * gridInvCell)), 0, static_cast<int>(kLightGridDimZ) - 1);
					const int maxZ = std::clamp(static_cast<int>(std::floor((lz + r - gridOriginZ) * gridInvCell)), 0, static_cast<int>(kLightGridDimZ) - 1);
					if ((lx + r) < gridOriginX || (lx - r) >= gridOriginX + kLightGridDimX * kLightGridCellSize ||
						(ly + r) < gridOriginY || (ly - r) >= gridOriginY + kLightGridDimY * kLightGridCellSize ||
						(lz + r) < gridOriginZ || (lz - r) >= gridOriginZ + kLightGridDimZ * kLightGridCellSize) {
						continue;
					}
					for (int gz = minZ; gz <= maxZ; ++gz) {
						for (int gy = minY; gy <= maxY; ++gy) {
							const std::uint32_t rowBase = (static_cast<std::uint32_t>(gz) * kLightGridDimY + static_cast<std::uint32_t>(gy)) * kLightGridDimX;
							for (int gx = minX; gx <= maxX; ++gx) {
								auto& cell = gridCells[rowBase + static_cast<std::uint32_t>(gx)];
								const std::uint32_t cnt = cell.countAndFlags & 0xFFFFu;
								if (cnt < kLightGridMaxPerCell) {
									if ((cnt & 1u) == 0u)
										cell.packedIdx[cnt >> 1u] = (li & 0xFFFFu);
									else
										cell.packedIdx[cnt >> 1u] |= ((li & 0xFFFFu) << 16u);
									cell.countAndFlags = (cell.countAndFlags & 0xFFFF0000u) | (cnt + 1u);
								}
								// _sortedLights is already sorted descending by (luma*fade*radius/effDist^2); keep top-16
								// lights per cell instead of setting overflow bit 0x10000u which fell back to O(512) scan!
							}
						}
					}
				}
				lightGridBuilt = true;
			}
		}

		// Build RtFrameCB (368 bytes, b1 space0).
		DirectX::XMFLOAT4X4 proj{}, projInv{};
		DirectX::XMFLOAT4 projMul{}, projAdd{};
		engine::GetWorldSceneProjection(a_camera, proj, projInv, projMul, projAdd);

		RtFrameCBGpu camCb{};
		camCb.ViewToWorld[0] = a_camera.ViewToWorld[0];
		camCb.ViewToWorld[1] = a_camera.ViewToWorld[1];
		camCb.ViewToWorld[2] = a_camera.ViewToWorld[2];
		for (int r = 0; r < 4; ++r) {
			camCb.PrevViewProj[r] = {
				a_frameData.CameraPreviousViewProjUnjittered.m[r][0],
				a_frameData.CameraPreviousViewProjUnjittered.m[r][1],
				a_frameData.CameraPreviousViewProjUnjittered.m[r][2],
				a_frameData.CameraPreviousViewProjUnjittered.m[r][3]
			};
		}
		camCb.PosAdjust = a_camera.PosAdjust;
		camCb.PrevPosAdjust = a_camera.PreviousPosAdjust;
		camCb.ProjMulAdd = { projMul.x, projMul.y, projAdd.x, projAdd.y };
		camCb.DepthParams = engine::GetCameraDepthParameters(a_camera);

		// Sun direction (prefer SunDiscDirection when valid, else DirLightDirection, else safe zenith fallback).
		DirectX::XMFLOAT3 sunDir{ a_fo4Data.SunDiscDirection.x, a_fo4Data.SunDiscDirection.y, a_fo4Data.SunDiscDirection.z };
		float sunLenSq = sunDir.x * sunDir.x + sunDir.y * sunDir.y + sunDir.z * sunDir.z;
		if (sunLenSq < 1e-4f) {
			sunDir = { a_sharedData.DirLightDirection.x, a_sharedData.DirLightDirection.y, a_sharedData.DirLightDirection.z };
			sunLenSq = sunDir.x * sunDir.x + sunDir.y * sunDir.y + sunDir.z * sunDir.z;
		}
		if (sunLenSq < 1e-6f || !std::isfinite(sunLenSq)) {
			sunDir = { 0.0f, 0.0f, 1.0f };
			sunLenSq = 1.0f;
		}
		const float sl = std::sqrt(sunLenSq);
		camCb.SunDirAndTanRadius = {
			sunDir.x / sl, sunDir.y / sl, sunDir.z / sl,
			kSunAngularTanRadius * std::clamp(a_s.SunPenumbraScale, 0.25f, 3.0f)
		};
		camCb.SunColorAndMaxDist = {
			(std::max)(a_sharedData.DirLightColor.x, 0.0f),
			(std::max)(a_sharedData.DirLightColor.y, 0.0f),
			(std::max)(a_sharedData.DirLightColor.z, 0.0f),
			std::clamp(a_s.SunShadowMaxDistM, 150.0f, 2500.0f) * kUnitsPerMeter
		};

		// Derive physical sky zenith & horizon directly from FO4 DirectionalAmbient (matches all weather/time-of-day).
		const auto zenithCol = EvaluateDalcLinearCpu(a_fo4Data.DirectionalAmbient, 0.0f, 0.0f, 1.0f);
		const auto hXp = EvaluateDalcLinearCpu(a_fo4Data.DirectionalAmbient, 1.0f, 0.0f, 0.1f);
		const auto hXm = EvaluateDalcLinearCpu(a_fo4Data.DirectionalAmbient, -1.0f, 0.0f, 0.1f);
		const auto hYp = EvaluateDalcLinearCpu(a_fo4Data.DirectionalAmbient, 0.0f, 1.0f, 0.1f);
		const auto hYm = EvaluateDalcLinearCpu(a_fo4Data.DirectionalAmbient, 0.0f, -1.0f, 0.1f);
		camCb.SkyZenithAndInInt = {
			zenithCol.x, zenithCol.y, zenithCol.z,
			a_sharedData.InInterior != 0u ? 1.0f : 0.0f
		};
		camCb.SkyHorizonAndGiDist = {
			0.25f * (hXp.x + hXm.x + hYp.x + hYm.x),
			0.25f * (hXp.y + hXm.y + hYp.y + hYm.y),
			0.25f * (hXp.z + hXm.z + hYp.z + hYm.z),
			std::clamp(a_s.GiMaxDistM, 15.0f, 200.0f) * kUnitsPerMeter
		};
		for (int i = 0; i < 3; ++i) {
			camCb.Dalc[i] = a_fo4Data.DirectionalAmbient[i];
		}

		const bool resetNow = _resetPending || (a_sharedData.ResetHistory != 0u) || !_prevDepthValid;
		const auto* pcam = RE::PlayerCamera::GetSingleton();
		const bool isFirstPerson = pcam && pcam->currentState && pcam->currentState->id == RE::CameraState::kFirstPerson;
		const bool inInterior = a_sharedData.InInterior != 0u;
		const bool interiorHasSun = inInterior && (a_sharedData.HasDirectionalShadows != 0u);

		const bool willSplitStage2 = a_splitStage2 && (doGi || doRefl);

		std::uint32_t skyIblSrv = kInvalidDescriptorIndex;
		if (_skyIblValid && _sharedSkyIbl && _sharedSkyIbl->resource12 && _sharedSkyIbl->srvIndex12 != kInvalidDescriptorIndex) {
			if (!willSplitStage2) {
				a_batch.Use(*_sharedSkyIbl, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			}
			skyIblSrv = _sharedSkyIbl->srvIndex12;
		}
		std::uint32_t prevSceneColorSrv = kInvalidDescriptorIndex;
		if ((doGi || doRefl) && !resetNow && _prevSceneColorValid && _sharedPrevSceneColor &&
			_sharedPrevSceneColor->resource12 && _sharedPrevSceneColor->srvIndex12 != kInvalidDescriptorIndex) {
			if (!willSplitStage2) {
				a_batch.Use(*_sharedPrevSceneColor, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			}
			prevSceneColorSrv = _sharedPrevSceneColor->srvIndex12;
		}

		std::uint32_t frameFlags = 0u;
		if (a_scene.HasAlphaAtlas())
			frameFlags |= 1u;
		if (gbufSrvs[1] != kInvalidDescriptorIndex)
			frameFlags |= 2u;  // Normal
		if (gbufSrvs[4] != kInvalidDescriptorIndex)
			frameFlags |= 4u;  // Material/Ambient
		if (gbufSrvs[3] != kInvalidDescriptorIndex)
			frameFlags |= 8u;  // MotionVectors
		if (gbufSrvs[2] != kInvalidDescriptorIndex)
			frameFlags |= 16u;  // Environment (WetPuddleMask)
		if (gbufSrvs[0] != kInvalidDescriptorIndex)
			frameFlags |= 32u;  // Albedo
		if (resetNow)
			frameFlags |= 64u;
		if (_cacheSlots.Valid())
			frameFlags |= 128u;
		if (interiorHasSun)
			frameFlags |= 256u;  // ShowSky interior with directional sunlight (e.g. broken skylight roof)
		if (skyIblSrv != kInvalidDescriptorIndex)
			frameFlags |= 512u;  // Real physical SkyIBL 4x1 SH available outdoors
		if (prevSceneColorSrv != kInvalidDescriptorIndex)
			frameFlags |= 1024u;  // Half-res HDR PrevSceneColor available for textured reflection hits

		camCb.RenderAndPrevDims[0] = a_renderWidth;
		camCb.RenderAndPrevDims[1] = a_renderHeight;
		camCb.RenderAndPrevDims[2] = _prevRenderW ? _prevRenderW : a_renderWidth;
		camCb.RenderAndPrevDims[3] = _prevRenderH ? _prevRenderH : a_renderHeight;
		camCb.FrameAndCounts[0] = _frameCounter;
		camCb.FrameAndCounts[1] = lightCount;
		camCb.FrameAndCounts[2] = isFirstPerson ? 0xDFu : 0xFFu;  // Skip bit 5 (1st-person body), keep bit 6 (non-shadow-caster) for GI/refl
		camCb.FrameAndCounts[3] = frameFlags;
		camCb.SceneSrvs[0] = a_scene.ActiveInstanceMetaSrv();
		camCb.SceneSrvs[1] = a_scene.MaterialBufferSrv();
		camCb.SceneSrvs[2] = a_scene.AlphaAtlasSrv();
		camCb.SceneSrvs[3] = hasCanonDepth ? _canonDepthSrv : kInvalidDescriptorIndex;
		camCb.GBufferSrvs[0] = gbufSrvs[0];
		camCb.GBufferSrvs[1] = gbufSrvs[1];
		camCb.GBufferSrvs[2] = gbufSrvs[2];
		camCb.GBufferSrvs[3] = gbufSrvs[3];
		camCb.ExtraSrvs[0] = gbufSrvs[4];
		camCb.ExtraSrvs[1] = (lightCount > 0u) ? _lightUploadSrv[a_frameSlot] : kInvalidDescriptorIndex;
		camCb.ExtraSrvs[2] = (lightCount > 0u) ? _coneUploadSrv[a_frameSlot] : kInvalidDescriptorIndex;
		camCb.ExtraSrvs[3] = (_prevDepthValid && _prevCanonDepth.Valid()) ? _prevCanonDepth.srv : kInvalidDescriptorIndex;
		camCb.ExtraSrvs2[0] = skyIblSrv;
		camCb.ExtraSrvs2[1] = prevSceneColorSrv;
		camCb.ExtraSrvs2[2] = _prevSceneColorW;
		camCb.ExtraSrvs2[3] = _prevSceneColorH;

		// Unified Atmosphere physical cloud-deck + 3D volumetric cloud occlusion transmittance (single physical model!).
		// Prevents overcast/thunderstorm RT reflections & RTGI from lighting off-screen geometry with clear-sky sunlight,
		// and lets RtSunShadowsCS skip wasted rays only when screen-wide 5x5 solar transmittance < 1.5%.
		float cloudBeamTrans = 1.0f;
		float cloudSunSkipTrans = 1.0f;
		float cloudSkyTrans = 1.0f;
		float cloudDeckShare = 0.0f;
		float cloudShadowStrength = 0.0f;
		if (!inInterior &&
			a_fo4Data.AtmosphereData[ATMOSPHERE_ROW_MOON].w > 1000.0f) {
			cloudShadowStrength = std::clamp(a_fo4Data.AtmosphereData[ATMOSPHERE_ROW_SHARES].x, 0.0f, 1.0f);
			if (a_fo4Data.AtmosphereData[ATMOSPHERE_ROW_LIGHT_SCALES].z > 0.5f) {
				cloudDeckShare = std::clamp(a_fo4Data.AtmosphereData[ATMOSPHERE_ROW_DECK].x, 0.0f, 1.0f);
				const bool isSunBeam = a_fo4Data.AtmosphereData[ATMOSPHERE_ROW_SUN_LIGHT].x >= a_fo4Data.AtmosphereData[ATMOSPHERE_ROW_MOON_LIGHT].x;
				const float directPass = std::clamp(
					isSunBeam ? a_fo4Data.AtmosphereData[ATMOSPHERE_ROW_DECK_LIGHT].x :
								a_fo4Data.AtmosphereData[ATMOSPHERE_ROW_DECK_LIGHT].z,
					0.0f, 1.0f);
				const float deckShadow = 1.0f - cloudDeckShare * (1.0f - directPass);
				cloudBeamTrans = std::lerp(1.0f, deckShadow, cloudShadowStrength);
				cloudSunSkipTrans = cloudBeamTrans;
				cloudSkyTrans = std::clamp(a_fo4Data.AtmosphereData[ATMOSPHERE_ROW_LIGHT_SCALES].y, 0.05f, 1.0f);
			}
			if (_volCloudOccValid && cloudShadowStrength > 1e-3f) {
				const float volCenterTrans = std::clamp(1.0f - _volCloudOccCenter * cloudShadowStrength, 0.0f, 1.0f);
				const float volWideTrans = std::clamp(1.0f - _volCloudOccMin5x5 * cloudShadowStrength, 0.0f, 1.0f);
				cloudBeamTrans = (std::min)(cloudBeamTrans, volCenterTrans);
				cloudSunSkipTrans = (std::min)(cloudSunSkipTrans, volWideTrans);
			}
		}
		camCb.CloudTransmittance = { cloudBeamTrans, cloudSkyTrans, cloudDeckShare, cloudSunSkipTrans };

		if (_prevCanonDepth.Valid()) {
			_prevCanonDepth.Transition(a_list4, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		}

		const auto upFrame = _backend->Descriptors().AllocateUpload(a_frameSlot, sizeof(RtFrameCBGpu), 256);
		if (!upFrame.Valid()) {
			if (hasCanonDepth) {
				D3D12_RESOURCE_BARRIER toCommon{};
				toCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				toCommon.Transition.pResource = _cachedCanonDepthRes.get();
				toCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
				toCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
				toCommon.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
				a_list4->ResourceBarrier(1, &toCommon);
			}
			return out;
		}
		std::memcpy(upFrame.cpuPtr, &camCb, sizeof(RtFrameCBGpu));

		_backend->Descriptors().BindGlobalHeaps(a_list4);
		a_list4->SetComputeRootSignature(_backend->ShaderPipeline().BindlessComputeRootSignature());
		a_list4->SetComputeRootConstantBufferView(D3D12ShaderPipeline::kFrameCbv, upFrame.gpuAddress);
		a_list4->SetComputeRootShaderResourceView(D3D12ShaderPipeline::kSceneTlasSrv, a_scene.TlasGpuAddress());

		const std::uint32_t atrousPasses = std::clamp(a_s.DenoiserPasses, 0u, 4u);

		// =========================================================================
		// 1. D2a + O3-1/O3-2/O3-4: DXR 1.1 Physical Sun/Moon Soft Shadows -> Shared t48
		//    + O3-4 DXR 1.1 Orthographic 3-Slice Sun Cascade Depth (512x512x3 R16_UNORM -> t18 / Skylighting / SSS)
		// =========================================================================
		const bool hasActiveSun = (!inInterior || interiorHasSun) &&
		                          ((camCb.SunColorAndMaxDist.x + camCb.SunColorAndMaxDist.y + camCb.SunColorAndMaxDist.z) > 1e-4f);
		const bool solidOvercast = (!inInterior && cloudSunSkipTrans < 0.015f);

		if (doSun && hasActiveSun && _sunCascadeDepthPso && _sharedSunCascades &&
			_sharedSunCascades->resource12 && _sharedSunCascades->uavIndex12 != kInvalidDescriptorIndex &&
			_sharedSunCascades->srv11) {
			constexpr std::array<float, kSunCascadeSlices> kHalfExtents{ 1800.0f, 7000.0f, 18200.0f };
			constexpr std::array<float, kSunCascadeSlices> kSplitEnds{ 1750.0f, 7000.0f, 18200.0f };
			if (solidOvercast && _sunCascValid && !resetNow) {
				// Solid screen-wide overcast cloud deck (<1.5% beam): reuse cached cascade matrices with 0 GPU dispatches!
				engine::SunCascadeSnapshot snap{};
				snap.count = kSunCascadeSlices;
				snap.overlap = 180.0f;
				snap.texture = _sharedSunCascades->texture11.get();
				for (std::uint32_t i = 0; i < kSunCascadeSlices; ++i) {
					snap.splitEnd[i] = kSplitEnds[i];
					snap.worldUnitsPerTexel[i] = (2.0f * kHalfExtents[i]) / static_cast<float>(kSunCascadeDim);
					snap.viewport[i] = { 0, static_cast<std::int32_t>(kSunCascadeDim), static_cast<std::int32_t>(kSunCascadeDim), 0 };
					snap.worldToShadow[i] = _sunCascMat[i];
				}
				out.sunCascadeSrv = _sharedSunCascades->srv11.get();
				out.sunCascadeSnapshot = snap;
				out.sunCascadeProduced = true;
			} else {
				a_timer.BeginScope(a_list4, a_timing, "D3D12::RT/SunCascadeDepth");

				const DirectX::XMFLOAT3 lightFwd{
					-camCb.SunDirAndTanRadius.x,
					-camCb.SunDirAndTanRadius.y,
					-camCb.SunDirAndTanRadius.z
				};
				DirectX::XMFLOAT3 lightRight{}, lightUp{};
				BuildDuffOrthonormalBasis(lightFwd, lightRight, lightUp);

				const DirectX::XMFLOAT3 camAbs{
					a_camera.ViewToWorld[0].w + a_camera.PosAdjust.x,
					a_camera.ViewToWorld[1].w + a_camera.PosAdjust.y,
					a_camera.ViewToWorld[2].w + a_camera.PosAdjust.z
				};
				const DirectX::XMFLOAT3 camFwd{
					a_camera.ViewToWorld[0].z,
					a_camera.ViewToWorld[1].z,
					a_camera.ViewToWorld[2].z
				};
				const float centerZ = camAbs.x * lightFwd.x + camAbs.y * lightFwd.y + camAbs.z * lightFwd.z;
				const float invSpan = 1.0f / (2.0f * kSunCascadeHalfDepth);

				constexpr std::array<float, kSunCascadeSlices> kMoveRefreshSq{ 0.0f, 250.0f * 250.0f, 700.0f * 700.0f };

				const DirectX::XMFLOAT3 curSunDir{
					camCb.SunDirAndTanRadius.x,
					camCb.SunDirAndTanRadius.y,
					camCb.SunDirAndTanRadius.z
				};
				const float sunDot = curSunDir.x * _sunCascDir.x + curSunDir.y * _sunCascDir.y + curSunDir.z * _sunCascDir.z;
				const bool refreshAll = resetNow || !_sunCascValid || (sunDot < 0.999995f);

				std::uint32_t sliceMask = 1u;  // Slice 0 (25.7 m near Water/SSS) always updates every frame!
				if (refreshAll) {
					sliceMask = 0x7u;
				} else {
					// Non-overlapping stagger: even frames update C1 (200 m box), frame%4==1 updates C2 (520 m box), frame%4==3 is C0-only!
					if ((_frameCounter & 1u) == 0u)
						sliceMask |= (1u << 1u);
					if ((_frameCounter & 3u) == 1u)
						sliceMask |= (1u << 2u);
					for (std::uint32_t i = 1u; i < kSunCascadeSlices; ++i) {
						const float dx = camAbs.x - _sunCascCamPos[i].x;
						const float dy = camAbs.y - _sunCascCamPos[i].y;
						const float dz = camAbs.z - _sunCascCamPos[i].z;
						if (dx * dx + dy * dy + dz * dz > kMoveRefreshSq[i])
							sliceMask |= (1u << i);
					}
				}

				SunCascadeDepthRC crc{};
				crc.outDepthUav = _sharedSunCascades->uavIndex12;
				crc.halfDepth = kSunCascadeHalfDepth;
				crc.centerZ = centerZ;

				engine::SunCascadeSnapshot snap{};
				snap.count = kSunCascadeSlices;
				snap.overlap = 180.0f;
				snap.texture = _sharedSunCascades->texture11.get();

				std::uint32_t activeCount = 0u;
				std::uint32_t packedSlices = 0u;
				float* const cascDst[3]{ crc.cascade0, crc.cascade1, crc.cascade2 };
				for (std::uint32_t i = 0; i < kSunCascadeSlices; ++i) {
					const float R = kHalfExtents[i];
					const float texelSize = (2.0f * R) / static_cast<float>(kSunCascadeDim);
					snap.splitEnd[i] = kSplitEnds[i];
					snap.worldUnitsPerTexel[i] = texelSize;
					snap.viewport[i] = { 0, static_cast<std::int32_t>(kSunCascadeDim), static_cast<std::int32_t>(kSunCascadeDim), 0 };

					if ((sliceMask & (1u << i)) == 0u) {
						// Publish the EXACT cached matrix from when slice i was last traced (zero drift/swimming!).
						snap.worldToShadow[i] = _sunCascMat[i];
						continue;
					}

					packedSlices |= (i << (16u + activeCount * 4u));
					++activeCount;

					const float fwdShift = R * 0.45f;
					const DirectX::XMFLOAT3 rawC{
						camAbs.x + camFwd.x * fwdShift,
						camAbs.y + camFwd.y * fwdShift,
						camAbs.z + camFwd.z * fwdShift
					};
					const float rawX = rawC.x * lightRight.x + rawC.y * lightRight.y + rawC.z * lightRight.z;
					const float rawY = rawC.x * lightUp.x + rawC.y * lightUp.y + rawC.z * lightUp.z;
					const float cx = std::floor(rawX / texelSize) * texelSize;
					const float cy = std::floor(rawY / texelSize) * texelSize;

					cascDst[i][0] = cx;
					cascDst[i][1] = cy;
					cascDst[i][2] = R;
					cascDst[i][3] = 0.0f;

					const float inv2R = 1.0f / (2.0f * R);
					DirectX::XMFLOAT4X4 m{};
					m.m[0][0] = lightRight.x * inv2R;
					m.m[1][0] = lightRight.y * inv2R;
					m.m[2][0] = lightRight.z * inv2R;
					m.m[3][0] = 0.5f - cx * inv2R;

					m.m[0][1] = -lightUp.x * inv2R;
					m.m[1][1] = -lightUp.y * inv2R;
					m.m[2][1] = -lightUp.z * inv2R;
					m.m[3][1] = 0.5f + cy * inv2R;

					m.m[0][2] = lightFwd.x * invSpan;
					m.m[1][2] = lightFwd.y * invSpan;
					m.m[2][2] = lightFwd.z * invSpan;
					m.m[3][2] = 0.5f - centerZ * invSpan;

					m.m[0][3] = 0.0f;
					m.m[1][3] = 0.0f;
					m.m[2][3] = 0.0f;
					m.m[3][3] = 1.0f;

					_sunCascMat[i] = m;
					_sunCascCamPos[i] = camAbs;
					snap.worldToShadow[i] = m;
				}
				_sunCascDir = curSunDir;
				_sunCascValid = true;
				crc.dimAndSlices = kSunCascadeDim | packedSlices | (activeCount << 28u);

				a_batch.Use(*_sharedSunCascades, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				a_list4->SetPipelineState(_sunCascadeDepthPso);
				a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &crc, 0);
				a_list4->Dispatch((kSunCascadeDim + 7u) / 8u, (kSunCascadeDim + 7u) / 8u, activeCount);

				out.sunCascadeSrv = _sharedSunCascades->srv11.get();
				out.sunCascadeSnapshot = snap;
				out.sunCascadeProduced = true;
				a_timer.EndScope(a_list4, a_timing, "D3D12::RT/SunCascadeDepth");
			}
		}

		if (doSun && _sharedSunMask && _sharedSunMask->uavIndex12 != kInvalidDescriptorIndex &&
			_sunRaw.Valid() && _sunHist[0].Valid() && _sunHist[1].Valid() &&
			_sunPing.Valid() && _sunPing2.Valid() && _sunTileMask.Valid()) {
			const bool sunZeroRayFrame = (!hasActiveSun || solidOvercast);
			const bool sunAlreadyCleanUnshadowed =
				sunZeroRayFrame && _sunOvercastClean && !resetNow &&
				_sunOvercastW == sunActW && _sunOvercastH == sunActH &&
				_sunOvercastHalf == a_s.HalfResSunShadows;

			if (sunAlreadyCleanUnshadowed) {
				// _sharedSunMask already holds clean 1.0 across all pixels from prior overcast/no-sun frame: 0.000 ms GPU!
				out.sunShadowSrv = _sharedSunMask->srv11.get();
				out.sunProduced = (out.sunShadowSrv != nullptr);
				out.sunHalfRes = a_s.HalfResSunShadows;
				out.sunActiveW = sunActW;
				out.sunActiveH = sunActH;
			} else {
				a_timer.BeginScope(a_list4, a_timing, "D3D12::RT/SunShadows");

				const std::uint32_t currIdx = _sunHistIdx & 1u;
				const std::uint32_t prevIdx = 1u - currIdx;
				const std::uint32_t gx = (sunActW + 7u) / 8u;
				const std::uint32_t gy = (sunActH + 7u) / 8u;

				// Phase O3-2: Zero-copy adopt live TerrainShadows heightmap for full mountain-shadow early-out (0 rays traced!).
				std::uint32_t terraSrv = kInvalidDescriptorIndex;
				render::TerraOccSettings terraSettings{};
				if (!inInterior) {
					RefreshTerrainShadowAdoption();
					if (auto* ts = TerrainShadows::GetSingleton();
						ts && ts->TryGetActiveTerraOccSettings(terraSettings) &&
						_adoptedTerraShadow && _adoptedTerraShadow->resource12 &&
						_adoptedTerraShadow->srvIndex12 != kInvalidDescriptorIndex) {
						a_batch.Use(*_adoptedTerraShadow, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
						terraSrv = _adoptedTerraShadow->srvIndex12;
					}
				}

				// 1a. Trace raw 1-spp sun cone ray (with TerrainShadows early-out & prevTileMask deep-shadow fast any-hit!)
				BarrierBatch bb;
				bb.Add(_sunRaw, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				if (!resetNow) {
					bb.Add(_sunHist[prevIdx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					bb.Add(_sunTileMask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				}
				bb.Flush(a_list4);
				SunShadowRC trc{};
				trc.width = sunActW;
				trc.height = sunActH;
				trc.outRawUav = _sunRaw.uav;
				trc.flags = a_s.HalfResSunShadows ? 1u : 0u;
				trc.prevTileMaskSrv = resetNow ? kInvalidDescriptorIndex : _sunTileMask.srv;
				trc.prevSunHistSrv = resetNow ? kInvalidDescriptorIndex : _sunHist[prevIdx].srv;
				trc.terraShadowSrv = terraSrv;
				trc.terraScaleOffset[0] = terraSettings.Scale[0];
				trc.terraScaleOffset[1] = terraSettings.Scale[1];
				trc.terraScaleOffset[2] = terraSettings.Offset[0];
				trc.terraScaleOffset[3] = terraSettings.Offset[1];
				trc.terraZRangeBlur[0] = terraSettings.ZRange[0];
				trc.terraZRangeBlur[1] = terraSettings.ZRange[1];
				trc.terraZRangeBlur[2] = (std::min)(terraSettings.ZBlur, 256.0f);
				trc.terraZRangeBlur[3] = 0.0f;
				a_list4->SetPipelineState(_sunTracePso);
				a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &trc, 0);
				a_list4->Dispatch(gx, gy, 1);

				// 1b. Cooperative 10x10 FP16 LDS temporal variance stabilization + 8x8 tile classification
				bb.Add(_sunRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				bb.Add(_sunHist[prevIdx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				bb.Add(_sunHist[currIdx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				bb.Add(_sunTileMask, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				bb.Flush(a_list4);

				ShadowDenoiseRC drc{};
				drc.mode = 0u;
				drc.width = sunActW;
				drc.height = sunActH;
				drc.src0Srv = _sunRaw.srv;
				// On sun-off / solid-overcast zero-ray frames, drop stale shadow history immediately so
				// _sharedSunMask clears to clean 1.0 on frame 1 instead of latching blended ghost shadows!
				drc.src1Srv = (resetNow || sunZeroRayFrame) ? kInvalidDescriptorIndex : _sunHist[prevIdx].srv;
				drc.dst0Uav = _sunHist[currIdx].uav;
				drc.dst1Uav = _sunTileMask.uav;
				drc.maxHistFrames = 6u;
				drc.flags = a_s.HalfResSunShadows ? 1u : 0u;
				a_list4->SetPipelineState(_shadowDenoisePso);
				a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &drc, 0);
				a_list4->Dispatch(gx, gy, 1);

				// 1c. Penumbra-guided A-Trous passes with STRICT history isolation:
				//     Pass 0 reads _sunHist[currIdx] -> writes _sunPing; Pass 1+ ping-pongs strictly between
				//     _sunPing <-> _sunPing2 (never overwriting _sunHist[currIdx]!), and final pass fuses into _sharedSunMask.
				PrivateTexture* curSrc = &_sunHist[currIdx];
				PrivateTexture* curDst = &_sunPing;
				const std::uint32_t sunAtrous = sunZeroRayFrame ? 0u : (std::min)(atrousPasses, 3u);
				const bool fuseSunPack = (sunAtrous > 0u);
				if (sunAtrous == 0u) {
					bb.Add(_sunTileMask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				}
				for (std::uint32_t p = 0; p < sunAtrous; ++p) {
					const bool isFusedLast = fuseSunPack && (p + 1u == sunAtrous);
					if (p == 0u) {
						bb.Add(_sunTileMask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					}
					bb.Add(*curSrc, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					if (!isFusedLast) {
						bb.Add(*curDst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					}
					bb.Flush(a_list4);
					if (isFusedLast) {
						a_batch.Use(*_sharedSunMask, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					}
					ShadowDenoiseRC arc{};
					arc.mode = 1u;
					arc.width = sunActW;
					arc.height = sunActH;
					arc.src0Srv = curSrc->srv;
					arc.src1Srv = _sunTileMask.srv;
					arc.dst0Uav = isFusedLast ? _sharedSunMask->uavIndex12 : curDst->uav;
					arc.stepSize = 1u << p;
					arc.flags = (a_s.HalfResSunShadows ? 1u : 0u) | (isFusedLast ? 4u : 0u);
					a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &arc, 0);
					a_list4->Dispatch(gx, gy, 1);
					if (!isFusedLast) {
						curSrc = curDst;
						curDst = (curSrc == &_sunPing) ? &_sunPing2 : &_sunPing;
					}
				}

				// 1d. Standalone final pack fallback ONLY when sunAtrous == 0.
				if (!fuseSunPack) {
					bb.Add(*curSrc, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					bb.Flush(a_list4);
					a_batch.Use(*_sharedSunMask, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					ShadowDenoiseRC prc{};
					prc.mode = 2u;
					prc.width = sunActW;
					prc.height = sunActH;
					prc.src0Srv = curSrc->srv;
					prc.src1Srv = _sunTileMask.srv;
					prc.dst0Uav = _sharedSunMask->uavIndex12;
					prc.flags = a_s.HalfResSunShadows ? 1u : 0u;
					a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &prc, 0);
					a_list4->Dispatch(gx, gy, 1);
				}

				_sunHistIdx = prevIdx;
				_sunOvercastClean = sunZeroRayFrame;
				_sunOvercastW = sunActW;
				_sunOvercastH = sunActH;
				_sunOvercastHalf = a_s.HalfResSunShadows;
				out.sunShadowSrv = _sharedSunMask->srv11.get();
				out.sunProduced = (out.sunShadowSrv != nullptr);
				out.sunHalfRes = a_s.HalfResSunShadows;
				out.sunActiveW = sunActW;
				out.sunActiveH = sunActH;
				a_timer.EndScope(a_list4, a_timing, "D3D12::RT/SunShadows");
			}
		} else {
			_sunOvercastClean = false;
		}

		// =========================================================================
		// 2. D2a: DXR 1.1 Per-Light Local Soft Shadows -> Shared t62/t63
		//    Mode 0 (1-spp area-light trace) -> Mode 1 (tag-matched temporal + 3x3 variance clamp)
		//    -> Mode 2 x 2 passes (resolution-independent geo-normal + plane-distance A-Trous)
		// =========================================================================
		if (doLocal &&
			_sharedLocalTags[0] && _sharedLocalTags[0]->srvIndex12 != kInvalidDescriptorIndex && _sharedLocalTags[0]->uavIndex12 != kInvalidDescriptorIndex &&
			_sharedLocalTags[1] && _sharedLocalTags[1]->srvIndex12 != kInvalidDescriptorIndex && _sharedLocalTags[1]->uavIndex12 != kInvalidDescriptorIndex &&
			_sharedLocalVis[0] && _sharedLocalVis[0]->srvIndex12 != kInvalidDescriptorIndex && _sharedLocalVis[0]->uavIndex12 != kInvalidDescriptorIndex &&
			_sharedLocalVis[1] && _sharedLocalVis[1]->srvIndex12 != kInvalidDescriptorIndex && _sharedLocalVis[1]->uavIndex12 != kInvalidDescriptorIndex &&
			_localRawTags.Valid() && _localRawVis.Valid() && _localPingVis.Valid()) {
			a_timer.BeginScope(a_list4, a_timing, "D3D12::RT/LocalShadows");

			const std::uint32_t currIdx = _localHistIdx & 1u;
			const std::uint32_t prevIdx = 1u - currIdx;
			const std::uint32_t gx = (localActW + 7u) / 8u;
			const std::uint32_t gy = (localActH + 7u) / 8u;

			// 2a. Mode 0: Trace raw 1-spp area-light rays -> _localRawTags / _localRawVis
			BarrierBatch bb;
			bb.Add(_localRawTags, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			bb.Add(_localRawVis, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			bb.Flush(a_list4);

			LocalShadowRC lrc{};
			lrc.mode = 0u;
			lrc.width = localActW;
			lrc.height = localActH;
			lrc.rawTagsSrvOrUav = _localRawTags.uav;
			lrc.rawVisSrvOrUav = _localRawVis.uav;
			lrc.flags = a_s.HalfResLocalShadows ? 1u : 0u;
			lrc.lightRadiusUnits = std::clamp(a_s.LocalLightRadiusCm, 2.0f, 40.0f) * (kUnitsPerMeter * 0.01f);
			lrc.maxHistFrames = 6u;
			a_list4->SetPipelineState(_localTracePso);
			a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &lrc, 0);
			a_list4->Dispatch(gx, gy, 1);

			// 2b. Mode 1: Tag-matched temporal accumulation + 3x3 moment clamp -> _sharedLocalTags[curr] & _localPingVis
			bb.Add(_localRawTags, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			bb.Add(_localRawVis, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			bb.Add(_localPingVis, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			bb.Flush(a_list4);
			a_batch.Use(*_sharedLocalTags[prevIdx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			a_batch.Use(*_sharedLocalVis[prevIdx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			a_batch.Use(*_sharedLocalTags[currIdx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

			LocalShadowRC trc = lrc;
			trc.mode = 1u;
			trc.rawTagsSrvOrUav = _localRawTags.srv;
			trc.rawVisSrvOrUav = _localRawVis.srv;
			trc.prevTagsSrv = resetNow ? kInvalidDescriptorIndex : _sharedLocalTags[prevIdx]->srvIndex12;
			trc.prevVisSrv = resetNow ? kInvalidDescriptorIndex : _sharedLocalVis[prevIdx]->srvIndex12;
			trc.outTagsUav = _sharedLocalTags[currIdx]->uavIndex12;
			trc.outVisUav = _localPingVis.uav;
			a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &trc, 0);
			a_list4->Dispatch(gx, gy, 1);

			// 2c. Mode 2 Pass 0 (step=1): geo-normal + plane-distance tag-matched A-Trous (_localPingVis -> _localRawVis)
			_sharedLocalTags[currIdx]->Transition(a_list4, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			bb.Add(_localPingVis, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			bb.Add(_localRawVis, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			bb.Flush(a_list4);

			LocalShadowRC a0 = lrc;
			a0.mode = 2u;
			a0.rawTagsSrvOrUav = _sharedLocalTags[currIdx]->srvIndex12;
			a0.rawVisSrvOrUav = _localPingVis.srv;
			a0.outVisUav = _localRawVis.uav;
			a0.stepSize = 1u;
			a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &a0, 0);
			a_list4->Dispatch(gx, gy, 1);

			// 2d. Mode 2 Pass 1 (step=2): second A-Trous pass (_localRawVis -> _sharedLocalVis[curr])
			_localRawVis.Transition(a_list4, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			a_batch.Use(*_sharedLocalVis[currIdx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

			LocalShadowRC a1 = a0;
			a1.rawVisSrvOrUav = _localRawVis.srv;
			a1.outVisUav = _sharedLocalVis[currIdx]->uavIndex12;
			a1.stepSize = 2u;
			a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &a1, 0);
			a_list4->Dispatch(gx, gy, 1);

			_localHistIdx = prevIdx;
			out.localTagsSrv = _sharedLocalTags[currIdx]->srv11.get();
			out.localVisSrv = _sharedLocalVis[currIdx]->srv11.get();
			out.localProduced = (out.localTagsSrv != nullptr && out.localVisSrv != nullptr);
			out.localHalfRes = a_s.HalfResLocalShadows;
			out.localActiveW = localActW;
			out.localActiveH = localActH;
			a_timer.EndScope(a_list4, a_timing, "D3D12::RT/LocalShadows");
		}

		// Populate Stage 2 handoff context.
		a_outStage.hasPendingStage2 = willSplitStage2;
		a_outStage.doGi = doGi;
		a_outStage.doRestirGi = doRestirGi;
		a_outStage.doRefl = doRefl;
		a_outStage.hasCanonDepth = hasCanonDepth;
		a_outStage.resetNow = resetNow;
		a_outStage.lightGridBuilt = lightGridBuilt;
		a_outStage.frameSlot = a_frameSlot;
		a_outStage.renderWidth = a_renderWidth;
		a_outStage.renderHeight = a_renderHeight;
		a_outStage.giActW = giActW;
		a_outStage.giActH = giActH;
		a_outStage.reflActW = reflActW;
		a_outStage.reflActH = reflActH;
		a_outStage.atrousPasses = atrousPasses;
		a_outStage.gridOriginX = gridOriginX;
		a_outStage.gridOriginY = gridOriginY;
		a_outStage.gridOriginZ = gridOriginZ;
		a_outStage.gridInvCell = gridInvCell;
		a_outStage.reflBlendWeight = a_reflBlendWeight;
		a_outStage.frameCbGpuAddress = upFrame.gpuAddress;
		a_outStage.tlasGpuAddress = a_scene.TlasGpuAddress();
		a_outStage.effectiveSettings = a_s;

		if (willSplitStage2) {
			// Return shared CanonicalDepth to COMMON at the Stage 1 command-list boundary so D3D12 Debug Layer
			// and Stage 2 entry transition both see an exact COMMON state.
			if (hasCanonDepth) {
				D3D12_RESOURCE_BARRIER toCommon{};
				toCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				toCommon.Transition.pResource = _cachedCanonDepthRes.get();
				toCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
				toCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
				toCommon.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
				a_list4->ResourceBarrier(1, &toCommon);
			}
			return out;
		}

		// Single-batch inline fallback: run Stage 2 (RadianceCache + RTGI + Reflections + PrevDepthCopy) right now.
		RecordRadianceStage(a_list4, a_outStage, out, a_batch, a_timer, a_timing, /*a_rebindRootAndSharedInputs=*/false);
		return out;
	}

	void RtDenoiser::RecordRadianceStage(
		ID3D12GraphicsCommandList4* a_list4,
		const RtStageContext& a_stage,
		RtPassOutputs& out,
		InteropBatchScope& a_batch,
		D3D12MultiQueueTimer& a_timer,
		D3D12MultiQueueTimer::Record& a_timing,
		bool a_rebindRootAndSharedInputs) noexcept
	{
		if (!_initialized || !_backend || !a_list4) {
			return;
		}

		const bool doGi = a_stage.doGi;
		const bool doRestirGi = a_stage.doRestirGi;
		const bool doRefl = a_stage.doRefl;
		const bool hasCanonDepth = a_stage.hasCanonDepth && (_cachedCanonDepthRes != nullptr);
		const bool resetNow = a_stage.resetNow;
		const bool lightGridBuilt = a_stage.lightGridBuilt;
		const std::uint32_t a_frameSlot = a_stage.frameSlot;
		const std::uint32_t a_renderWidth = a_stage.renderWidth;
		const std::uint32_t a_renderHeight = a_stage.renderHeight;
		const std::uint32_t giActW = a_stage.giActW;
		const std::uint32_t giActH = a_stage.giActH;
		const std::uint32_t reflActW = a_stage.reflActW;
		const std::uint32_t reflActH = a_stage.reflActH;
		const std::uint32_t atrousPasses = a_stage.atrousPasses;
		const float gridOriginX = a_stage.gridOriginX;
		const float gridOriginY = a_stage.gridOriginY;
		const float gridOriginZ = a_stage.gridOriginZ;
		const float gridInvCell = a_stage.gridInvCell;
		const float a_reflBlendWeight = a_stage.reflBlendWeight;
		const Settings& a_s = a_stage.effectiveSettings;

		if (a_rebindRootAndSharedInputs) {
			if (hasCanonDepth) {
				D3D12_RESOURCE_BARRIER toSrv{};
				toSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				toSrv.Transition.pResource = _cachedCanonDepthRes.get();
				toSrv.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
				toSrv.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
				toSrv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
				a_list4->ResourceBarrier(1, &toSrv);
			}
			for (std::uint32_t i = 0; i < 5u; ++i) {
				if (auto* gb = _backend->GetAdoptedGBufferTarget(i); gb && gb->resource12 && gb->srvIndex12 != kInvalidDescriptorIndex) {
					a_batch.Use(*gb, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				}
			}
			if (_skyIblValid && _sharedSkyIbl && _sharedSkyIbl->resource12 && _sharedSkyIbl->srvIndex12 != kInvalidDescriptorIndex) {
				a_batch.Use(*_sharedSkyIbl, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			}
			if ((doGi || doRefl) && !resetNow && _prevSceneColorValid && _sharedPrevSceneColor &&
				_sharedPrevSceneColor->resource12 && _sharedPrevSceneColor->srvIndex12 != kInvalidDescriptorIndex) {
				a_batch.Use(*_sharedPrevSceneColor, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			}
			if (_prevCanonDepth.Valid()) {
				_prevCanonDepth.Transition(a_list4, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			}
			_backend->Descriptors().BindGlobalHeaps(a_list4);
			a_list4->SetComputeRootSignature(_backend->ShaderPipeline().BindlessComputeRootSignature());
			a_list4->SetComputeRootConstantBufferView(D3D12ShaderPipeline::kFrameCbv, a_stage.frameCbGpuAddress);
			a_list4->SetComputeRootShaderResourceView(D3D12ShaderPipeline::kSceneTlasSrv, a_stage.tlasGpuAddress);
		}

		// =========================================================================
		// 3. D2b + O3-2/O3-3: Surface-Anchored Spatial Hash Radiance Cache (3D Light Grid + targeted UAV barriers)
		// =========================================================================
		if ((doGi || doRefl) && _cacheSlots.Valid() && _cacheActiveList.Valid() && _cacheCounter.Valid() && _zeroCounterUpload) {
			a_timer.BeginScope(a_list4, a_timing, "D3D12::RT/RadianceCache");

			_cacheCounter.Transition(a_list4, D3D12_RESOURCE_STATE_COPY_DEST);
			a_list4->CopyBufferRegion(_cacheCounter.resource.get(), 0, _zeroCounterUpload.get(), 0, 16);
			BarrierBatch bb;
			bb.Add(_cacheCounter, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			bb.Add(_cacheSlots, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			bb.Add(_cacheActiveList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			bb.Flush(a_list4);

			const std::uint32_t maxRays = std::clamp(a_s.CacheMaxRaysPerFrame, 8192u, 131072u);
			constexpr std::uint32_t kRaysPerCell = 4u;
			CacheRC crc{};
			crc.mode = 0u;
			crc.cacheSlotsUav = _cacheSlots.uav;
			crc.activeListUav = _cacheActiveList.uav;
			crc.counterUav = _cacheCounter.uav;
			crc.maxRaysPerFrame = maxRays;
			crc.raysPerCell = kRaysPerCell;
			crc.maxHistory = 12u;
			crc.lightGridSrv = lightGridBuilt ? _lightGridSrv[a_frameSlot] : kInvalidDescriptorIndex;
			crc.gridOriginX = gridOriginX;
			crc.gridOriginY = gridOriginY;
			crc.gridOriginZ = gridOriginZ;
			crc.gridInvCellSize = lightGridBuilt ? gridInvCell : 0.0f;

			a_list4->SetPipelineState(_radianceCachePso);
			a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &crc, 0);
			a_list4->Dispatch(kCacheNumSlots / 64u, 1, 1);
			EmitTargetedUavBarriers(a_list4, { _cacheSlots.resource.get(), _cacheActiveList.resource.get(), _cacheCounter.resource.get() });

			if (!resetNow) {
				crc.mode = 1u;
				a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &crc, 0);
				const std::uint32_t maxCells = (std::max)(maxRays / kRaysPerCell, 1u);
				a_list4->Dispatch((maxCells + 63u) / 64u, 1, 1);
				EmitTargetedUavBarriers(a_list4, { _cacheSlots.resource.get() });
			}

			a_timer.EndScope(a_list4, a_timing, "D3D12::RT/RadianceCache");
		}

		// =========================================================================
		// 4. D2b + DXR 2.0: 1-spp RTGI -> Optional ReSTIR GI -> History-Isolated ReBLUR Denoiser -> Shared t123
		// =========================================================================
		if (doGi && _sharedGiOut && _sharedGiOut->uavIndex12 != kInvalidDescriptorIndex &&
			_giRaw.Valid() && _giHist[0].Valid() && _giHist[1].Valid() &&
			_giMom[0].Valid() && _giMom[1].Valid() &&
			_radiancePing.Valid() && _radiancePing2.Valid() &&
			_radianceMomPing.Valid() && _radianceMomPing2.Valid()) {
			a_timer.BeginScope(a_list4, a_timing, "D3D12::RT/RTGI");

			const std::uint32_t currIdx = _giHistIdx & 1u;
			const std::uint32_t prevIdx = 1u - currIdx;
			const std::uint32_t gx = (giActW + 7u) / 8u;
			const std::uint32_t gy = (giActH + 7u) / 8u;
			const bool runRestir = doRestirGi && _giReservoirs[0].Valid() && _giReservoirs[1].Valid();
			const std::uint32_t resCurrIdx = _giResIdx & 1u;
			const std::uint32_t resPrevIdx = 1u - resCurrIdx;

			// 4a. Primary cosine-hemisphere 1-spp GI trace (screen-space PrevSceneColor + SHaRC cache + optional initial ReSTIR reservoir)
			BarrierBatch bb;
			bb.Add(_giRaw, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			bb.Add(_cacheSlots, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			if (runRestir) {
				bb.Add(_giReservoirs[resCurrIdx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			}
			bb.Flush(a_list4);
			GiTraceRC grc{};
			grc.width = giActW;
			grc.height = giActH;
			grc.cacheSlotsUav = _cacheSlots.uav;
			grc.outRawUav = _giRaw.uav;
			grc.flags = (a_s.HalfResGi ? 1u : 0u) | (runRestir ? 2u : 0u);
			grc.lightGridSrv = lightGridBuilt ? _lightGridSrv[a_frameSlot] : kInvalidDescriptorIndex;
			grc.gridOriginX = gridOriginX;
			grc.gridOriginY = gridOriginY;
			grc.gridOriginZ = gridOriginZ;
			grc.gridInvCellSize = lightGridBuilt ? gridInvCell : 0.0f;
			grc.outReservoirUav = runRestir ? _giReservoirs[resCurrIdx].uav : kInvalidDescriptorIndex;
			grc.reservoirStride = _giResStride;
			a_list4->SetPipelineState(_giTracePso);
			a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &grc, 0);
			a_list4->Dispatch(gx, gy, 1);

			// 4a-bis. DXR 2.0 Pure GPL-3.0 ReSTIR GI (Mode 0 in-place temporal reuse -> Mode 1 4-tap spatial + visibility verify)
			if (runRestir) {
				a_timer.BeginScope(a_list4, a_timing, "D3D12::RT/ReSTIR_GI");
				EmitTargetedUavBarriers(a_list4, { _giReservoirs[resCurrIdx].resource.get() });
				if (_giResValid && !resetNow) {
					bb.Add(_giReservoirs[resPrevIdx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					bb.Flush(a_list4);
				}

				RestirGiRC rgrc{};
				rgrc.mode = 0u;
				rgrc.width = giActW;
				rgrc.height = giActH;
				rgrc.stride = _giResStride;
				rgrc.prevWidth = _prevGiActW ? _prevGiActW : giActW;
				rgrc.prevHeight = _prevGiActH ? _prevGiActH : giActH;
				rgrc.initReservoirSrv = kInvalidDescriptorIndex;
				rgrc.prevReservoirSrv = (_giResValid && !resetNow) ? _giReservoirs[resPrevIdx].srv : kInvalidDescriptorIndex;
				rgrc.outReservoirUav = _giReservoirs[resCurrIdx].uav;
				rgrc.outRawUav = _giRaw.uav;
				rgrc.maxTemporalM = 16u;
				rgrc.flags = a_s.HalfResGi ? 1u : 0u;
				a_list4->SetPipelineState(_restirGiPso);
				a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &rgrc, 0);
				a_list4->Dispatch(gx, gy, 1);

				bb.Add(_giReservoirs[resCurrIdx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				bb.Flush(a_list4);

				rgrc.mode = 1u;
				rgrc.initReservoirSrv = _giReservoirs[resCurrIdx].srv;
				rgrc.prevReservoirSrv = kInvalidDescriptorIndex;
				rgrc.outReservoirUav = kInvalidDescriptorIndex;
				a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &rgrc, 0);
				a_list4->Dispatch(gx, gy, 1);

				_giResIdx = resPrevIdx;
				_prevGiActW = giActW;
				_prevGiActH = giActH;
				_giResValid = true;
				a_timer.EndScope(a_list4, a_timing, "D3D12::RT/ReSTIR_GI");
			} else {
				_giResValid = false;
			}

			// 4b. Temporal accumulation + YCoCg variance clamping
			bb.Add(_giRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			bb.Add(_giHist[prevIdx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			bb.Add(_giMom[prevIdx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			bb.Add(_giHist[currIdx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			bb.Add(_giMom[currIdx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			bb.Flush(a_list4);

			RadianceDenoiseRC rdc{};
			rdc.mode = 0u;
			rdc.width = giActW;
			rdc.height = giActH;
			rdc.src0Srv = _giRaw.srv;
			rdc.src1Srv = resetNow ? kInvalidDescriptorIndex : _giHist[prevIdx].srv;
			rdc.src2Srv = resetNow ? kInvalidDescriptorIndex : _giMom[prevIdx].srv;
			rdc.src3Srv = kInvalidDescriptorIndex;
			rdc.dst0Uav = _giHist[currIdx].uav;
			rdc.dst1Uav = _giMom[currIdx].uav;
			rdc.maxHistFrames = 20u;
			rdc.flags = a_s.HalfResGi ? 1u : 0u;
			rdc.temporalStability = std::clamp(a_s.TemporalStability, 0.0f, 0.96f);
			a_list4->SetPipelineState(_radianceDenoisePso);
			a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &rdc, 0);
			a_list4->Dispatch(gx, gy, 1);

			// 4c. Hit-distance-guided ReBLUR A-Trous passes with STRICT history isolation:
			//     Pass 0 reads _giHist[currIdx] -> writes _radiancePing; Pass 1+ alternates strictly between
			//     _radiancePing <-> _radiancePing2 (never corrupting _giHist[currIdx] / _giMom[currIdx]!).
			PrivateTexture* curVal = &_giHist[currIdx];
			PrivateTexture* dstVal = &_radiancePing;
			PrivateTexture* curMom = &_giMom[currIdx];
			PrivateTexture* dstMom = &_radianceMomPing;
			const bool fuseGiPack = (atrousPasses > 0u);
			for (std::uint32_t p = 0; p < atrousPasses; ++p) {
				const bool isFusedLast = fuseGiPack && (p + 1u == atrousPasses);
				bb.Add(*curVal, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				bb.Add(*curMom, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				if (!isFusedLast) {
					bb.Add(*dstVal, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					bb.Add(*dstMom, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				}
				bb.Flush(a_list4);
				if (isFusedLast) {
					a_batch.Use(*_sharedGiOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				}
				RadianceDenoiseRC arc{};
				arc.mode = 1u;
				arc.width = giActW;
				arc.height = giActH;
				arc.src0Srv = curVal->srv;
				arc.src1Srv = curMom->srv;
				arc.src2Srv = _giRaw.srv;  // ReBLUR diffuse hit-distance contact hardening (.a = hitDistUnits)
				arc.dst0Uav = isFusedLast ? _sharedGiOut->uavIndex12 : dstVal->uav;
				arc.dst1Uav = isFusedLast ? kInvalidDescriptorIndex : dstMom->uav;
				arc.stepSize = 1u << p;
				arc.flags = (a_s.HalfResGi ? 1u : 0u) | (isFusedLast ? 4u : 0u);
				a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &arc, 0);
				a_list4->Dispatch(gx, gy, 1);
				if (!isFusedLast) {
					curVal = dstVal;
					curMom = dstMom;
					dstVal = (curVal == &_radiancePing) ? &_radiancePing2 : &_radiancePing;
					dstMom = (curMom == &_radianceMomPing) ? &_radianceMomPing2 : &_radianceMomPing;
				}
			}

			// 4d. Standalone final pack fallback ONLY when atrousPasses == 0.
			if (!fuseGiPack) {
				curVal->Transition(a_list4, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				a_batch.Use(*_sharedGiOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				RadianceDenoiseRC prc{};
				prc.mode = 2u;
				prc.width = giActW;
				prc.height = giActH;
				prc.src0Srv = curVal->srv;
				prc.dst0Uav = _sharedGiOut->uavIndex12;
				prc.flags = a_s.HalfResGi ? 1u : 0u;
				a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &prc, 0);
				a_list4->Dispatch(gx, gy, 1);
			}

			_giHistIdx = prevIdx;
			out.giSrv = _sharedGiOut->srv11.get();
			out.giProduced = (out.giSrv != nullptr);
			out.giHalfRes = a_s.HalfResGi;
			out.giActiveW = giActW;
			out.giActiveH = giActH;
			a_timer.EndScope(a_list4, a_timing, "D3D12::RT/RTGI");
		}

		// =========================================================================
		// 5. D2c: 1-spp GGX VNDF Hardware RT Reflections -> Shared t46
		// =========================================================================
		if (doRefl && _sharedReflOut && _sharedReflOut->uavIndex12 != kInvalidDescriptorIndex &&
			_reflRaw.Valid() && _reflHit.Valid() && _reflHist[0].Valid() &&
			_reflHist[1].Valid() && _reflMom[0].Valid() && _reflMom[1].Valid() &&
			_radiancePing.Valid() && _radiancePing2.Valid() &&
			_radianceMomPing.Valid() && _radianceMomPing2.Valid()) {
			a_timer.BeginScope(a_list4, a_timing, "D3D12::RT/Reflections");

			const std::uint32_t currIdx = _reflHistIdx & 1u;
			const std::uint32_t prevIdx = 1u - currIdx;
			const std::uint32_t gx = (reflActW + 7u) / 8u;
			const std::uint32_t gy = (reflActH + 7u) / 8u;

			BarrierBatch bb;
			bb.Add(_reflRaw, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			bb.Add(_reflHit, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			bb.Add(_cacheSlots, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			bb.Flush(a_list4);
			if (doGi && _cacheSlots.Valid()) {
				// Ensure RtGiTraceCS cache slot insertions (KeyLo/KeyHi/AnchorPos) are globally visible before RtReflectionsCS probes!
				EmitTargetedUavBarriers(a_list4, { _cacheSlots.resource.get() });
			}

			ReflTraceRC rrc{};
			rrc.width = reflActW;
			rrc.height = reflActH;
			rrc.cacheSlotsUav = _cacheSlots.uav;
			rrc.outRawUav = _reflRaw.uav;
			rrc.outHitDataUav = _reflHit.uav;
			rrc.flags = a_s.HalfResReflections ? 1u : 0u;
			rrc.maxRoughness = std::clamp(a_s.ReflectionMaxRoughness, 0.15f, 0.85f);
			rrc.maxDistUnits = std::clamp(a_s.ReflectionMaxDistM, 50.0f, 1500.0f) * kUnitsPerMeter;
			rrc.lightGridSrv = lightGridBuilt ? _lightGridSrv[a_frameSlot] : kInvalidDescriptorIndex;
			rrc.gridOriginX = gridOriginX;
			rrc.gridOriginY = gridOriginY;
			rrc.gridOriginZ = gridOriginZ;
			rrc.gridInvCellSize = lightGridBuilt ? gridInvCell : 0.0f;
			rrc.blendWeight = std::clamp(a_reflBlendWeight, 0.0f, 1.0f);
			a_list4->SetPipelineState(_reflTracePso);
			a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &rrc, 0);
			a_list4->Dispatch(gx, gy, 1);

			// Temporal accumulation with virtual-hit-point parallax reprojection
			bb.Add(_reflRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			bb.Add(_reflHit, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			bb.Add(_reflHist[prevIdx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			bb.Add(_reflMom[prevIdx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			bb.Add(_reflHist[currIdx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			bb.Add(_reflMom[currIdx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			bb.Flush(a_list4);

			const std::uint32_t specFlags = (a_s.HalfResReflections ? 1u : 0u) | 2u;
			RadianceDenoiseRC rdc{};
			rdc.mode = 0u;
			rdc.width = reflActW;
			rdc.height = reflActH;
			rdc.src0Srv = _reflRaw.srv;
			rdc.src1Srv = resetNow ? kInvalidDescriptorIndex : _reflHist[prevIdx].srv;
			rdc.src2Srv = resetNow ? kInvalidDescriptorIndex : _reflMom[prevIdx].srv;
			rdc.src3Srv = _reflHit.srv;
			rdc.dst0Uav = _reflHist[currIdx].uav;
			rdc.dst1Uav = _reflMom[currIdx].uav;
			rdc.maxHistFrames = 16u;
			rdc.flags = specFlags;
			rdc.temporalStability = std::clamp(a_s.TemporalStability, 0.0f, 0.96f);
			a_list4->SetPipelineState(_radianceDenoisePso);
			a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &rdc, 0);
			a_list4->Dispatch(gx, gy, 1);

			// Roughness-adaptive A-Trous passes (Phase P5-D: fused final pack into shared t46 for ALL pass counts > 0!)
			PrivateTexture* curVal = &_reflHist[currIdx];
			PrivateTexture* dstVal = &_radiancePing;
			PrivateTexture* curMom = &_reflMom[currIdx];
			PrivateTexture* dstMom = &_radianceMomPing;
			const std::uint32_t reflAtrous = (std::min)(atrousPasses, 3u);
			const bool fuseReflPack = (reflAtrous > 0u);
			for (std::uint32_t p = 0; p < reflAtrous; ++p) {
				const bool isFusedLast = fuseReflPack && (p + 1u == reflAtrous);
				bb.Add(*curVal, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				bb.Add(*curMom, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				if (!isFusedLast) {
					bb.Add(*dstVal, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					bb.Add(*dstMom, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				}
				bb.Flush(a_list4);
				if (isFusedLast) {
					a_batch.Use(*_sharedReflOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				}
				RadianceDenoiseRC arc{};
				arc.mode = 1u;
				arc.width = reflActW;
				arc.height = reflActH;
				arc.src0Srv = curVal->srv;
				arc.src1Srv = curMom->srv;
				arc.src2Srv = _reflHit.srv;
				arc.dst0Uav = isFusedLast ? _sharedReflOut->uavIndex12 : dstVal->uav;
				arc.dst1Uav = isFusedLast ? kInvalidDescriptorIndex : dstMom->uav;
				arc.stepSize = 1u << p;
				arc.flags = specFlags | (isFusedLast ? 4u : 0u);
				a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &arc, 0);
				a_list4->Dispatch(gx, gy, 1);
				if (!isFusedLast) {
					curVal = dstVal;
					curMom = dstMom;
					dstVal = (curVal == &_radiancePing) ? &_radiancePing2 : &_radiancePing;
					dstMom = (curMom == &_radianceMomPing) ? &_radianceMomPing2 : &_radianceMomPing;
				}
			}

			// Standalone final pack fallback ONLY when reflAtrous == 0.
			if (!fuseReflPack) {
				curVal->Transition(a_list4, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				a_batch.Use(*_sharedReflOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				RadianceDenoiseRC prc{};
				prc.mode = 2u;
				prc.width = reflActW;
				prc.height = reflActH;
				prc.src0Srv = curVal->srv;
				prc.dst0Uav = _sharedReflOut->uavIndex12;
				prc.flags = specFlags;
				a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &prc, 0);
				a_list4->Dispatch(gx, gy, 1);
			}

			_reflHistIdx = prevIdx;
			out.reflectionsSrv = _sharedReflOut->srv11.get();
			out.reflectionsProduced = (out.reflectionsSrv != nullptr);
			out.reflectionsHalfRes = a_s.HalfResReflections;
			out.reflActiveW = reflActW;
			out.reflActiveH = reflActH;
			a_timer.EndScope(a_list4, a_timing, "D3D12::RT/Reflections");
		}

		// =========================================================================
		// 6. Save CanonicalDepth -> _prevCanonDepth and return CanonicalDepth to COMMON!
		// =========================================================================
		if (hasCanonDepth) {
			if (_prevCanonDepth.Valid()) {
				BarrierBatch bb;
				bb.AddRaw(_cachedCanonDepthRes.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
				bb.Add(_prevCanonDepth, D3D12_RESOURCE_STATE_COPY_DEST);
				bb.Flush(a_list4);

				D3D12_TEXTURE_COPY_LOCATION srcLoc{};
				srcLoc.pResource = _cachedCanonDepthRes.get();
				srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
				srcLoc.SubresourceIndex = 0;
				D3D12_TEXTURE_COPY_LOCATION dstLoc{};
				dstLoc.pResource = _prevCanonDepth.resource.get();
				dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
				dstLoc.SubresourceIndex = 0;

				const auto cdDesc = _cachedCanonDepthRes->GetDesc();
				const UINT copyW = (std::min)(static_cast<UINT>(cdDesc.Width), _prevCanonDepth.width);
				const UINT copyH = (std::min)(cdDesc.Height, _prevCanonDepth.height);
				if (copyW > 0u && copyH > 0u) {
					const D3D12_BOX box{ 0, 0, 0, copyW, copyH, 1 };
					a_list4->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, &box);
					_prevDepthValid = true;
				}

				D3D12_RESOURCE_BARRIER toCommon{};
				toCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				toCommon.Transition.pResource = _cachedCanonDepthRes.get();
				toCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
				toCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
				toCommon.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
				a_list4->ResourceBarrier(1, &toCommon);
			} else {
				D3D12_RESOURCE_BARRIER toCommon{};
				toCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				toCommon.Transition.pResource = _cachedCanonDepthRes.get();
				toCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
				toCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
				toCommon.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
				a_list4->ResourceBarrier(1, &toCommon);
			}
		}

		_prevRenderW = a_renderWidth;
		_prevRenderH = a_renderHeight;
		_resetPending = false;
		++_frameCounter;
	}

	std::uint64_t RtDenoiser::GetTotalVramBytes() const noexcept
	{
		if (!_initialized)
			return 0ull;
		const std::uint64_t cacheBytes = _cacheSlots.bytes + _cacheActiveList.bytes + _cacheCounter.bytes;
		const std::uint64_t sharedBytes =
			SharedTextureBytes(_sharedSunMask) +
			SharedTextureBytes(_sharedSunCascades) +
			SharedTextureBytes(_sharedLocalTags[0]) + SharedTextureBytes(_sharedLocalTags[1]) +
			SharedTextureBytes(_sharedLocalVis[0]) + SharedTextureBytes(_sharedLocalVis[1]) +
			SharedTextureBytes(_sharedGiOut) +
			SharedTextureBytes(_sharedReflOut) +
			SharedTextureBytes(_sharedSkyIbl) +
			SharedTextureBytes(_sharedPrevSceneColor);
		const std::uint64_t privateBytes =
			_prevCanonDepth.bytes +
			_sunRaw.bytes + _sunHist[0].bytes + _sunHist[1].bytes + _sunPing.bytes + _sunPing2.bytes + _sunTileMask.bytes +
			_localRawTags.bytes + _localRawVis.bytes + _localPingVis.bytes +
			_giRaw.bytes + _giHist[0].bytes + _giHist[1].bytes + _giMom[0].bytes + _giMom[1].bytes +
			_giReservoirs[0].bytes + _giReservoirs[1].bytes +
			_reflRaw.bytes + _reflHit.bytes + _reflHist[0].bytes + _reflHist[1].bytes + _reflMom[0].bytes + _reflMom[1].bytes +
			_radiancePing.bytes + _radiancePing2.bytes + _radianceMomPing.bytes + _radianceMomPing2.bytes;
		return cacheBytes + sharedBytes + privateBytes;
	}

	void RtDenoiser::HarvestTimings(const std::vector<GpuTimingSample>& a_samples) noexcept
	{
		for (const auto& s : a_samples) {
			if (s.name == "D3D12::RT/SunShadows")
				_lastSunMs = s.milliseconds;
			else if (s.name == "D3D12::RT/SunCascadeDepth")
				_lastSunCascadeMs = s.milliseconds;
			else if (s.name == "D3D12::RT/LocalShadows")
				_lastLocalMs = s.milliseconds;
			else if (s.name == "D3D12::RT/RadianceCache")
				_lastCacheMs = s.milliseconds;
			else if (s.name == "D3D12::RT/RTGI")
				_lastGiMs = s.milliseconds;
			else if (s.name == "D3D12::RT/ReSTIR_GI")
				_lastRestirGiMs = s.milliseconds;
			else if (s.name == "D3D12::RT/Reflections")
				_lastReflMs = s.milliseconds;
		}
	}

	void RtDenoiser::BlitDebugOverlayD3D11(
		ID3D11DeviceContext* a_context11,
		ID3D11RenderTargetView* a_activeRtv,
		RtOutputDebugMode a_mode,
		const RtPassOutputs& a_outputs) noexcept
	{
		if (!_initialized || !_backend || a_mode == RtOutputDebugMode::kOff ||
			!a_context11 || !a_activeRtv || !_debugBlitCS || !_debugBlitCB) {
			return;
		}

		ID3D11ShaderResourceView* srcFloat = nullptr;
		ID3D11ShaderResourceView* srcUint = nullptr;
		std::uint32_t srcW = 0;
		std::uint32_t srcH = 0;

		switch (a_mode) {
		case RtOutputDebugMode::kSunShadow:
			srcFloat = a_outputs.sunShadowSrv;
			srcW = a_outputs.sunActiveW;
			srcH = a_outputs.sunActiveH;
			break;
		case RtOutputDebugMode::kLocalShadow:
			srcFloat = a_outputs.localVisSrv;
			srcUint = a_outputs.localTagsSrv;
			srcW = a_outputs.localActiveW;
			srcH = a_outputs.localActiveH;
			break;
		case RtOutputDebugMode::kGi:
		case RtOutputDebugMode::kRadianceCache:
			srcFloat = a_outputs.giSrv;
			srcW = a_outputs.giActiveW;
			srcH = a_outputs.giActiveH;
			break;
		case RtOutputDebugMode::kReflections:
			srcFloat = a_outputs.reflectionsSrv;
			srcW = a_outputs.reflActiveW;
			srcH = a_outputs.reflActiveH;
			break;
		default:
			return;
		}
		if (!srcFloat || srcW == 0u || srcH == 0u)
			return;

		winrt::com_ptr<ID3D11Resource> res;
		a_activeRtv->GetResource(res.put());
		auto dstTex = res.try_as<ID3D11Texture2D>();
		if (!dstTex)
			return;
		D3D11_TEXTURE2D_DESC dstDesc{};
		dstTex->GetDesc(&dstDesc);
		if (dstDesc.SampleDesc.Count != 1 || dstDesc.Width == 0u || dstDesc.Height == 0u)
			return;
		UINT dstW = dstDesc.Width;
		UINT dstH = dstDesc.Height;
		D3D11_VIEWPORT vp{};
		UINT numVp = 1u;
		a_context11->RSGetViewports(&numVp, &vp);
		if (numVp > 0u && vp.Width >= 64.0f && vp.Height >= 64.0f) {
			dstW = (std::min)(dstDesc.Width, static_cast<UINT>(vp.Width));
			dstH = (std::min)(dstDesc.Height, static_cast<UINT>(vp.Height));
		}

		auto* dev11 = _backend->GetD3D11Device();
		ID3D11UnorderedAccessView* targetUav = nullptr;
		winrt::com_ptr<ID3D11UnorderedAccessView> directUav;
		bool needCopyBack = false;

		if ((dstDesc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0u) {
			if (SUCCEEDED(dev11->CreateUnorderedAccessView(dstTex.get(), nullptr, directUav.put()))) {
				targetUav = directUav.get();
			}
		} else {
			bool needAlloc = !_debugTempTex || !_debugTempUav;
			if (!needAlloc) {
				D3D11_TEXTURE2D_DESC cur{};
				_debugTempTex->GetDesc(&cur);
				needAlloc = (cur.Width != dstDesc.Width || cur.Height != dstDesc.Height || cur.Format != dstDesc.Format);
			}
			if (needAlloc) {
				_debugTempUav = nullptr;
				_debugTempTex = nullptr;
				D3D11_TEXTURE2D_DESC td = dstDesc;
				td.MipLevels = 1;
				td.ArraySize = 1;
				td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
				td.MiscFlags = 0;
				if (FAILED(dev11->CreateTexture2D(&td, nullptr, _debugTempTex.put())) ||
					FAILED(dev11->CreateUnorderedAccessView(_debugTempTex.get(), nullptr, _debugTempUav.put()))) {
					return;
				}
			}
			targetUav = _debugTempUav.get();
			needCopyBack = true;
		}
		if (!targetUav)
			return;

		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(a_context11->Map(_debugBlitCB.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			DebugBlitCB cb{};
			cb.DstAndSrcDims[0] = dstW;
			cb.DstAndSrcDims[1] = dstH;
			cb.DstAndSrcDims[2] = srcW;
			cb.DstAndSrcDims[3] = srcH;
			cb.ModeAndFlags[0] = static_cast<std::uint32_t>(a_mode);
			std::memcpy(mapped.pData, &cb, sizeof(cb));
			a_context11->Unmap(_debugBlitCB.get(), 0);
		}

		{
			cs::engine::ComputeOMScope omScope(a_context11, 2, 1, 1, 0);
			ID3D11ShaderResourceView* srvs[2]{ srcFloat, srcUint };
			ID3D11Buffer* cbs[1]{ _debugBlitCB.get() };
			ID3D11UnorderedAccessView* uavs[1]{ targetUav };
			a_context11->CSSetShader(_debugBlitCS.get(), nullptr, 0);
			a_context11->CSSetConstantBuffers(0, 1, cbs);
			a_context11->CSSetShaderResources(0, 2, srvs);
			a_context11->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
			a_context11->Dispatch((dstW + 7u) / 8u, (dstH + 7u) / 8u, 1);

			ID3D11UnorderedAccessView* nullUav[1]{ nullptr };
			ID3D11ShaderResourceView* nullSrv[2]{ nullptr, nullptr };
			a_context11->CSSetUnorderedAccessViews(0, 1, nullUav, nullptr);
			a_context11->CSSetShaderResources(0, 2, nullSrv);
			a_context11->CSSetShader(nullptr, nullptr, 0);
		}

		if (needCopyBack && _debugTempTex) {
			const D3D11_BOX copyBox{ 0u, 0u, 0u, dstW, dstH, 1u };
			a_context11->CopySubresourceRegion(dstTex.get(), 0u, 0u, 0u, 0u, _debugTempTex.get(), 0u, &copyBox);
		}
	}

	RtDenoiserStats RtDenoiser::GetStats() const noexcept
	{
		RtDenoiserStats s{};
		s.ready = _initialized;
		constexpr double kInvMiB = 1.0 / (1024.0 * 1024.0);
		const std::uint64_t cacheBytes = _cacheSlots.bytes + _cacheActiveList.bytes + _cacheCounter.bytes;
		const std::uint64_t sharedBytes =
			SharedTextureBytes(_sharedSunMask) +
			SharedTextureBytes(_sharedSunCascades) +
			SharedTextureBytes(_sharedLocalTags[0]) + SharedTextureBytes(_sharedLocalTags[1]) +
			SharedTextureBytes(_sharedLocalVis[0]) + SharedTextureBytes(_sharedLocalVis[1]) +
			SharedTextureBytes(_sharedGiOut) +
			SharedTextureBytes(_sharedReflOut) +
			SharedTextureBytes(_sharedSkyIbl) +
			SharedTextureBytes(_sharedPrevSceneColor);
		const std::uint64_t privateBytes =
			_prevCanonDepth.bytes +
			_sunRaw.bytes + _sunHist[0].bytes + _sunHist[1].bytes + _sunPing.bytes + _sunPing2.bytes + _sunTileMask.bytes +
			_localRawTags.bytes + _localRawVis.bytes + _localPingVis.bytes +
			_giRaw.bytes + _giHist[0].bytes + _giHist[1].bytes + _giMom[0].bytes + _giMom[1].bytes +
			_giReservoirs[0].bytes + _giReservoirs[1].bytes +
			_reflRaw.bytes + _reflHit.bytes + _reflHist[0].bytes + _reflHist[1].bytes + _reflMom[0].bytes + _reflMom[1].bytes +
			_radiancePing.bytes + _radiancePing2.bytes + _radianceMomPing.bytes + _radianceMomPing2.bytes;

		s.cacheVramMiB = static_cast<double>(cacheBytes) * kInvMiB;
		s.sharedOutVramMiB = static_cast<double>(sharedBytes) * kInvMiB;
		s.denoiserVramMiB = static_cast<double>(privateBytes) * kInvMiB;
		s.totalVramMiB = s.cacheVramMiB + s.sharedOutVramMiB + s.denoiserVramMiB;
		s.lastSunGpuMs = _lastSunMs;
		s.lastSunCascadeGpuMs = _lastSunCascadeMs;
		s.lastLocalGpuMs = _lastLocalMs;
		s.lastCacheGpuMs = _lastCacheMs;
		s.lastGiGpuMs = _lastGiMs;
		s.lastRestirGiGpuMs = _lastRestirGiMs;
		s.lastReflGpuMs = _lastReflMs;
		s.activeWorldLights = _lastLightCount;
		return s;
	}
}  // namespace cs::features::ray_tracing
