#pragma once

#include "Asset/Assets/MeshAsset.h"

#include <span>

namespace cerberus
{
	struct SubmeshMeshletStats
	{
		uint32_t MeshletCount = 0;
		float AvgTriangles = 0.0f;
		float AvgVertices = 0.0f;
	};

	// docs/tasks/T7-meshlets.md Step 1: reorders submeshIndices in place into
	// meshlet-contiguous order (meshopt_buildMeshlets, 64 verts/124 tris max,
	// cone_weight 0.25, then meshopt_optimizeMeshlet per meshlet). The
	// triangle *set* is unchanged -- only the order within submeshIndices
	// changes -- so the submesh's own BaseVertex/VertexCount/BaseIndex/
	// IndexCount stay valid with no changes needed elsewhere.
	//
	// The GPU-side meshlet table (meshopt_computeMeshletBounds' sphere/cone,
	// per-meshlet offsets) is intentionally not computed/stored here -- that
	// is Step 3's job once an actual GPU consumer exists; Step 1 only needs
	// the reordering and these stats.
	//
	// submeshVertices/submeshIndices must already be sliced to one submesh's
	// own range (e.g. std::span(meshSource.Vertices).subspan(submesh.BaseVertex,
	// submesh.VertexCount)) -- MeshSource stores indices local to each
	// submesh's own vertex range (not global across the whole MeshSource), so
	// no extra base-vertex offsetting is needed here.
	SubmeshMeshletStats BuildMeshletsForSubmesh(
		std::span<const MeshSource::Vertex> submeshVertices,
		std::span<MeshSource::Index> submeshIndices);
}
