#pragma once

#include "Render/Occlusion/OccluderBatch.h"

#include <RE/B/BSLightingShaderProperty.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace RE
{
	class BSGeometry;
	class BSShaderProperty;
	class NiAVObject;
	class TESObjectREFR;
}

namespace cs::engine
{
	// RegisterObject_OcclusionMap builds every property's passes through it.
	inline constexpr std::size_t kOcclusionPassesSlot = 44;

	enum class OccluderVerdictKind : std::uint8_t
	{
		// The engine or our policy never draws it.
		kReject,
		// Accepted, but the engine draws it; batch.fallback says why.
		kFallback,
		// Batchable; batch.record draws it.
		kRecord,
		// A non-lighting property; the engine always draws it.
		kEngineOnly
	};

	struct OccluderVerdict
	{
		OccluderVerdictKind kind = OccluderVerdictKind::kEngineOnly;
		OccluderReject reject = OccluderReject::kSkinned;
		BatchOutcome batch;
	};

	enum class ClassifyStage : std::uint8_t
	{
		// Reject test only; accepted occluders report kEngineOnly.
		kRejectOnly,
		kFull
	};

	// FO4: a reference's 3D root carries it in userData; null for cell art.
	[[nodiscard]] const RE::TESObjectREFR* OwnerOf(const RE::NiAVObject& a_object) noexcept;

	// Whether a reference's geometry never occludes, whatever its flags.
	[[nodiscard]] bool NeverOccludes(const RE::TESObjectREFR& a_ref) noexcept;

	// Whether a reference's base object carries BGSDestructibleObjectForm stages (can swap/detach 3D at runtime).
	[[nodiscard]] bool IsDestructibleRef(const RE::TESObjectREFR& a_ref) noexcept;

	// Whether a scene-graph node is a Havok breakable "DestructionNode" container (e.g. Standpipe01/road signs).
	[[nodiscard]] bool IsDestructionNode(const RE::NiAVObject& a_node) noexcept;

	// Phase G1: When enabled, static architecture (kSTAT/kSCOL with zero NiTimeControllers) is no longer
	// rejected as kMoving solely because Bethesda's NIF exporter left BSXFlags::kAnimated/kArticulated set.
	// Strictly gated off by default until SceneEngine activates it.
	void SetSceneEngineStaticPromotion(bool a_enabled) noexcept;
	[[nodiscard]] bool IsSceneEngineStaticPromotionEnabled() noexcept;

	// Byte-verified against Fallout 4 binary (f4_decomp f4g_142863c20.cpp:539, 792, 1769):
	// BSLightingShaderProperty stores uint16_t debugTintIndex at +0xE0 and uint16_t stencilRef at +0xE2,
	// followed by 4 bytes of uninitialized tail padding [0xE4..0xE7]. CommonLibF4 erroneously declares
	// std::uint32_t stencilRef at +0xE4, causing reads of random heap garbage that drop ~12-15% of static
	// buildings from DXR TLAS, GBufferBatch, and FrontEndSceneCuller.
	[[nodiscard]] inline std::uint16_t GetLightingStencilRef(const RE::BSLightingShaderProperty& a_property) noexcept
	{
		static_assert(offsetof(RE::BSLightingShaderProperty, debugTintIndex) == 0xE0);
		static_assert(sizeof(RE::BSLightingShaderProperty) >= 0xE4);
		std::uint16_t ref = 0u;
		std::memcpy(&ref, reinterpret_cast<const std::byte*>(&a_property) + 0xE2, sizeof(ref));
		return ref;
	}

	// The occluder rules for every property type a capture registers.
	[[nodiscard]] OccluderVerdict ClassifyOccluder(
		const RE::BSShaderProperty* a_property,
		RE::BSGeometry& a_geometry,
		const OccluderPolicy& a_policy,
		ClassifyStage a_stage);
}
