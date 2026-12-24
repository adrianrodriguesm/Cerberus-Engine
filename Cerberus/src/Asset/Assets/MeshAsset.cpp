#include "pch.h"
#include "MeshAsset.h"

#include "Asset/AssetManager.h"
#include "Asset/Geometry/GeometryImporterBackend.h"
#include "Asset/Geometry/ImportedMeshGeometry.h"
#include "Asset/Geometry/MeshImportCommon.h"
#include "Asset/Geometry/MeshProcessing.h"
#include "Asset/Geometry/ProcessedMeshGeometry.h"

#include <algorithm>

namespace cerberus
{
	namespace
	{
		// Resolves every material slot an ImportedMeshGeometry needs into a
		// concrete MaterialAsset, honoring MeshSourceProperties' per-slot and
		// per-submesh overrides -- mirrors MeshAsset.cpp's old LoadMaterials
		// orchestration exactly, including its "even an overridden material
		// still gets the backend's own data applied on top, and is
		// re-serialized if that changed it" behavior.
		std::vector<Ref<MaterialAsset>> ResolveImportedMaterials(const MeshSourceProperties& properties, ImportedMeshGeometry& imported)
		{
			const std::string meshSourceName = properties.Filepath.stem().string();
			const std::filesystem::path sourceDirectory = properties.Filepath.parent_path();
			const auto textureFilenameIndex = BuildTextureFilenameIndex(sourceDirectory);

			uint32_t materialSlotCount = static_cast<uint32_t>(imported.Materials.size());
			for (const Submesh& submesh : imported.Submeshes)
			{
				materialSlotCount = std::max(materialSlotCount, submesh.MaterialIndex + 1);
			}
			materialSlotCount = std::max(materialSlotCount, 1u);
			imported.Materials.resize(materialSlotCount);

			std::vector<Ref<MaterialAsset>> resolvedMaterials(materialSlotCount);

			for (const auto& [materialSlot, materialHandle] : properties.MaterialSlots)
			{
				if (materialSlot >= resolvedMaterials.size())
				{
					NV_CORE_WARN("Mesh material table references invalid material slot {0}", materialSlot);
					continue;
				}

				if (Ref<MaterialAsset> materialAsset = AssetManager::GetAsset<MaterialAsset>(materialHandle))
				{
					resolvedMaterials[materialSlot] = materialAsset;
				}
				else
				{
					NV_CORE_WARN("Invalid material handle for material slot {0}; using imported/default material", materialSlot);
				}
			}

			for (const auto& [submeshIndex, materialHandle] : properties.SubmeshMaterials)
			{
				if (submeshIndex >= imported.Submeshes.size())
				{
					NV_CORE_WARN("Mesh material override references invalid submesh index {0}", submeshIndex);
					continue;
				}

				const uint32_t materialIndex = imported.Submeshes[submeshIndex].MaterialIndex;
				if (materialIndex >= resolvedMaterials.size())
				{
					resolvedMaterials.resize(materialIndex + 1);
				}
				if (resolvedMaterials[materialIndex])
				{
					continue;
				}

				if (Ref<MaterialAsset> materialAsset = AssetManager::GetAsset<MaterialAsset>(materialHandle))
				{
					resolvedMaterials[materialIndex] = materialAsset;
				}
				else
				{
					NV_CORE_WARN("Invalid material override handle for submesh {0}; using imported/default material", submeshIndex);
				}
			}

			for (uint32_t materialIndex = 0; materialIndex < resolvedMaterials.size(); materialIndex++)
			{
				static const ImportedMaterialSource s_DefaultMaterialSource;
				const ImportedMaterialSource& source = materialIndex < imported.Materials.size()
					? imported.Materials[materialIndex] : s_DefaultMaterialSource;

				if (resolvedMaterials[materialIndex])
				{
					if (ApplyImportedMaterial(resolvedMaterials[materialIndex], source, sourceDirectory, textureFilenameIndex))
					{
						AssetImporter::Serialize(resolvedMaterials[materialIndex]);
					}
					continue;
				}

				resolvedMaterials[materialIndex] = LoadOrCreateImportedMaterial(source, materialIndex, meshSourceName, sourceDirectory, textureFilenameIndex);
			}

			for (Submesh& submesh : imported.Submeshes)
			{
				if (submesh.MaterialIndex >= resolvedMaterials.size() || !resolvedMaterials[submesh.MaterialIndex])
				{
					NV_CORE_WARN("Submesh {0} has invalid material index {1}; falling back to slot 0", submesh.MeshName, submesh.MaterialIndex);
					submesh.MaterialIndex = 0;
				}
			}

			return resolvedMaterials;
		}

		// Backend selection + import + material resolution + meshlet
		// generation, in one place -- what MeshSource's old
		// MeshSourceProperties constructor used to do directly. On any
		// failure, returns an empty ProcessedMeshGeometry (every vector
		// empty), same observable outcome as the old constructor's early
		// `return;` with every member left at its default-constructed state.
		ProcessedMeshGeometry ImportMeshSourceGeometry(const MeshSourceProperties& properties)
		{
			const Scope<GeometryImporterBackend> backend = CreateGeometryImporterBackend(properties.Filepath);
			if (!backend)
			{
				NV_CORE_ERROR("No geometry importer backend for file: {0}", properties.Filepath.string());
				return {};
			}

			ImportedMeshGeometry imported;
			if (!backend->Import(properties.Filepath, properties.OptimizeMeshes, imported))
			{
				return {};
			}

			std::vector<Ref<MaterialAsset>> resolvedMaterials = ResolveImportedMaterials(properties, imported);
			return BuildProcessedGeometry(std::move(imported), std::move(resolvedMaterials));
		}
	}

	MeshSource::MeshSource(ProcessedMeshGeometry&& geometry)
		: m_Indices(std::move(geometry.Indices))
		, m_Vertices(std::move(geometry.Vertices))
		, m_Submeshes(std::move(geometry.Submeshes))
		, m_MeshletsBounds(std::move(geometry.MeshletBounds))
		, m_ClusterIndexRanges(std::move(geometry.ClusterIndexRanges))
		, m_MeshletVertexReferences(std::move(geometry.MeshletVertexReferences))
		, m_MeshletLocalTriangles(std::move(geometry.MeshletLocalTriangles))
		, m_ClusterLocalGeometryRanges(std::move(geometry.ClusterLocalGeometryRanges))
		, m_ClusterHierarchies(std::move(geometry.ClusterHierarchies))
		, m_MaterialsAsset(std::move(geometry.Materials))
	{
	}

	MeshSource::MeshSource(const MeshSourceProperties& properties)
		: MeshSource(ImportMeshSourceGeometry(properties))
	{
		m_Properties = properties;
	}

	MeshSource::~MeshSource()
	{
		m_Indices.clear();
		m_Vertices.clear();
		m_Submeshes.clear();
	}

	////////////////////////////////////////////////////////
	// Mesh
	////////////////////////////////////////////////////////
	Mesh::Mesh(Ref<MeshSource> meshSource)
		: m_MeshSource(meshSource)
	{
		const auto& meshMaterials = meshSource->GetMaterialsAsset();

		uint32_t materialSlotCount = (uint32_t)meshMaterials.size();
		for (const Submesh& submesh : meshSource->GetSubmeshes())
		{
			materialSlotCount = std::max(materialSlotCount, submesh.MaterialIndex + 1);
		}

		materialSlotCount = std::max(materialSlotCount, 1u);
		m_Materials = CreateRef<MaterialTable>(materialSlotCount);

		for (uint32_t i = 0; i < meshMaterials.size(); i++)
		{
			if (!meshMaterials[i])
			{
				continue;
			}

			m_Materials->SetMaterial(i, meshMaterials[i]->Handle);
		}
	}

	Mesh::Mesh(const Ref<MeshSource>& meshSource, const Ref<MaterialTable>& materialTable)
		: m_MeshSource(meshSource), m_Materials(materialTable)
	{
	}

	Mesh::Mesh(const Ref<Mesh>& other)
		: m_MeshSource(other->m_MeshSource), m_Materials(other->m_Materials)
	{}

	Mesh::~Mesh()
	{
	}
}
