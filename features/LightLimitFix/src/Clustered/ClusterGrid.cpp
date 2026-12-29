#include "ClusterGrid.h"

#include "Render/Annotation.h"
#include "Render/ComputeScope.h"
#include "Render/Engine.h"
#include "Render/RenderExtents.h"
#include "Render/Scene/SharedHiZ.h"
#include "Render/SharedData.h"
#include "Utils/CSUtil.h"

#include <atomic>
#include <stdexcept>

namespace cs::features::light_limit_fix
{
	namespace
	{
		constexpr auto kBuildPath = L"Data\\Shaders\\LightLimitFix\\ClusterBuildingCS.hlsl";
		constexpr auto kCullPath = L"Data\\Shaders\\LightLimitFix\\ClusterCullingCS.hlsl";
		constexpr auto kCullHiZPath = L"Data\\Shaders\\FO4\\LightLimitFix\\ClusterCullingHiZCS.hlsl";

		struct alignas(16) LightCullingHiZCB
		{
			std::uint32_t LightCount = 0;
			std::uint32_t HiZEnabled = 0;
			std::uint32_t HiZMip0Dim[2]{};
			std::uint32_t ClusterSize[4]{};
			std::uint32_t RenderDim[2]{};
			float NearPlane = 1.0f;
			float Pad0 = 0.0f;
		};
		static_assert(sizeof(LightCullingHiZCB) == 48);

		std::atomic<bool> g_hizOcclusionEnabled{ false };

		template <class T>
		std::unique_ptr<buffer::StructuredBuffer> MakeBuffer(std::string_view a_name, std::uint32_t a_count,
			bool a_dynamic)
		{
			auto result = std::make_unique<buffer::StructuredBuffer>(
				buffer::StructuredBufferDesc<T>(a_count, !a_dynamic, a_dynamic), a_count);
			result->CreateSRV();
			if (!a_dynamic)
				result->CreateUAV();
			result->SetName(a_name);
			return result;
		}

	}

	ClusterDimensions ClusterGrid::Dimensions(std::uint32_t a_width, std::uint32_t a_height) noexcept
	{
		return { (a_width + kTileSize - 1) / kTileSize, (a_height + kTileSize - 1) / kTileSize, kSlices };
	}

	ClusterDimensions ClusterGrid::ActiveDimensions() noexcept
	{
		const auto extent = render::GetRenderResolution().render;
		return Dimensions(extent.width, extent.height);
	}

	void ClusterGrid::Create()
	{
		const auto* state = engine::GetGraphicsState();
		if (!state || !state->screenWidth || !state->screenHeight)
			throw std::runtime_error("the LLF cluster grid has no screen size");

		_buildShader = util::RequireComputeShader("LightLimitFix/ClusterBuilding.CS", kBuildPath);
		_cullShader = util::RequireComputeShader("LightLimitFix/ClusterCulling.CS", kCullPath);
		_cullHiZShader = util::CompileComputeShader("LightLimitFix/ClusterCullingHiZ.CS", kCullHiZPath);
		_buildCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<LightBuildingCB>());
		_cullCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<LightCullingCB>());
		_cullHiZCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<LightCullingHiZCB>());
		_buildCB->SetName("LLF Cluster Building CB");
		_cullCB->SetName("LLF Cluster Culling CB");
		_cullHiZCB->SetName("LLF Cluster Culling HiZ CB");

		_lights = MakeBuffer<LightData>("LLF Lights", kMaxLights, true);
		_cones = MakeBuffer<ConeData>("LLF Cones", kMaxLights, true);
		_lightIndexCounter = MakeBuffer<std::uint32_t>("LLF Light Index Counter", 1, false);
		const auto size = Dimensions(state->screenWidth, state->screenHeight);
		EnsureCapacity(size[0] * size[1] * size[2]);
	}

	void ClusterGrid::EnsureCapacity(std::uint32_t a_count)
	{
		if (a_count <= _capacity)
			return;
		_clusters = MakeBuffer<ClusterAABB>("LLF Clusters", a_count, false);
		_lightIndexList = MakeBuffer<std::uint32_t>("LLF Light Index List", a_count * kClusterMaxLights, false);
		_lightGrid = MakeBuffer<LightGrid>("LLF Light Grid", a_count, false);
		_capacity = a_count;
	}

	bool ClusterGrid::Build(const LightGather& a_gather, const engine::WorldCameraRecord& a_camera)
	{
		auto* context = engine::GetImmediateContext();
		const auto clusterSize = ActiveDimensions();
		const auto clusterCount = clusterSize[0] * clusterSize[1] * clusterSize[2];
		if (!context || clusterCount == 0)
			return false;
		EnsureCapacity(clusterCount);

		const auto lights = a_gather.Lights();
		const auto cones = a_gather.Cones();
		const auto lightCount = static_cast<std::uint32_t>(lights.size());
		if (lightCount) {
			_lights->Update(lights.data(), lights.size_bytes());
			_cones->Update(cones.data(), cones.size_bytes());
		}

		const auto depth = engine::GetCameraDepthParameters(a_camera);
		const LightBuildingCB building{ .LightsNear = depth.y, .LightsFar = depth.x, .ClusterSize = { clusterSize[0], clusterSize[1], clusterSize[2], 0 } };
		const LightCullingCB culling{ .LightCount = lightCount,
			.ClusterSize = { clusterSize[0], clusterSize[1], clusterSize[2], 0 } };
		_buildCB->Update(building);
		_cullCB->Update(culling);

		ComputeScope scope(context, 2, 0, 3, 1);
		{
			render::annotation::ScopedEvent event("LightLimitFix::ClusterBuild");
			auto* constants = _buildCB->CB();
			auto* clusters = _clusters->UAV();
			context->CSSetConstantBuffers(0, 1, &constants);
			context->CSSetUnorderedAccessViews(0, 1, &clusters, nullptr);
			context->CSSetShader(_buildShader.get(), nullptr, 0);
			context->Dispatch((clusterSize[0] * clusterSize[1] * clusterSize[2] + 63) / 64, 1, 1);
			ID3D11UnorderedAccessView* none = nullptr;
			context->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
		}
		_lastLightCount = lightCount;
		_lastClusterSize = clusterSize;
		const bool deferToHiZ = g_hizOcclusionEnabled.load(std::memory_order_acquire) &&
		                        render::SharedHiZ::IsEnabled() &&
		                        _cullHiZShader != nullptr;
		if (!deferToHiZ) {
			render::annotation::ScopedEvent event("LightLimitFix::ClusterCull");
			const UINT reset[4]{};
			context->ClearUnorderedAccessViewUint(_lightIndexCounter->UAV(), reset);
			auto* constants = _cullCB->CB();
			ID3D11ShaderResourceView* srvs[]{ _clusters->SRV(), _lights->SRV() };
			ID3D11UnorderedAccessView* uavs[]{ _lightIndexCounter->UAV(), _lightIndexList->UAV(), _lightGrid->UAV() };
			context->CSSetConstantBuffers(0, 1, &constants);
			context->CSSetShaderResources(0, 2, srvs);
			context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
			context->CSSetShader(_cullShader.get(), nullptr, 0);
			context->Dispatch((clusterSize[0] + 15) / 16, (clusterSize[1] + 15) / 16, (clusterSize[2] + 3) / 4);
		}
		return true;
	}

	void ClusterGrid::SetHiZOcclusionEnabled(bool a_enabled) noexcept
	{
		g_hizOcclusionEnabled.store(a_enabled, std::memory_order_release);
	}

	bool ClusterGrid::IsHiZOcclusionEnabled() noexcept
	{
		return g_hizOcclusionEnabled.load(std::memory_order_acquire);
	}

	bool ClusterGrid::RefineWithSharedHiZ(const engine::WorldCameraRecord& a_camera)
	{
		if (!g_hizOcclusionEnabled.load(std::memory_order_acquire) || !render::SharedHiZ::IsEnabled() || !_cullHiZShader)
			return false;
		auto* context = engine::GetImmediateContext();
		const auto clusterCount = _lastClusterSize[0] * _lastClusterSize[1] * _lastClusterSize[2];
		if (!context || clusterCount == 0 || !_clusters || !_lights || !_lightIndexCounter || !_lightIndexList || !_lightGrid)
			return false;

		auto* maxHiZ = render::SharedHiZ::GetCurrentMaxDepthSRV();
		const auto hizInfo = render::SharedHiZ::GetInfo();
		const auto depth = engine::GetCameraDepthParameters(a_camera);
		const auto renderExt = render::GetRenderResolution().render;

		LightCullingHiZCB cb{};
		cb.LightCount = _lastLightCount;
		cb.HiZEnabled = (maxHiZ && hizInfo.maxMip0Width > 0u && hizInfo.maxMip0Height > 0u) ? 1u : 0u;
		cb.HiZMip0Dim[0] = hizInfo.maxMip0Width;
		cb.HiZMip0Dim[1] = hizInfo.maxMip0Height;
		cb.ClusterSize[0] = _lastClusterSize[0];
		cb.ClusterSize[1] = _lastClusterSize[1];
		cb.ClusterSize[2] = _lastClusterSize[2];
		cb.RenderDim[0] = renderExt.width;
		cb.RenderDim[1] = renderExt.height;
		cb.NearPlane = depth.y;
		_cullHiZCB->Update(cb);

		ComputeScope scope(context, 3, 0, 3, 1);
		render::ScopedComputeSharedDataBinding substrate(context);
		render::annotation::ScopedEvent event("LightLimitFix::ClusterCullHiZ");
		const UINT reset[4]{};
		context->ClearUnorderedAccessViewUint(_lightIndexCounter->UAV(), reset);
		auto* constants = _cullHiZCB->CB();
		ID3D11ShaderResourceView* srvs[]{ _clusters->SRV(), _lights->SRV(), maxHiZ };
		ID3D11UnorderedAccessView* uavs[]{ _lightIndexCounter->UAV(), _lightIndexList->UAV(), _lightGrid->UAV() };
		context->CSSetConstantBuffers(0, 1, &constants);
		context->CSSetShaderResources(0, 3, srvs);
		context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
		context->CSSetShader(_cullHiZShader.get(), nullptr, 0);
		context->Dispatch((_lastClusterSize[0] + 15) / 16, (_lastClusterSize[1] + 15) / 16, (_lastClusterSize[2] + 3) / 4);
		return true;
	}
}
