#pragma once

#include "Core/Handle.h"
#include "Renderer/RayTracing/AccelerationStructure.h"
#include "Renderer/Scene/Proxies/MeshProxy.h"
#include "Renderer/Scene/Proxies/MaterialProxy.h"
#include "Asset/Assets/MaterialAsset.h"
#include "Asset/Assets/MeshAsset.h"
#include "Renderer/Core/RenderObjectID.h"
#include "Scene/SceneEnvironment.h"
#include "Renderer/Scene/GlobalTextureRegistry.h"

#include <array>
#include <span>

namespace cerberus
{
	// Opaque then Masked, each split by culling state. Stable within each range.
	struct RasterDrawRange
	{
		uint32_t FirstInstance = 0;
		uint32_t Count = 0;
		uint32_t StreamOffset = 0; // uint32 words, independently decodable
		// Sum of this range's instances' submesh.IndexCount / 3, computed once
		// in BuildDrawStream() -- lets a benchmark report what was actually
		// submitted per pass instead of the whole scene's static triangle
		// count, which matters once culling (weeks 2-3) makes the two differ.
		uint32_t TriangleCount = 0;
		uint64_t MeshletDrawCapacity = 0;
		// Worst-case number of InstanceCull's meshlet work-item chunks this
		// bucket can produce: ceil(max(1, submesh.MeshletCount) / 64) summed
		// per instance. Sized separately from MeshletDrawCapacity (one entry
		// per meshlet) since a chunk covers up to 64 meshlets.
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

	// GPU-facing data indexed by gl_InstanceIndex in the raster vertex shaders
	// (PreDepth, Shadow, Forward), one entry per raster mesh instance -- see
	// docs/tasks/done/T4-instances-indirect.md. NormalTransform is the
	// inverse-transpose of WorldTransform, computed here instead of per-vertex
	// in the shader. WorldBoundingSphere (xyz center, w radius) is for GPU
	// culling (T5); unused by anything in T4.
	struct GPUInstanceData
	{
		glm::mat4 WorldTransform = math::MatFactory::CreateIdentityMat4();
		glm::mat4 NormalTransform = math::MatFactory::CreateIdentityMat4();
		glm::vec4 WorldBoundingSphere = glm::vec4(0.0f);
		uint32_t MaterialIndex = 0;
		uint32_t VertexOffset = 0; // global, from GeometryPool
		uint32_t FirstIndex = 0;   // global
		uint32_t IndexCount = 0;
		// MeshletOffset/MeshletCount: global, from GeometryPool
		// (MeshSourceProxy::GlobalFirstMeshlet), same reasoning as
		// VertexOffset/FirstIndex. BucketIndex: this instance's raster bucket
		// (opaque/masked x back/none, see GetRasterBucketIndex) -- lets a
		// shader read it directly instead of searching
		// BucketFirstInstance/BucketCount ranges (see InstanceCull.comp).
		// DisableConeCulling: set when this instance's scale is non-uniform
		// enough that transforming a meshlet's cone axis by NormalTransform
		// stops being a conservative backface test (see
		// RenderScene::BuildInstanceBuffer/MeshletCull.comp).
		uint32_t MeshletOffset = 0;
		uint32_t MeshletCount = 0;
		uint32_t BucketIndex = 0;
		uint32_t DisableConeCulling = 0;
	};

	static_assert(sizeof(GPUInstanceData) == 176, "GPUInstanceData must match the std430 shader layout");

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
	class RenderScene final
	{
	public:
		RenderScene();
		~RenderScene();

		bool RegisterMesh(RenderObjectID renderObjectID, const Ref<Mesh>& mesh, const Ref<MaterialTable>& materialTable, const glm::mat4& transform, int32_t submeshIndex = -1);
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
		bool HasValidTLAS() const { return m_MeshRegister.ASRegisterInfo.TLAS.IsValid(); }
		Handle<AccelerationStructure> GetTLAS() const { return m_MeshRegister.ASRegisterInfo.TLAS; }

		// Render-friendly material table. MeshInstanceProxy::MaterialProxyIndex indexes this array.
		const std::vector<MaterialProxy>& GetMaterialProxies() const { return m_MeshRegister.MaterialProxies; }
		std::span<const Handle<MeshInstanceProxy>> GetRasterMeshInstances() const
		{
			return m_MeshRegister.RasterMeshInstances;
		}
		// Total triangles across every registered submesh instance -- scene
		// geometric complexity, not a per-frame rasterization count. A raster
		// pass may draw the same instance several times a frame (PreDepth,
		// each shadow cascade, Forward), which would inflate a draw-time sum
		// well past what the scene actually contains; this instead reflects
		// each instance's own submesh IndexCount exactly once, the same way
		// for both scene renderers regardless of how many passes they run.
		uint32_t GetTotalTriangleCount() const;
		const MaterialProxy* GetMaterialProxy(uint32_t materialProxyIndex) const;
		const GlobalTextureRegistry& GetTextureRegistry() const { return m_TextureRegistry; }

		// Classifies/scatters every registered raster mesh instance into
		// GetDrawRanges()'s contiguous per-bucket ranges (needed by every
		// submission mode, to size GPU-culled args and meshlet capacity among
		// other things) and, when buildStream is true, also encodes them into
		// one DrawStreamBuilder stream (see DrawStreamBuilder.h) for
		// ExecuteDrawStream to replay. Pass false when this frame's active
		// submission mode only reads the ranges (GPU-culled or CPU-indirect)
		// and will never call ExecuteDrawStream -- see
		// docs/tasks/T13-gpu-instancing.md Step 2. Rebuilt once per frame by
		// the raster SceneRenderer and then replayed as many times as needed
		// (PreDepth, each shadow cascade, Forward) instead of each pass
		// re-walking mesh instances.
		void BuildDrawStream(bool buildStream = true);
		std::span<const uint32_t> GetDrawStream() const { return m_DrawStream; }
		uint32_t GetDrawStreamCount() const { return m_DrawStreamCount; }
		const std::array<RasterDrawRange, RasterBucketCount>& GetDrawRanges() const { return m_DrawRanges; }

		// Rewrites the current frame-in-flight's GPUInstanceData buffer from
		// RasterMeshInstances, in the same order BuildDrawStream() walks them
		// (both Direct and Indirect submission rely on that order matching).
		// Written every frame unconditionally rather than only on scene/
		// transform changes -- simpler, and the task this is from (T4) allows
		// it as long as it doesn't show up in the profile. TODO: dirty
		// tracking if it does.
		//
		// Host-visible, CPU-written before the submit each frame-in-flight
		// uses its own copy of this buffer, so the write is visible to the
		// device with no barrier -- see docs/tasks/done/T4-instances-indirect.md.
		// Do not add buffer tracking to RenderGraph for this in T4; that is a
		// week-2 TODO, once compute writes it instead of the host.
		void BuildInstanceBuffer(uint32_t frameIndex);
		uint64_t GetInstanceBufferAddress(uint32_t frameIndex) const;
		uint32_t GetInstanceCount() const { return static_cast<uint32_t>(m_MeshRegister.RasterMeshInstances.size()); }

		// When enabled, BuildInstanceBuffer additionally keeps its CPU-side
		// GPUInstanceData array around (normally a function-local temporary,
		// discarded once uploaded) for debug tooling -- see
		// docs/tasks/T7-meshlets.md Step 0 (sphere sanity stats, visualize-
		// culling debug draw). Off by default: the array is small (~650 KB
		// for Bistro) but copying/keeping it every frame is pure waste when
		// nothing is reading it.
		void SetCacheInstanceDataForDebug(bool enabled) { m_CacheInstanceDataForDebug = enabled; }
		std::span<const GPUInstanceData> GetLastInstanceDataCPU() const { return m_LastInstanceDataCPU; }

		// One IndirectDrawCommand per raster mesh instance, same order as
		// BuildInstanceBuffer()/BuildDrawStream() (instanceCount=1,
		// firstInstance=that instance's slot, so each indirect draw reads
		// its own GPUInstanceData exactly like the Direct path's per-draw
		// firstInstance does). BuildDrawStream prepares the shared bucket order
		// first. GetDrawRanges returns contiguous Opaque/Masked ranges, each
		// subdivided by culling state. Indirect offsets are FirstInstance * 20.
		void BuildIndirectArgs(uint32_t frameIndex);
		Handle<GPUBuffer> GetIndirectArgsBuffer(uint32_t frameIndex) const { return m_IndirectArgsBuffers[frameIndex]; }

		const std::vector<RayTracingInstanceData>& GetRayTracingInstances() const { return m_RayTracingInstances; }
		const SkyLightProxy& GetSkyLight() const { return m_SkyLight; }
		const std::array<DirectionalLightProxy, MaxDirectionalLightCount>& GetDirectionalLights() const { return m_DirectionalLights; }
		uint32_t GetDirectionalLightCount() const { return m_DirectionalLightCount; }

		// Shared vertex/index buffer pool every MeshSourceProxy this scene
		// registers allocates out of -- see docs/tasks/done/T3-geometry-pool.md.
		GeometryPool& GetGeometryPool() { return m_GeometryPool; }

		// Explicit shutdown is useful because the owning SceneRenderer can decide to
		// wait for the GPU before releasing render-scene resources. Safe to call more
		// than once.
		void Shutdown();

	private:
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

	private:
		// Declared first so it outlives every MeshSourceProxy allocated from
		// it; Shutdown() destroys those (and flushes their deferred Free()
		// callbacks) explicitly before returning regardless, but this keeps
		// the member order itself consistent with that lifetime requirement.
		GeometryPool m_GeometryPool;
		std::vector<Handle<MeshInstanceProxy>> m_OrderedRasterInstances;
		std::vector<uint32_t> m_RasterBucketIndices;
		// docs/tasks/T7-meshlets.md Step 2: same bucket classification as
		// m_RasterBucketIndices, but indexed by the *ordered* (post-scatter)
		// position -- i.e. m_OrderedBucketIndices[dest] is
		// m_OrderedRasterInstances[dest]'s own bucket, which
		// BuildInstanceBuffer needs to fill GPUInstanceData::BucketIndex
		// without re-deriving it.
		std::vector<uint32_t> m_OrderedBucketIndices;
		std::array<RasterDrawRange, RasterBucketCount> m_DrawRanges{};

		// One GPUInstanceData buffer per frame-in-flight -- see
		// BuildInstanceBuffer()'s comment. Capacity tracks each slot's current
		// element count so BuildInstanceBuffer only recreates the buffer when
		// the instance count grows past it, not on every call.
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
	};
}
