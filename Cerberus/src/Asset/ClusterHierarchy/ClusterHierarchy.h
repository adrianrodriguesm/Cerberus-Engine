#pragma once

#include "Asset/MeshletData.h"

#include <cstdint>
#include <glm/glm.hpp>
#include <vector>

namespace cerberus
{
	struct ClusterLODBounds
	{
		// Both the sphere and the simplification error are in submesh space.
		glm::vec4 BoundingSphere = glm::vec4(0.0f);
		float GeometricError = 0.0f;
	};

	struct Cluster
	{
		uint32_t GroupIndex = 0;
		// The finer group that produced this cluster, or -1 for original geometry.
		int32_t RefinedGroupIndex = -1;

		GPUMeshletBounds CullingBounds{};
		ClusterLocalGeometryRange LocalGeometryRange{};

		uint32_t TriangleCount = 0;
	};

	struct ClusterGroup
	{
		// The clusters simplified together occupy a contiguous range in Clusters.
		uint32_t FirstCluster = 0;
		uint32_t ClusterCount = 0;
		uint32_t Level = 0;

		// A terminal group has FLT_MAX error and cannot be replaced by a coarser representation.
		ClusterLODBounds SimplifiedBounds{};
	};

	struct ClusterBVHNode
	{
		ClusterLODBounds Bounds{};

		// Leaf nodes reference a group. Internal nodes use -1.
		int32_t GroupIndex = -1;

		// Children occupy a contiguous range in the hierarchy's node array.
		uint32_t FirstChild = 0;
		uint32_t ChildCount = 0;
	};

	struct ClusterHierarchy
	{
		std::vector<Cluster> Clusters;
		std::vector<ClusterGroup> Groups;

		// The first RootCount nodes are the roots of the per-level BVHs.
		std::vector<ClusterBVHNode> Nodes;
		uint32_t RootCount = 0;

		// Local triangle indices address a cluster's slice of references into the shared submesh vertices.
		std::vector<uint32_t> VertexReferences;
		std::vector<uint8_t> LocalTriangles;
	};
}
