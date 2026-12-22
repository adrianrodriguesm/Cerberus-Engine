#pragma once

#include "Asset/Assets/MeshAsset.h"
#include "Asset/MeshletData.h"

#include <span>

namespace cerberus
{
	struct SubmeshMeshletStats
	{
		uint32_t MeshletCount = 0;
		float AvgTriangles = 0.0f;
		float AvgVertices = 0.0f;
	};

	// Reorders submeshIndices in place into meshlet-contiguous order
	// (meshopt_buildMeshlets with the limits in MeshletData.h, cone_weight 0.25, then
	// meshopt_optimizeMeshlet per meshlet), and appends each meshlet's bounds
	// (meshopt_computeMeshletBounds) and index range to outMeshlets/outRanges
	// (same order, so outMeshlets[i]/outRanges[i] describe the same meshlet).
	// The triangle *set* is unchanged -- only the order within submeshIndices
	// changes -- so the submesh's own BaseVertex/VertexCount/BaseIndex/
	// IndexCount stay valid with no changes needed elsewhere.
	//
	// submeshVertices/submeshIndices must already be sliced to one submesh's
	// own range (e.g. std::span(meshSource.Vertices).subspan(submesh.BaseVertex,
	// submesh.VertexCount)) -- MeshSource stores indices local to each
	// submesh's own vertex range (not global across the whole MeshSource), so
	// no extra base-vertex offsetting is needed here; outRanges' FirstIndex is
	// local in that same sense (relative to submeshIndices' own start, i.e.
	// the submesh's BaseIndex once the caller adds it back).
	//
	// outVertexReferences/outLocalTriangles/outLocalRanges are meshoptimizer's
	// per-meshlet output for the mesh-shader path, appended the same way as
	// outMeshlets/outRanges. Debug builds assert they reproduce submeshIndices.
	SubmeshMeshletStats BuildMeshletsForSubmesh(
		std::span<const MeshSource::Vertex> submeshVertices,
		std::span<MeshSource::Index> submeshIndices,
		std::vector<GPUMeshletBounds>& outMeshlets,
		std::vector<MeshletRange>& outRanges,
		std::vector<uint32_t>& outVertexReferences,
		std::vector<uint8_t>& outLocalTriangles,
		std::vector<MeshletLocalRange>& outLocalRanges);
}
