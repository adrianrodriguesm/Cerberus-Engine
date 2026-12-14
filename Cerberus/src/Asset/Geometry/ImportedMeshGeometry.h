#pragma once
#include "Asset/Assets/MeshAsset.h"
#include "Asset/Geometry/ImportedMaterialSource.h"

#include <vector>

namespace cerberus
{
	// Raw backend output. Never meshlet-processed -- MeshSource never accepts
	// this type directly, only the mesh-processing stage
	// (Asset/Geometry/MeshProcessing.h) does.
	struct ImportedMeshGeometry
	{
		std::vector<MeshVertex> Vertices;
		std::vector<MeshTriangleIndices> Indices;
		std::vector<Submesh> Submeshes;               // MeshletOffset/MeshletCount still at Submesh{}'s (0,0) default here.
		std::vector<ImportedMaterialSource> Materials; // Raw backend material data, not yet resolved engine assets.
	};
}
