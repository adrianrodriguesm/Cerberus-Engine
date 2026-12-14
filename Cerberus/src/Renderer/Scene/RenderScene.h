#pragma once

#include "Core/Handle.h"
#include "Renderer/RayTracing/AccelerationStructure.h"
#include "Renderer/Scene/Proxies/MeshProxy.h"
#include "Renderer/Scene/Proxies/MaterialProxy.h"
#include "Asset/Assets/MaterialAsset.h"
#include "Asset/Assets/MeshAsset.h"
#include "Asset/Assets/InstanceBatchAsset.h"
#include "Renderer/Core/RenderObjectID.h"
#include "Scene/SceneEnvironment.h"
#include "Renderer/Scene/GlobalTextureRegistry.h"

#include <array>
#include <span>
#include <unordered_set>

namespace cerberus
{
	// Opaque then Masked, each split by culling state. Stable within each range.
	struct RasterDrawRange
	{
		uint32_t FirstInstance = 0;
		uint32_t Count = 0;
		uint32_t StreamOffset = 0; // uint32 words, independently decodable
		// Total triangles in this draw range, counted once per submesh instance.
		uint32_t TriangleCount = 0;
		uint64_t MeshletDrawCapacity = 0;
		// Maximum work-item chunks across instances: sum of ceil(max(1, MeshletCount) / 64).
		uint64_t MeshletChunkCapacity = 0;
	};
	constexpr uint32_t RasterBucketCount = 4;
	// Opaque back/none, then masked back/none; shared with pipeline setup.
	constexpr uint32_t GetRasterBucketIndex(bool masked, bool twoSided)
	{
		return uint32_t(masked) * 2u + uint32_t(twoSided);
	}
	class Texture2D;
	class TextureCube;
	struct EnvironmentMap;

	static_assert(sizeof(MeshSource::Vertex) == 14 * sizeof(float), "RT vertex fetch expects MeshSource::Vertex to contain 14 tightly packed floats");
	static_assert(sizeof(MeshSource::Index) == 3 * sizeof(uint32_t), "RT index fetch expects tightly packed uint32 triangle indices");

	// GPU-facing data indexed by gl_InstanceCustomIndexEXT. There is one entry for
	// every TLAS instance; Cerberus currently creates one TLAS instance per submesh.
	struct RayTracingInstanceData
	{
		uint64_t VertexBufferAddress = 0;
		uint64_t IndexBufferAddress = 0;
		uint32_t MaterialIndex = 0;
		uint32_t FirstIndex = 0;
		uint32_t BaseVertex = 0;
		uint32_t Reserved = 0;
	};

	static_assert(sizeof(RayTracingInstanceData) == 32, "RayTracingInstanceData must match the std430 shader layout");

	// Per-instance GPU data indexed by gl_InstanceIndex; includes transforms and world-space bounds.
	// alignas(16) matches std430's base alignment for a struct containing mat4 members,
	// so sizeof() here already reflects the GLSL array stride instead of a tightly-packed size.
	struct alignas(16) GPUInstanceData
	{
		glm::mat4 WorldTransform = math::MatFactory::CreateIdentityMat4();
		glm::mat4 NormalTransform = math::MatFactory::CreateIdentityMat4();
		glm::vec4 WorldBoundingSphere = glm::vec4(0.0f);
		uint32_t MaterialIndex = 0;
		uint32_t VertexOffset = 0; // global, from GeometryPool
		uint32_t FirstIndex = 0;   // global
		uint32_t IndexCount = 0;
		// Meshlet ranges use global pool indices; BucketIndex identifies the opaque/masked and cull-mode bucket.
		// Non-uniform scale disables cone culling when the transformed cone is not conservative.
		uint32_t MeshletOffset = 0;
		uint32_t MeshletCount = 0;
		uint32_t BucketIndex = 0;
		uint32_t DisableConeCulling = 0;
		// Global pool bases for MeshletLocalRange's own vertex-reference/local-triangle
		// offsets (mesh-shader path only); same for every submesh of this instance's asset.
		uint32_t MeshletVertexReferenceOffset = 0;
		uint32_t MeshletLocalTriangleByteOffset = 0;
		// Pads the struct to a multiple of 16 bytes: std430's array stride for a
		// struct containing mat4 members rounds up to its 16-byte base alignment,
		// so the CPU layout must match that padded size, not the tightly-packed one.
		uint32_t Padding0 = 0;
		uint32_t Padding1 = 0;
	};

	static_assert(sizeof(GPUInstanceData) == 192, "GPUInstanceData must match the std430 shader layout");
	static_assert(alignof(GPUInstanceData) == 16, "GPUInstanceData must match std430's base alignment for a struct containing mat4 members");

	struct SkyLightProxy
	{
		Handle<TextureCube> RadianceMap;
		Handle<TextureCube> IrradianceMap;
		float Intensity = 1.0f;
		float SampleLOD = 0.0f;
	};

	struct DirectionalLightProxy
	{
		// Direction points from the shaded surface toward the light, matching the
		// existing Scene/forward-renderer convention.
		glm::vec3 Direction = glm::vec3(0.0f);
		float Intensity = 0.0f;
		glm::vec3 Radiance = glm::vec3(0.0f);
		float Padding = 0.0f;
	};

	// RenderScene is the renderer-side representation of the logical Scene.
	// It owns render proxies, GPU-facing mesh registrations, and RT acceleration
	// structure state. SceneRenderer implementations consume this data instead of
	// carrying scene registry state themselves.
	// Cumulative geometry registration attempts, including failed allocations.
	struct AttemptedGeometryTotals
	{
		uint64_t VertexCount = 0;
		uint64_t IndexCount = 0;
		uint64_t MeshletCount = 0;
		uint64_t MeshletVertexReferenceCount = 0;
		uint64_t MeshletLocalTriangleByteCount = 0;
	};

	class RenderScene final
	{
	public:
		RenderScene();
		~RenderScene();

		bool RegisterMesh(RenderObjectID renderObjectID, const Ref<Mesh>& mesh, const Ref<MaterialTable>& materialTable, const glm::mat4& transform, int32_t submeshIndex = -1);
		// Registers a static batch under one RenderObjectID; UnregisterMesh removes the entire batch.
		bool RegisterMeshInstances(RenderObjectID renderObjectID, const Ref<Mesh>& mesh, const Ref<MaterialTable>& materialTable, const glm::mat4& baseTransform, std::span<const InstanceTransform> instanceTransforms);
		bool UnregisterMesh(RenderObjectID renderObjectID);
		void UpdateMeshTransform(RenderObjectID renderObjectID, const glm::mat4& transform);
		bool UpdateMeshMaterials(RenderObjectID renderObjectID, const Ref<MaterialTable>& materialTable);
		bool UpdateMaterialProxy(const Ref<MaterialAsset>& materialAsset);
		void SetSkyLight(const Ref<EnvironmentMap>& environment, float intensity, uint32_t sampleLOD);
		bool SetDirectionalLights(std::span<const DirectionalLight> directionalLights);
		bool IsRegistered(RenderObjectID renderObjectID) const;

		// Builds pending BLAS and builds/updates TLAS when dirty.
		// Returns true when a valid TLAS is available for tracing.
		bool PrepareRayTracing();

		bool HasRenderableMeshes() const { return m_MeshRegister.MeshInstanceCount > 0; }
		uint32_t GetMeshInstanceCount() const { return m_MeshRegister.MeshInstanceCount; }
		uint32_t GetFailedMeshSourceAllocationCount() const { return static_cast<uint32_t>(m_MeshRegister.MeshSourceAllocationFailed.size()); }
		const AttemptedGeometryTotals& GetAttemptedGeometryTotals() const { return m_MeshRegister.GeometryAttempted; }
		bool HasValidTLAS() const { return m_MeshRegister.ASRegisterInfo.TLAS.IsValid(); }
		Handle<AccelerationStructure> GetTLAS() const { return m_MeshRegister.ASRegisterInfo.TLAS; }

		// Render-friendly material table. MeshInstanceProxy::MaterialProxyIndex indexes this array.
		const std::vector<MaterialProxy>& GetMaterialProxies() const { return m_MeshRegister.MaterialProxies; }
		std::span<const Handle<MeshInstanceProxy>> GetRasterMeshInstances() const
		{
			return m_MeshRegister.RasterMeshInstances;
		}
		// Total scene triangles counted once per registered submesh instance, independent of render passes.
		uint64_t GetTotalTriangleCount() const;
		const MaterialProxy* GetMaterialProxy(uint32_t materialProxyIndex) const;
		const GlobalTextureRegistry& GetTextureRegistry() const { return m_TextureRegistry; }

		// Build contiguous raster bucket ranges and optionally encode the direct draw stream.
		// Ranges are required by all submission modes; the stream is only needed for direct draws.
		void BuildDrawStream(bool buildStream = true);
		std::span<const uint32_t> GetDrawStream() const { return m_DrawStream; }
		uint32_t GetDrawStreamCount() const { return m_DrawStreamCount; }
		const std::array<RasterDrawRange, RasterBucketCount>& GetDrawRanges() const { return m_DrawRanges; }

		// Upload GPUInstanceData in draw-stream order into the current frame slot's host-visible buffer.
		void BuildInstanceBuffer(uint32_t frameIndex);
		uint64_t GetInstanceBufferAddress(uint32_t frameIndex) const;
		uint32_t GetInstanceCount() const { return static_cast<uint32_t>(m_MeshRegister.RasterMeshInstances.size()); }

		// Optionally retain CPU instance data for debug visualization; disabled by default.
		void SetCacheInstanceDataForDebug(bool enabled) { m_CacheInstanceDataForDebug = enabled; }
		std::span<const GPUInstanceData> GetLastInstanceDataCPU() const { return m_LastInstanceDataCPU; }

		// Build one indirect command per raster instance in bucket order, matching GPUInstanceData.
		// Each command uses instanceCount=1 and firstInstance equal to its instance-data index.
		void BuildIndirectArgs(uint32_t frameIndex);
		Handle<GPUBuffer> GetIndirectArgsBuffer(uint32_t frameIndex) const { return m_IndirectArgsBuffers[frameIndex]; }

		const std::vector<RayTracingInstanceData>& GetRayTracingInstances() const { return m_RayTracingInstances; }
		const SkyLightProxy& GetSkyLight() const { return m_SkyLight; }
		const std::array<DirectionalLightProxy, MaxDirectionalLightCount>& GetDirectionalLights() const { return m_DirectionalLights; }
		uint32_t GetDirectionalLightCount() const { return m_DirectionalLightCount; }

		// Shared geometry storage for every mesh registered by this scene.
		GeometryPool& GetGeometryPool() { return m_GeometryPool; }

		// Explicit shutdown is useful because the owning SceneRenderer can decide to
		// wait for the GPU before releasing render-scene resources. Safe to call more
		// than once.
		void Shutdown();

	private:
		Handle<MeshSourceProxy> GetOrCreateMeshSourceProxy(const Ref<MeshSource>& meshSource);

		Ref<MaterialAsset> ResolveMaterialAsset(
			const Ref<MeshSource>& meshSource,
			const Ref<MaterialTable>& materialTable,
			uint32_t materialSlot) const;
		uint32_t RegisterMaterialProxy(const Ref<MaterialAsset>& materialAsset);
		uint32_t RegisterTextureProxy(AssetHandle textureAsset, bool srgb);
		GPUMaterialData BuildMaterialGPUData(const Ref<MaterialAsset>& materialAsset);
		void ClearMaterialProxies();
		void ClearTextureProxies();

		void BuildPendingBLAS();
		void BuildOrUpdateTLAS();
		void FlushPendingRTASDeletes();
		void DestroyAllMeshProxies();
		void ResetRayTracingDirtyFlags();

		// Invalidates the cached draw stream and per-frame instance/indirect buffers.
		void MarkInstanceDataDirty();

	private:
		// The geometry pool must outlive its mesh proxies and deferred frees.
		GeometryPool m_GeometryPool;
		std::vector<Handle<MeshInstanceProxy>> m_OrderedRasterInstances;
		std::vector<uint32_t> m_RasterBucketIndices;
		// Raster bucket indices in post-scatter order, matching m_OrderedRasterInstances.
		std::vector<uint32_t> m_OrderedBucketIndices;
		std::array<RasterDrawRange, RasterBucketCount> m_DrawRanges{};

		// One instance buffer per frame slot, recreated only when the instance count exceeds capacity.
		static constexpr uint32_t InstanceBufferFrameCount = 3;
		std::array<Handle<GPUBuffer>, InstanceBufferFrameCount> m_InstanceBuffers;
		std::array<uint32_t, InstanceBufferFrameCount> m_InstanceBufferCapacity{};
		std::array<Handle<GPUBuffer>, InstanceBufferFrameCount> m_IndirectArgsBuffers;
		std::array<uint32_t, InstanceBufferFrameCount> m_IndirectArgsCapacity{};

		// See SetCacheInstanceDataForDebug/GetLastInstanceDataCPU.
		bool m_CacheInstanceDataForDebug = false;
		std::vector<GPUInstanceData> m_LastInstanceDataCPU;

		struct MeshRegister
		{
			struct RegisteredMeshInstance
			{
				MeshHandle MeshAssetHandle = 0;
				MeshSourceHandle MeshSourceAssetHandle = 0;
				std::vector<Handle<MeshInstanceProxy>> SubmeshInstances;
				// Mirrors RegisterMesh's submeshFilter >= 0 case: the caller's
				// transform already bakes in that one submesh's node Transform,
				// so UpdateMeshTransform must not reapply it either -- it used
				// to unconditionally reapply it for every instance, which
				// re-rotated/re-scaled a split entity on top of its already-
				// baked pose the moment it moved.
				bool SubmeshFiltered = false;
			};

			struct AccelerationStructureInfo
			{
				std::vector<Handle<MeshSourceProxy>> BLASToBuild;
				std::vector<Handle<AccelerationStructure>> PendingBLASToDestroy;
				std::vector<Handle<MeshSourceProxy>> PendingMeshSourcesToDestroy;

				bool UpdateTLAS = false;

				// BLAS/MeshSource invalidated. Requires safe rebuild + pending deletes.
				bool ASNeedsSafeRebuild = false;

				// Only TLAS contents changed, e.g. transform update.
				// Does not destroy BLAS, but still cannot update/rebuild TLAS while GPU uses old TLAS.
				bool TLASNeedsSafeUpdate = false;

				Handle<AccelerationStructure> TLAS;
			} ASRegisterInfo;

			// One entry per logical Scene object. Multiple RenderObjectIDs may share
			// the same Mesh/MeshSource assets without sharing transform state.
			std::unordered_map<RenderObjectID, RegisteredMeshInstance> RegisteredMeshInstances;
			std::unordered_map<MeshSourceHandle, Handle<MeshSourceProxy>> MeshSourceRegistered;
			std::unordered_map<MeshSourceHandle, uint32_t> MeshSourceReferenceCounts;
			// Failed allocations are not retried during this RenderScene's lifetime.
			std::unordered_set<MeshSourceHandle> MeshSourceAllocationFailed;
			AttemptedGeometryTotals GeometryAttempted;

			// MaterialAsset handle -> RenderScene-local MaterialProxy table index.
			// The default material is stored separately because it is a renderer resource and
			// therefore intentionally has no persistent AssetHandle.
			std::unordered_map<AssetHandle, uint32_t> MaterialRegistered;
			std::vector<MaterialProxy> MaterialProxies;
			uint32_t DefaultMaterialProxyIndex = InvalidMaterialProxyIndex;

			// Mesh Source Proxy -> Submesh index -> Submesh instance
			std::unordered_map<Handle<MeshSourceProxy>, std::unordered_map<uint32_t, std::vector<Handle<MeshInstanceProxy>>>> MeshInstanceMap;
			// Flat draw order consumed by raster renderers. The per-source map above is
			// retained for future batching/DrawStream work.
			std::vector<Handle<MeshInstanceProxy>> RasterMeshInstances;

			uint32_t MeshInstanceCount = 0;
		} m_MeshRegister;

		GlobalTextureRegistry m_TextureRegistry;

		// Kept in exactly the same order as the instances submitted to the TLAS.
		std::vector<RayTracingInstanceData> m_RayTracingInstances;
		SkyLightProxy m_SkyLight;
		std::array<DirectionalLightProxy, MaxDirectionalLightCount> m_DirectionalLights{};
		uint32_t m_DirectionalLightCount = 0;

		std::vector<uint32_t> m_DrawStream;
		uint32_t m_DrawStreamCount = 0;

		// Never 0, so the zero-initialized "last built" versions below always
		// miss until the first real build. See MarkInstanceDataDirty.
		uint32_t m_InstanceDataVersion = 1;
		uint32_t m_DrawStreamBuiltVersion = 0;
		// BuildDrawStream(false) refreshes ranges without encoding the stream.
		bool m_DrawStreamEncoded = false;
		std::array<uint32_t, InstanceBufferFrameCount> m_InstanceBufferBuiltVersion{};
		std::array<uint32_t, InstanceBufferFrameCount> m_IndirectArgsBuiltVersion{};
	};
}
