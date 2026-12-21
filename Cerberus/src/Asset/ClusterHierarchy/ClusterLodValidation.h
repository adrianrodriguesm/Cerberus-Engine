#pragma once

#include "Asset/ClusterHierarchy/ClusterHierarchyBuilder.h"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace cerberus
{
	struct ClusterLevelStatistics
	{
		uint64_t GroupCount = 0;
		uint64_t ClusterCount = 0;
		uint64_t TriangleCount = 0;
		uint64_t VertexReferenceCount = 0;

		uint64_t TerminalGroupCount = 0;
		uint64_t TerminalClusterCount = 0;
		uint64_t TerminalTriangleCount = 0;

		// Geometric area in submesh space, before texture alpha or occlusion.
		double SurfaceArea = 0.0;
		double TerminalSurfaceArea = 0.0;

		// Complete representation including terminal groups from finer levels.
		uint64_t EffectiveClusterCount = 0;
		uint64_t EffectiveTriangleCount = 0;
		double EffectiveSurfaceArea = 0.0;

		double AverageTrianglesPerCluster = 0.0;
		double AverageVerticesPerCluster = 0.0;

		double TriangleUtilization = 0.0;
		double VertexUtilization = 0.0;

		double TriangleReduction = 0.0;
		double SurfaceAreaRetention = 0.0;
	};

	// Payload estimate using packed vertices and CPU hierarchy layouts. Excludes temporary storage.
	struct ClusterHierarchyMemory
	{
		uint64_t VertexBytes = 0;
		uint64_t IndexBytes = 0;
		uint64_t VertexReferenceBytes = 0;
		uint64_t LocalTriangleBytes = 0;
		uint64_t ClusterMetadataBytes = 0;
		uint64_t GroupBytes = 0;
		uint64_t BVHBytes = 0;

		[[nodiscard]] uint64_t GetClusterDataBytes() const
		{
			return VertexReferenceBytes + LocalTriangleBytes + ClusterMetadataBytes;
		}

		[[nodiscard]] uint64_t GetTotalBytes() const
		{
			return VertexBytes + IndexBytes + GetClusterDataBytes() + GroupBytes + BVHBytes;
		}
	};

	struct ClusterHierarchyStatistics
	{
		std::vector<ClusterLevelStatistics> Levels;

		ClusterHierarchyMemory LevelZeroMemory;
		ClusterHierarchyMemory TotalMemory;

		uint64_t BVHNodeCount = 0;
	};

	// Requires a validated hierarchy and the same submesh and settings used to build it.
	[[nodiscard]] ClusterHierarchyStatistics ComputeClusterHierarchyStatistics(const ClusterHierarchy& hierarchy,
																			  std::span<const MeshVertex> submeshVertices,
																			  std::span<const MeshTriangleIndices> submeshTriangles,
																			  const ClusterHierarchyBuildSettings& settings);

	[[nodiscard]] uint64_t ComputeClusterHierarchyHash(const ClusterHierarchy& hierarchy);

	enum class ClusterLodExperiment
	{
		Simplification,
		ClusterSize
	};

	[[nodiscard]] std::string BuildClusterLodPrototypeReport(std::span<const MeshVertex> submeshVertices,
														   std::span<const MeshTriangleIndices> submeshTriangles,
														   ClusterLodExperiment experiment);

	[[nodiscard]] bool ValidateClusterHierarchyDeterminism(const ClusterHierarchy& hierarchy,
														   std::span<const MeshVertex> submeshVertices,
														   std::span<const MeshTriangleIndices> submeshTriangles,
														   const ClusterHierarchyBuildSettings& settings);
}
