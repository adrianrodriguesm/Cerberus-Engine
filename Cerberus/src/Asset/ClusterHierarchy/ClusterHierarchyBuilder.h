#pragma once

#include "Asset/Assets/MeshAsset.h"
#include "Asset/ClusterHierarchy/ClusterHierarchy.h"
#include "Asset/MeshletData.h"

#include <cstdint>
#include <span>

namespace cerberus
{
	struct ClusterHierarchyBuildSettings
	{
		uint32_t MaxVerticesPerCluster = MaxMeshletVertices;
		uint32_t MaxTrianglesPerCluster = MaxMeshletTriangles;
		uint32_t TargetClustersPerGroup = 16;

		float SimplificationRatio = 0.5f;      // Target fraction of input triangles to retain.
		float SimplificationThreshold = 0.85f; // Above this fraction the group stays at its current detail.

		bool PermissiveSimplification = true;
		bool PermissiveFallback = false;
		// Retry from the group's original triangles if edge collapses miss the target.
		bool SloppyFallback = true;

		bool SpatialClustering = false;
		float ClusterFillWeight = 0.5f;

		float SimplificationErrorEdgeLimit = 0.0f;
	};

	// Invalid settings return zero and must never be used for cache lookup.
	[[nodiscard]] uint64_t ComputeClusterBuildSettingsHash(const ClusterHierarchyBuildSettings& settings);

	// Validate an existing DAG and BVH against the nonempty submesh before level-zero extraction.
	[[nodiscard]] bool ValidateClusterHierarchy(const ClusterHierarchy& hierarchy, std::span<const MeshVertex> submeshVertices,
												std::span<const MeshTriangleIndices> submeshTriangles,
												const ClusterHierarchyBuildSettings& settings);

	// Indices are local to the supplied submesh. An empty hierarchy signals a build or validation failure.
	[[nodiscard]] ClusterHierarchy BuildClusterHierarchy(std::span<const MeshVertex> submeshVertices,
														std::span<const MeshTriangleIndices> submeshTriangles,
														const ClusterHierarchyBuildSettings& settings);
}
