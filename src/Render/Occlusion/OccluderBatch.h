#pragma once

#include "Render/Occlusion/PrecipitationOcclusion.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

struct ID3D11Buffer;
struct ID3D11DepthStencilView;
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;
struct ID3D11UnorderedAccessView;

namespace RE
{
	class BSGeometry;
	class BSLightingShaderProperty;
}

namespace cs::engine
{
	// Static occluders draw in a few batched calls; alpha-tested ones per texture.
	enum class BatchClass : std::uint8_t
	{
		kPlain,
		kMergeInstanced,
		// Alpha-tested, plain or merge-instanced.
		kAlpha,
		kCount
	};

	// Why an accepted occluder stays on the engine path.
	enum class BatchFallback : std::uint8_t
	{
		kAlphaMask,
		kTreeAnim,
		// Any other technique bit the batch does not reproduce.
		kTechniqueOther,
		kVatsTarget,
		// Merge technique on a geometry that is not a merge-instanced shape.
		kMergeShape,
		// Plain or LOD technique on a geometry type the batch does not read.
		kGeometryType,
		kNoIndices,
		// Animated properties get no engine draw either.
		kAnimated,
		// The engine animates a node above it without a scene event.
		kMoving,
		kRendererData,
		kBufferNotReady,
		kStructuredNotReady,
		// Alpha test: the diffuse texture has no view yet.
		kTextureNotReady,
		// Alpha test: the material's two UV transforms differ, so it animates.
		kUvAnimated,
		// Alpha test: no texture coordinates to sample with.
		kNoTexCoord,
		kHeapView,
		// The instance pool or the alpha group ids are full.
		kPoolFull,
		kCount
	};

	struct BatchStats
	{
		// Scene leaves the engine draws, by reason, as of the last sync.
		std::array<std::atomic<std::uint32_t>, static_cast<std::size_t>(BatchFallback::kCount)> fallback{};
		std::atomic<std::uint64_t> draws{ 0 };
		std::atomic<std::uint64_t> validations{ 0 };
		std::atomic<std::uint64_t> validationFailures{ 0 };
		// Last validation: differing texels and the largest D16 step difference.
		std::atomic<std::uint32_t> mismatchedTexels{ 0 };
		std::atomic<std::uint32_t> maxDelta{ 0 };
		std::atomic<std::uint32_t> poolRecords{ 0 };
		// Alpha texture groups with records, and those the last capture drew.
		std::atomic<std::uint32_t> alphaGroups{ 0 };
		std::atomic<std::uint32_t> alphaGroupsDrawn{ 0 };
	};

	[[nodiscard]] BatchStats& GetBatchStats() noexcept;

	// Mirrors OccluderBatchVS.hlsl Record.
	struct BatchRecord
	{
		float world[4][4];
		std::uint32_t vertexOffset;
		std::uint32_t indexOffset;
		std::uint32_t slotOffset;
		// Heap indices (vertex, index << 4, slot << 8) and the half-position bit 12.
		std::uint32_t heaps;
		std::uint32_t stride;
		std::uint32_t indexCount;
		std::uint32_t trianglesPerSlot;
		std::uint32_t instanceBase;
	};
	static_assert(sizeof(BatchRecord) == 96);

	// Mirrors OccluderBatchVS.hlsl AlphaRecord: the Utility alpha-test inputs.
	struct BatchAlphaRecord
	{
		// The material UV transform as TexCoordOffset: offset xy, scale zw.
		float uvTransform[4];
		float alphaRef;
		// Bit 0: vertex-colour alpha joins the test.
		std::uint32_t flags;
		// Byte offsets of the UV and colour attributes in a vertex.
		std::uint32_t uvOffset;
		std::uint32_t colorOffset;
	};
	static_assert(sizeof(BatchAlphaRecord) == 32);

	inline constexpr std::uint32_t kAlphaVertexColor = 1;

	// What one alpha draw shares: texture, address mode, sidedness, vertex path.
	struct BatchAlphaKey
	{
		// The material's diffuse texture; its view and MinLOD are read at draw time.
		const RE::BSGraphics::Texture* texture = nullptr;
		RE::BSGraphics::TextureAddressMode address = RE::BSGraphics::TextureAddressMode::kWrap_S_Wrap_T;
		bool twoSided = false;
		bool merge = false;

		[[nodiscard]] bool operator==(const BatchAlphaKey&) const noexcept = default;
	};

	struct BatchAlphaState
	{
		BatchAlphaKey key;
		BatchAlphaRecord record{};
	};

	// Whether an accepted occluder batches, and the record that draws it.
	struct BatchOutcome
	{
		// The reason it stays on the engine path; empty when it batches.
		std::optional<BatchFallback> fallback;
		BatchClass batchClass = BatchClass::kPlain;
		bool twoSided = false;
		BatchRecord record{};
		// Merge shapes: the engine's instance buffer, mirrored into the pool.
		ID3D11Buffer* instances = nullptr;
		// Alpha-tested records only.
		std::optional<BatchAlphaState> alpha;
	};

	// Pure of capture state; a_technique is the stock occlusion technique.
	// When a_allowTreeAnim is true, static-pose GI batching ignores kTreeAnim wind displacement.
	[[nodiscard]] BatchOutcome ClassifyBatchable(
		const RE::BSLightingShaderProperty& a_property,
		RE::BSGeometry& a_geometry,
		std::uint32_t a_technique,
		bool a_allowTreeAnim = false);

	// Render thread: pins merge instances; the first pool record, or none.
	[[nodiscard]] std::optional<std::uint32_t> AcquireBatchInstances(ID3D11Buffer* a_source);
	void ReleaseBatchInstances(ID3D11Buffer* a_source);

	// Validation captures draw only the classes in a_mask, a bit per BatchClass.
	void BeginValidationCapture(std::uint32_t a_mask) noexcept;
	void EndValidationCapture() noexcept;
	[[nodiscard]] std::uint32_t BatchClassMask() noexcept;
	[[nodiscard]] bool ValidatingBatch() noexcept;

	// Device ready: the cull and draw resources; none on failure.
	void CreateOccluderBatchResources();
	[[nodiscard]] bool OccluderBatchReady() noexcept;

	// Shared zero-copy 8-Heap raw SRVs & 262,144-entry merge InstancePool (reused by ClusterGeometryPool).
	void BindOccluderHeaps(
		ID3D11ShaderResourceView* (&a_rawHeaps)[8],
		ID3D11ShaderResourceView* (&a_colorHeaps)[8]) noexcept;
	[[nodiscard]] int ResolveOccluderHeapSlot(RE::BSGraphics::Buffer& a_buffer);
	[[nodiscard]] ID3D11ShaderResourceView* GetOccluderInstancePoolSRV() noexcept;
	void FlushOccluderInstancePool(ID3D11DeviceContext* a_context);

	// Opaque draw groups: plain or merge, single or two sided; alpha follows.
	inline constexpr std::uint32_t kOpaqueGroupCount = 4;
	// Groups the cull's packed entry can name.
	inline constexpr std::uint32_t kMaxBatchGroups = 1u << 12;
	// Triangles per instance; each chunk draws 64 triangles of one record.
	inline constexpr std::uint32_t kBatchChunkIndices = 192;

	[[nodiscard]] constexpr std::uint32_t OpaqueGroup(BatchClass a_class, bool a_twoSided) noexcept
	{
		return static_cast<std::uint32_t>(a_class) * 2 + (a_twoSided ? 1 : 0);
	}

	struct BatchAlphaGroup
	{
		std::uint32_t id = 0;
		BatchAlphaKey key;
		// Encloses every record the group held since it last emptied.
		RE::NiBound bound{};
	};

	class OccluderRecordTable;
	struct OrthoFrustum;

	// After the engine pass: culls and draws a_records above a_bottom and larger than a_minRadius.
	void DrawOccluderBatch(
		ID3D11DepthStencilView* a_target,
		std::uint32_t a_extent,
		const OrthoFrustum& a_frustum,
		float a_bottom,
		float a_minRadius,
		OccluderRecordTable& a_records,
		std::span<const BatchAlphaGroup> a_alphaGroups);

	// GI voxelization region parameters (physical meters converted to FO4 world units).
	struct VoxelRegionDraw
	{
		float boxMinWorld[3]{};
		float boxMaxWorld[3]{};
		float voxelSizeUnits = 28.0f;  // 0.4 m * 70 units/m
		std::int32_t regionMinVoxel[3]{};
		std::int32_t regionMaxVoxel[3]{};
		std::uint32_t cascadeIndex = 0;
		bool includeOpaque = true;
		bool includeAlpha = true;
		// When false, alpha-tested cutouts (e.g. rusted metal roofs, grates, fences) write to SolidBricks (u1)
		// instead of FoliageBricks (u2), reserving u2 strictly for wind-animated vegetation.
		bool alphaWritesFoliage = true;
	};

	// Rasterizes a_records within a_region into 4x4x4 64-bit toroidal occupancy brickmaps
	// (64x32x128 R32_UINT: u1 = solid opaque bricks, u2 = alpha-tested foliage bricks).
	void VoxelizeOccluderBatch(
		const VoxelRegionDraw& a_region,
		OccluderRecordTable& a_records,
		std::span<const BatchAlphaGroup> a_alphaGroups,
		ID3D11UnorderedAccessView* a_solidBrickUAV,
		ID3D11UnorderedAccessView* a_foliageBrickUAV);

	// Reloads the lazily compiled GI voxelization & GI sun shadow VS/GS/PS shaders on the render thread.
	bool ReloadOccluderVoxelShaders(std::string* a_error = nullptr);

	// Phase 2: 2048^2 camera-centered world-aligned ortho sun shadow map parameters (FO4 world units).
	struct SunShadowDraw
	{
		float sunOrigin[3]{};         // texel-snapped world anchor
		float sunRight[3]{};          // ortho right axis
		float sunUp[3]{};             // ortho up axis
		float sunDepth[3]{};          // -sunDir (forward into scene)
		float halfExtent = 14336.0f;  // 204.8 m -> total extent 409.6 m (0.20 m/texel at 2048)
		float halfDepth = 24500.0f;   // 350.0 m -> total depth span 700.0 m
		std::uint32_t resolution = 2048u;
		bool includeAlpha = true;
	};

	// Renders a_records into a dedicated depth-only GI sun ortho shadow map using D3D11_CULL_NONE + depth pancaking.
	void DrawOccluderSunShadow(
		ID3D11DepthStencilView* a_target,
		const SunShadowDraw& a_draw,
		OccluderRecordTable& a_records,
		std::span<const BatchAlphaGroup> a_alphaGroups);

	// Records the last draw's cull kept, by class.
	struct BatchRecorded
	{
		std::uint32_t plain = 0;
		std::uint32_t mergeInstanced = 0;
		std::uint32_t alpha = 0;
	};
	// Blocks on the GPU; validation only.
	[[nodiscard]] BatchRecorded ReadBatchRecorded();

	// Validation: what a capture hands the engine to draw, every property type.
	void BeginReachedCapture();
	[[nodiscard]] std::vector<RE::NiPointer<RE::BSGeometry>> EndReachedCapture();
	void NoteReached(RE::BSGeometry& a_geometry);

	// Two scratch D16 maps for validation: the engine's draw and the batched draw.
	struct BatchValidationTargets
	{
		OcclusionCaptureTarget engine;
		OcclusionCaptureTarget batch;
	};

	[[nodiscard]] bool AcquireValidationTargets(BatchValidationTargets& a_targets);

	struct BatchValidationResult
	{
		bool ok = false;
		std::uint32_t mismatchedTexels = 0;
		std::uint32_t maxDelta = 0;
		// Texels where the batch is nearer than the engine, and the reverse.
		std::uint32_t batchNearer = 0;
		std::uint32_t engineNearer = 0;
		// Texel bounds of the mismatch: x0, y0, x1, y1.
		std::array<std::uint32_t, 4> bounds{};
	};

	// Blocks on the GPU; development only.
	[[nodiscard]] BatchValidationResult CompareValidationTargets(std::uint32_t a_extent);
}
