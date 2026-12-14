#pragma once
#include "Asset/Assets/MeshAsset.h"
#include "Asset/Assets/MaterialAsset.h"
#include "Asset/MeshletData.h"

#include <vector>

namespace cerberus
{
	// Always fully processed. The ONLY type MeshSource's native constructor
	// accepts, and the only type the mesh-processing stage
	// (Asset/Geometry/MeshProcessing.h) -- or a future binary-cache
	// deserializer -- is allowed to produce. There is no "has this been
	// processed yet" question to ask about a value of this type: if one
	// exists, it has been, by construction.
	struct ProcessedMeshGeometry
	{
		std::vector<MeshVertex> Vertices;
		std::vector<MeshTriangleIndices> Indices;
		std::vector<Submesh> Submeshes;           // MeshletOffset/MeshletCount correctly set.
		std::vector<Ref<MaterialAsset>> Materials; // Resolved engine assets, indexed by Submesh::MaterialIndex.

		std::vector<GPUMeshletBounds> MeshletBounds;
		std::vector<MeshletRange> MeshletRanges;
		std::vector<uint32_t> MeshletVertexReferences;
		std::vector<uint8_t> MeshletLocalTriangles;
		std::vector<MeshletLocalRange> MeshletLocalRanges;
	};
}
