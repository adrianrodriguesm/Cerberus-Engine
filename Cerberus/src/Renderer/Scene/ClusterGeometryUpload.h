#pragma once

#include "Asset/MeshletData.h"
#include "Renderer/Scene/ClusterHierarchyGPU.h"

#include <cstdint>
#include <vector>

namespace cerberus
{
	class MeshSource;

	struct ClusterGeometryCounts
	{
		uint64_t Indices = 0;
		uint64_t Clusters = 0;
		uint64_t VertexReferences = 0;
		uint64_t LocalTriangleBytes = 0;
		uint64_t Groups = 0;
		uint64_t Nodes = 0;
	};

	// Measures all levels from the processed tables without allocating upload arrays.
	[[nodiscard]] bool MeasureClusterGeometry(const MeshSource& source, ClusterGeometryCounts& counts);

	// Owns one mesh source's staging inputs. Vertices stay in MeshSource.
	struct ClusterGeometryUpload
	{
		std::vector<uint32_t> Indices;
		std::vector<GPUMeshletBounds> ClusterBounds;
		std::vector<ClusterIndexRange> ClusterIndexRanges;
		std::vector<ClusterLocalGeometryRange> ClusterLocalGeometryRanges;
		std::vector<uint32_t> VertexReferences;
		std::vector<uint8_t> LocalTriangles;

		std::vector<GPUClusterLink> ClusterLinks;
		std::vector<GPUClusterGroup> ClusterGroups;
		std::vector<GPUClusterBVHNode> ClusterNodes;
		// One descriptor per submesh, including empty slots. Add pool bases only during upload.
		std::vector<GPUClusterHierarchy> Hierarchies;
	};

	// Requires processed geometry. Failure leaves output unchanged.
	[[nodiscard]] bool PrepareClusterGeometryUpload(const MeshSource& meshSource, ClusterGeometryUpload& output);
}
