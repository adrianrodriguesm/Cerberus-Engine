#pragma once
#include "Asset/Assets/MeshAsset.h"
#include "Asset/Assets/MaterialAsset.h"
#include "Asset/MeshletData.h"
#include "Asset/ClusterHierarchy/ClusterHierarchy.h"

#include <vector>

namespace cerberus
{
	// An empty processing result must never replace a mesh source.
	struct ProcessedMeshGeometry
	{
		std::vector<MeshVertex> Vertices;
		std::vector<MeshTriangleIndices> Indices;
		std::vector<Submesh> Submeshes;           // MeshletOffset/MeshletCount correctly set.
		std::vector<Ref<MaterialAsset>> Materials; // Resolved engine assets, indexed by Submesh::MaterialIndex.

		std::vector<GPUMeshletBounds> MeshletBounds;
		std::vector<ClusterIndexRange> ClusterIndexRanges;
		std::vector<uint32_t> MeshletVertexReferences;
		std::vector<uint8_t> MeshletLocalTriangles;
		std::vector<ClusterLocalGeometryRange> ClusterLocalGeometryRanges;

		// When populated, hierarchy indices match submesh indices.
		std::vector<ClusterHierarchy> ClusterHierarchies;

		[[nodiscard]] bool IsEmpty() const
		{
			return Vertices.empty() || Indices.empty() || Submeshes.empty();
		}
	};
}
