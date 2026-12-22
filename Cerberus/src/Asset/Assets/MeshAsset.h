#pragma once
#include "Asset/Assets/MaterialAsset.h"
#include "Asset/ClusterHierarchy/ClusterHierarchy.h"
#include "Asset/Asset.h"
#include "Asset/MeshletData.h"
#include <glm/glm.hpp>

namespace cerberus
{
	// Defined in Asset/Geometry/ProcessedMeshGeometry.h, which itself includes
	// this header (for MeshVertex/MeshTriangleIndices/Submesh) -- forward
	// declared here instead of included, to avoid the cycle. Only used as an
	// rvalue-reference constructor parameter below, so the declaration alone
	// is enough; MeshAsset.cpp includes the real header.
	struct ProcessedMeshGeometry;

	using MeshSourceHandle = AssetHandle;
	using MeshHandle = AssetHandle;

	// Lifted out of MeshSource to free scope so an importer backend
	// (Asset/Geometry/GeometryImporterBackend.h) can fill these directly
	// without depending on MeshSource's own definition. MeshSource::Vertex/
	// Index below are kept as aliases, so every existing call site
	// (BuildMeshletsForSubmesh, RenderScene's static_asserts, ...) is
	// unaffected.
	struct MeshVertex
	{
		glm::vec3 Position;
		glm::vec3 Normal;
		glm::vec3 Tangent;
		glm::vec3 Binormal;
		glm::vec2 Texcoord;
	};
	struct MeshTriangleIndices
	{
		uint32_t Index0, Index1, Index2;
	};

	class Submesh
	{
	public:
		uint32_t BaseVertex;
		uint32_t BaseIndex;
		uint32_t MaterialIndex;
		uint32_t IndexCount;
		uint32_t VertexCount;
		// docs/tasks/T7-meshlets.md Step 2: this submesh's own meshlets, local
		// to MeshSource::GetMeshlets()/GetMeshletRanges() (same convention as
		// BaseVertex/BaseIndex -- GlobalFirstMeshlet adds the pool allocation's
		// own base on top, same as GlobalVertexOffset/GlobalFirstIndex do).
		uint32_t MeshletOffset = 0;
		uint32_t MeshletCount = 0;

		glm::mat4 Transform{ 1.0f };

		std::string NodeName, MeshName;
	};

	struct MeshSourceProperties
	{
		std::filesystem::path Filepath;
		// Version 2: imported/serialized materials keyed by Assimp material slot.
		std::map<uint32_t, AssetHandle> MaterialSlots;

		// Version 1 compatibility: old .meta files keyed materials by submesh.
		// They are migrated to MaterialSlots the next time the MeshSource is loaded.
		std::map<uint32_t, AssetHandle> SubmeshMaterials;

		// aiProcess_OptimizeMeshes merges meshes sharing a material, which destroys
		// the per-object granularity later per-instance/mesh culling needs. Defaults
		// to true (existing behavior); absent from every .meta written before this
		// existed, which also defaults to true on load.
		bool OptimizeMeshes = true;
	};

	// MeshSource is a representation of an actual asset file on disk (e.g .fbx, .obj, etc)
	// Meshes are basically intances created from a MeshSource
	class MeshSource : public Asset
	{
	public:
		// Kept as aliases (not a redefinition) so every existing call site --
		// BuildMeshletsForSubmesh, RenderScene's static_asserts, GeometryPool
		// upload code -- keeps compiling against MeshSource::Vertex/Index
		// unchanged, while an importer backend fills the free-scope
		// MeshVertex/MeshTriangleIndices above without depending on MeshSource.
		using Vertex = MeshVertex;
		using Index = MeshTriangleIndices;

	public:
		// The only way geometry data reaches a MeshSource going forward. Never
		// calls BuildMeshletsForSubmesh or any importer backend -- a
		// ProcessedMeshGeometry (Asset/Geometry/ProcessedMeshGeometry.h) is
		// fully processed by construction, so there is nothing left to do
		// besides take ownership of its fields. No file, no Assimp, no
		// OpenUSD knowledge required or possible here.
		explicit MeshSource(ProcessedMeshGeometry&& geometry);

		// Existing signature, now a thin wrapper: resolves the right
		// GeometryImporterBackend by extension, runs it to get an
		// ImportedMeshGeometry, resolves its materials, calls
		// BuildProcessedGeometry(), and forwards the result into the
		// constructor above. Kept so every existing call site
		// (MeshSourceSerializer::TryToLoadData) keeps compiling unchanged.
		explicit MeshSource(const MeshSourceProperties& properties);
		~MeshSource();

		std::vector<Submesh>& GetSubmeshes() { return m_Submeshes; }
		const std::vector<Submesh>& GetSubmeshes() const { return m_Submeshes; }

		const std::vector<Index>& GetIndices() const { return m_Indices; }
		const std::vector<Vertex>& GetVertices() const { return m_Vertices; }
		const std::vector<GPUMeshletBounds>& GetMeshlets() const { return m_MeshletsBounds; }
		const std::vector<MeshletRange>& GetMeshletRanges() const { return m_MeshletRanges; }
		// Mesh-shader path: see MeshletLocalRange.
		const std::vector<uint32_t>& GetMeshletVertexReferences() const { return m_MeshletVertexReferences; }
		const std::vector<uint8_t>& GetMeshletLocalTriangles() const { return m_MeshletLocalTriangles; }
		const std::vector<MeshletLocalRange>& GetMeshletLocalRanges() const { return m_MeshletLocalRanges; }

		const std::vector<ClusterHierarchy>& GetClusterHierarchies() const { return m_ClusterHierarchies; }

		std::vector<Ref<MaterialAsset>>& GetMaterialsAsset() { return m_MaterialsAsset; }
		const std::vector<Ref<MaterialAsset>>& GetMaterialsAsset() const { return m_MaterialsAsset; }
		uint32_t GetMaterialSlotCount() const { return (uint32_t)m_MaterialsAsset.size(); }

		bool GetOptimizeMeshes() const { return m_Properties.OptimizeMeshes; }

		static AssetType GetStaticType() { return AssetType::MeshSource; }
		AssetType GetAssetType() const { return GetStaticType(); }

	private:
		MeshSourceProperties m_Properties;

		std::vector<Index> m_Indices;
		std::vector<Vertex> m_Vertices;
		std::vector<Submesh> m_Submeshes;
		std::vector<GPUMeshletBounds> m_MeshletsBounds;
		std::vector<MeshletRange> m_MeshletRanges;
		std::vector<uint32_t> m_MeshletVertexReferences;
		std::vector<uint8_t> m_MeshletLocalTriangles;
		std::vector<MeshletLocalRange> m_MeshletLocalRanges;

		// When populated, hierarchy indices match submesh indices.
		std::vector<ClusterHierarchy> m_ClusterHierarchies;

		// Imported material slots. Submesh::MaterialIndex indexes this array.
		std::vector<Ref<MaterialAsset>> m_MaterialsAsset;

		friend class MeshSourceSerializer;
	};

	class Mesh : public Asset
	{
	public:
		explicit Mesh(Ref<MeshSource> meshSource);
		Mesh(const Ref<MeshSource>& meshSource, const Ref<MaterialTable>& materialTable);
		Mesh(const Ref<Mesh>& other);
		virtual ~Mesh();

		Ref<MeshSource> GetMeshSource() { return m_MeshSource; }
		Ref<MeshSource> GetMeshSource() const { return m_MeshSource; }
		void SetMeshAsset(Ref<MeshSource>& meshSource) { m_MeshSource = meshSource; }

		Ref<MaterialTable> GetMaterialTable() const { return m_Materials; }

		static AssetType GetStaticType() { return AssetType::Mesh; }
		AssetType GetAssetType() const { return GetStaticType(); }

	private:
		Ref<MeshSource> m_MeshSource;

		// Materials
		Ref<MaterialTable> m_Materials;
	};
}
