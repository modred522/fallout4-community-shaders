#pragma once

#include "Render/FrameBuffer.h"

#include <cstdint>
#include <string>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;
struct IDXGIAdapter;

namespace cs::features::scene_engine
{
	struct DistantGrassStats
	{
		bool loaded = false;
		bool activeThisFrame = false;
		bool terrainMacroActive = false;
		bool liveLandReady = false;
		std::uint32_t worldFormId = 0;
		std::string worldEdid;
		std::uint32_t speciesCount = 0;
		std::uint32_t gridWidth = 0;
		std::uint32_t gridHeight = 0;
		std::uint32_t terrainWidth = 0;
		std::uint32_t terrainHeight = 0;
		float vanillaFadeStartUnits = 0.0f;
		float maxDistUnits = 0.0f;
		double gpuVramMiB = 0.0;
	};

	// Phase G3b: Pure D3D11 SM5.0 Infinite GPU-Driven Distant Grass Pass.
	// Loads world_<World8>_<Tag8>.sgrs (real simplified GRAS species NIFs + alpha-coverage-preserved atlas +
	// world LAND height/biome/VCLR maps), pairs with exact live 5x5 TESObjectLAND heightmaps inside loaded cells,
	// and renders seamless 45 m -> 350+ m wind-animated Unified PBR grass in a single DrawInstancedIndirect call.
	class DistantGrassPass
	{
	public:
		DistantGrassPass() = default;
		~DistantGrassPass() { ReleaseGpuResources(); }

		DistantGrassPass(const DistantGrassPass&) = delete;
		DistantGrassPass& operator=(const DistantGrassPass&) = delete;

		void Initialize(IDXGIAdapter* a_adapter, ID3D11Device* a_device);
		void ReleaseGpuResources() noexcept;
		void InvalidateAttempt() noexcept;
		[[nodiscard]] bool ReloadShaders(std::string* a_error);

		void PrepareFrame(
			ID3D11DeviceContext* a_context,
			bool a_needLandscapeCache,
			bool a_grassEnabled,
			bool a_allowGenericFallback) noexcept;

		void RenderGBuffer(
			ID3D11DeviceContext* a_context,
			const engine::WorldCameraRecord& a_camera,
			std::uint32_t a_renderWidth,
			std::uint32_t a_renderHeight,
			float a_maxDistanceM,
			float a_densityScale,
			bool a_useHiZCull) noexcept;

		[[nodiscard]] ID3D11ShaderResourceView* GetTerrainMacroAlbedoSRV() const noexcept;
		[[nodiscard]] bool TryGetTerrainMacroBounds(float a_outBounds[4]) const noexcept;
		[[nodiscard]] DistantGrassStats GetStats() const noexcept;

	private:
		struct Impl;
		Impl* _impl = nullptr;
	};
}
