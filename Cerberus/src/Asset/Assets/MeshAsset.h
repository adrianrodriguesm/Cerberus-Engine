#pragma once
#include "Asset/Assets/MaterialAsset.h"
#include "Asset/Asset.h"
#include "Asset/MeshletData.h"
#include <glm/glm.hpp>

struct aiNode;
struct aiAnimation;
struct aiNodeAnim;
struct aiScene;

namespace Assimp {
	class Importer;
}

namespace cerberus
{
	using MeshSourceHandle = AssetHandle;
	using MeshHandle = AssetHandle;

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
		struct Vertex
		{
			glm::vec3 Position;
			glm::vec3 Normal;
			glm::vec3 Tangent;
			glm::vec3 Binormal;
			glm::vec2 Texcoord;
		};
		struct Index
		{
			uint32_t Index0, Index1, Index2;
		};
	public:
		MeshSource(const MeshSourceProperties& properties);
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

		std::vector<Ref<MaterialAsset>>& GetMaterialsAsset() { return m_MaterialsAsset; }
		const std::vector<Ref<MaterialAsset>>& GetMaterialsAsset() const { return m_MaterialsAsset; }
		uint32_t GetMaterialSlotCount() const { return (uint32_t)m_MaterialsAsset.size(); }

		bool GetOptimizeMeshes() const { return m_Properties.OptimizeMeshes; }

		static AssetType GetStaticType() { return AssetType::MeshSource; }
		AssetType GetAssetType() const { return GetStaticType(); }


	private:
		void LoadGeometry();
		// docs/tasks/T7-meshlets.md Step 1: reorders each submesh's own index
		// range into meshlet-contiguous order (BuildMeshletsForSubmesh) --
		// rebuilt on every load, no persistent cache yet (see the task doc's
		// Step 1 write-up for why). Must run after LoadGeometry() has
		// populated m_Submeshes/m_Vertices/m_Indices.
		void BuildMeshlets();
		void LoadMaterials();
		void TraverseNodes(aiNode* node, const glm::mat4& parentTransform = glm::mat4(1.0f), uint32_t level = 0);
	private:
		MeshSourceProperties m_Properties;
		Scope<Assimp::Importer> m_Importer;

		std::vector<Index> m_Indices;
		std::vector<Vertex> m_Vertices;
		std::vector<Submesh> m_Submeshes;
		std::vector<GPUMeshletBounds> m_MeshletsBounds;
		std::vector<MeshletRange> m_MeshletRanges;
		std::vector<uint32_t> m_MeshletVertexReferences;
		std::vector<uint8_t> m_MeshletLocalTriangles;
		std::vector<MeshletLocalRange> m_MeshletLocalRanges;

		// Imported material slots. Submesh::MaterialIndex indexes this array.
		std::vector<Ref<MaterialAsset>> m_MaterialsAsset;

		// Assimp
		const aiScene* m_Scene;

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
