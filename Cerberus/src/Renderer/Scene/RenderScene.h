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
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

namespace cerberus
{
	class ComputePipeline;

	struct GeometryDiagnosticPrototype
	{
		std::string Label;
		std::string NodeName;
		std::weak_ptr<const MeshSource> Source;
		uint32_t SubmeshIndex = 0;

		bool CopyGeometry(std::vector<MeshVertex>& vertices, std::vector<MeshTriangleIndices>& triangles) const;
	};

	struct GeometryDiagnosticReport
	{
		std::string Text;
		std::vector<GeometryDiagnosticPrototype> Prototypes;
	};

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
	struct CullView;
	class Texture2D;
	class TextureCube;
	struct EnvironmentMap;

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

	// Shared by every raster instance of the same MeshSource submesh.
	struct GPUSubmeshGeometry
	{
		uint32_t VertexOffset = 0;
		uint32_t FirstIndex = 0;
		uint32_t IndexCount = 0;
		uint32_t MeshletOffset = 0;
		uint32_t MeshletCount = 0;
		uint32_t MeshletVertexReferenceOffset = 0;
		uint32_t MeshletLocalTriangleByteOffset = 0;
	};
	static_assert(sizeof(GPUSubmeshGeometry) == 28);
	static_assert(offsetof(GPUSubmeshGeometry, MeshletLocalTriangleByteOffset) == 24);

	// Layout of the single per-frame buffer: header, instances, shared geometry.
	// The header's address refers to the geometry table inside the same allocation.
	struct alignas(16) GPUInstanceBufferHeader
	{
		uint64_t GeometryAddress = 0;
		uint64_t Padding = 0;
	};
	static_assert(sizeof(GPUInstanceBufferHeader) == 16);
	static_assert(offsetof(GPUInstanceBufferHeader, GeometryAddress) == 0);

	// Indexed by gl_InstanceIndex; geometry is shared, material and transforms are per instance.
	struct alignas(16) GPUInstanceData
	{
		glm::mat3x4 WorldTransformRows = glm::mat3x4(1.0f);
		glm::mat3x4 NormalTransform = glm::mat3x4(1.0f);
		glm::vec4 WorldBoundingSphere = glm::vec4(0.0f);
		uint32_t MaterialIndex = 0;
		uint32_t GeometryIndex = 0;
		uint32_t BucketIndex = 0;
		uint32_t DisableConeCulling = 0; // Mirrored or numerically unsafe inverse.
	};

	static_assert(sizeof(glm::mat3x4) == 48);
	static_assert(sizeof(GPUInstanceData) == 128);
	static_assert(alignof(GPUInstanceData) == 16);
	static_assert(offsetof(GPUInstanceData, WorldTransformRows) == 0);
	static_assert(offsetof(GPUInstanceData, NormalTransform) == 48);
	static_assert(offsetof(GPUInstanceData, WorldBoundingSphere) == 96);
	static_assert(offsetof(GPUInstanceData, MaterialIndex) == 112);
	static_assert(offsetof(GPUInstanceData, GeometryIndex) == 116);
	static_assert(offsetof(GPUInstanceData, BucketIndex) == 120);
	static_assert(offsetof(GPUInstanceData, DisableConeCulling) == 124);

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
	// Prepared payloads, including allocations and uploads that later failed.
	struct AttemptedGeometryTotals
	{
		uint64_t VertexCount = 0;
		uint64_t IndexCount = 0;
		uint64_t ClusterCount = 0;
		uint64_t LevelZeroClusterCount = 0;
		uint64_t ClusterGroupCount = 0;
		uint64_t ClusterNodeCount = 0;
		uint64_t ClusterHierarchyCount = 0;
		uint64_t MeshletVertexReferenceCount = 0;
		uint64_t MeshletLocalTriangleByteCount = 0;
	};

	class RenderScene final
	{
	public:
		explicit RenderScene(const GeometryPoolSpecification& specification = {});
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

		bool HasRenderableMeshes() const { return GetInstanceCount() > 0; }
		uint32_t GetMeshInstanceCount() const { return GetInstanceCount(); }
		uint32_t GetFailedMeshSourceRegistrationCount() const { return static_cast<uint32_t>(m_MeshRegister.FailedMeshSources.size()); }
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
		GeometryDiagnosticReport BuildGeometryDiagnosticReport(const CullView* mainView) const;
		std::string ValidateResidentClusters(Handle<ComputePipeline> pipeline) const;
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
		std::array<RasterDrawRange, RasterBucketCount> m_DrawRanges{};

		// One instance/geometry buffer per frame slot, grown when the combined byte size exceeds capacity.
		static constexpr uint32_t InstanceBufferFrameCount = 3;
		std::array<Handle<GPUBuffer>, InstanceBufferFrameCount> m_InstanceBuffers;
		std::array<uint32_t, InstanceBufferFrameCount> m_InstanceBufferCapacityBytes{};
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
				uint64_t TriangleCount = 0;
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
			// Suppress repeated preparation or upload failures across instances until the scene is recreated.
			std::unordered_set<MeshSourceHandle> FailedMeshSources;
			AttemptedGeometryTotals GeometryAttempted;

			// MaterialAsset handle -> RenderScene-local MaterialProxy table index.
			// The default material is stored separately because it is a renderer resource and
			// therefore intentionally has no persistent AssetHandle.
			std::unordered_map<AssetHandle, uint32_t> MaterialRegistered;
			std::vector<MaterialProxy> MaterialProxies;
			uint32_t DefaultMaterialProxyIndex = InvalidMaterialProxyIndex;

			// Flat raster order. Every registration owns a contiguous range in this list.
			std::vector<Handle<MeshInstanceProxy>> RasterMeshInstances;
			uint64_t TotalTriangleCount = 0;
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
