#include "pch.h"
#include "Asset/ClusterHierarchy/ClusterLodValidation.h"

#include <meshoptimizer/demo/clusterlod.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <sstream>
#include <vector>

namespace cerberus
{
	namespace
	{
		constexpr uint64_t HashSeed = 14695981039346656037ull;
		constexpr uint64_t HashPrime = 1099511628211ull;

		void HashByte(uint64_t& hash, uint8_t value)
		{
			hash = (hash ^ value) * HashPrime;
		}

		void HashUint32(uint64_t& hash, uint32_t value)
		{
			for (uint32_t shift = 0; shift < 32; shift += 8)
			{
				HashByte(hash, static_cast<uint8_t>(value >> shift));
			}
		}

		void HashUint64(uint64_t& hash, uint64_t value)
		{
			HashUint32(hash, static_cast<uint32_t>(value));
			HashUint32(hash, static_cast<uint32_t>(value >> 32));
		}

		void HashFloat(uint64_t& hash, float value)
		{
			HashUint32(hash, std::bit_cast<uint32_t>(value));
		}

		void HashSphere(uint64_t& hash, const glm::vec4& sphere)
		{
			HashFloat(hash, sphere.x);
			HashFloat(hash, sphere.y);
			HashFloat(hash, sphere.z);
			HashFloat(hash, sphere.w);
		}

		double ComputeClusterSurfaceArea(const ClusterHierarchy& hierarchy, const Cluster& cluster,
										 std::span<const MeshVertex> submeshVertices)
		{
			const MeshletLocalRange& range = cluster.LocalRange;

			const uint32_t* vertexReferences = hierarchy.VertexReferences.data() + range.VertexReferenceOffset;
			const uint8_t* localTriangles = hierarchy.LocalTriangles.data() + range.LocalTriangleOffset;

			double surfaceArea = 0.0;

			for (size_t triangle = 0; triangle < cluster.TriangleCount; ++triangle)
			{
				const size_t offset = triangle * 3;

				const uint32_t index0 = vertexReferences[localTriangles[offset + 0]];
				const uint32_t index1 = vertexReferences[localTriangles[offset + 1]];
				const uint32_t index2 = vertexReferences[localTriangles[offset + 2]];

				const glm::dvec3 p0(submeshVertices[index0].Position);
				const glm::dvec3 p1(submeshVertices[index1].Position);
				const glm::dvec3 p2(submeshVertices[index2].Position);

				surfaceArea += 0.5 * glm::length(glm::cross(p1 - p0, p2 - p0));
			}

			return surfaceArea;
		}

		uint64_t ComputeBvhNodeCount(const ClusterHierarchy& hierarchy, size_t levelCount)
		{
			constexpr size_t NodeWidth = 8;

			std::vector<clodGroup> groups;
			groups.reserve(hierarchy.Groups.size());

			for (const ClusterGroup& group : hierarchy.Groups)
			{
				if (group.Level >= levelCount)
				{
					continue;
				}

				const ClusterLODBounds& bounds = group.SimplifiedBounds;

				clodGroup output{};
				output.depth = static_cast<int>(group.Level);

				output.simplified.center[0] = bounds.BoundingSphere.x;
				output.simplified.center[1] = bounds.BoundingSphere.y;
				output.simplified.center[2] = bounds.BoundingSphere.z;

				output.simplified.radius = bounds.BoundingSphere.w;
				output.simplified.error = bounds.GeometricError;

				groups.push_back(output);
			}

			if (groups.empty())
			{
				return 0;
			}

			// Only the number of nodes actually emitted contributes to the payload estimate.
			const size_t nodeCapacity = clodBuildHierarchyBound(groups.size(), NodeWidth, levelCount);
			std::vector<clodNode> nodes(nodeCapacity);

			return clodBuildHierarchy(nodes.data(), groups.data(), groups.size(), NodeWidth, levelCount);
		}

		void AppendLevelStatistics(std::ostringstream& report, const ClusterHierarchyStatistics& statistics)
		{
			report << "\nLevel statistics (effective counts include inherited terminal groups)\n"
				   << "Level | Groups | Terminal | Clusters | Effective clusters | Triangles | Effective tris"
				   << " | Reduction | Area retained | Avg V | Avg T | V fill | T fill\n";

			for (size_t i = 0; i < statistics.Levels.size(); ++i)
			{
				const ClusterLevelStatistics& level = statistics.Levels[i];
				report << i << " | " << level.GroupCount << " | " << level.TerminalGroupCount
					   << " | " << level.ClusterCount << " | " << level.EffectiveClusterCount
					   << " | " << level.TriangleCount << " | " << level.EffectiveTriangleCount;

				if (i == 0)
				{
					report << " | N/A";
				}
				else
				{
					report << " | " << level.TriangleReduction * 100.0 << '%';
				}

				if (statistics.Levels.front().SurfaceArea > 0.0)
				{
					report << " | " << level.SurfaceAreaRetention * 100.0 << '%';
				}
				else
				{
					report << " | N/A";
				}

				report << " | " << level.AverageVerticesPerCluster << " | " << level.AverageTrianglesPerCluster
					   << " | " << level.VertexUtilization * 100.0 << "% | " << level.TriangleUtilization * 100.0 << "%\n";
			}
		}

		void AppendHierarchyMemoryReport(std::ostringstream& report, const ClusterHierarchyStatistics& statistics)
		{
			const ClusterHierarchyMemory& base = statistics.LevelZeroMemory;
			const ClusterHierarchyMemory& total = statistics.TotalMemory;

			report << "\nEstimated payload (packed vertices, CPU hierarchy layouts)\n"
				   << "Category                | Level 0 (KiB) | All levels (KiB) | Ratio\n";

			const auto appendRow = [&](const char* name, uint64_t baseBytes, uint64_t totalBytes)
			{
				report << std::left << std::setw(23) << name << std::right
					   << " | " << std::setw(13) << double(baseBytes) / 1024.0
					   << " | " << std::setw(16) << double(totalBytes) / 1024.0;
				if (baseBytes > 0)
				{
					report << " | " << double(totalBytes) / double(baseBytes) << "x\n";
				}
				else
				{
					report << " | N/A\n";
				}
			};

			appendRow("Vertices", base.VertexBytes, total.VertexBytes);
			appendRow("Indices", base.IndexBytes, total.IndexBytes);
			appendRow("Vertex references", base.VertexReferenceBytes, total.VertexReferenceBytes);
			appendRow("Local triangles", base.LocalTriangleBytes, total.LocalTriangleBytes);
			appendRow("Cluster metadata", base.ClusterMetadataBytes, total.ClusterMetadataBytes);
			appendRow("DAG groups", base.GroupBytes, total.GroupBytes);
			appendRow("BVH nodes", base.BVHBytes, total.BVHBytes);
			appendRow("Cluster data subtotal", base.GetClusterDataBytes(), total.GetClusterDataBytes());
			appendRow("Total geometry", base.GetTotalBytes(), total.GetTotalBytes());
		}

		void AppendPrototypeVariantReport(std::ostringstream& report, std::span<const MeshVertex> vertices,
										  std::span<const MeshTriangleIndices> triangles, const ClusterHierarchyBuildSettings& settings)
		{
			using Clock = std::chrono::steady_clock;
			using Milliseconds = std::chrono::duration<double, std::milli>;

			report << "\nCluster limits: " << settings.MaxVerticesPerCluster << " vertices / "
				   << settings.MaxTrianglesPerCluster << " triangles\n"
				   << "Permissive: " << (settings.PermissiveSimplification ? "on" : "off")
				   << " | Permissive fallback: " << (settings.PermissiveFallback ? "on" : "off")
				   << " | Sloppy fallback: " << (settings.SloppyFallback ? "on" : "off") << '\n';

			const auto buildStart = Clock::now();
			const ClusterHierarchy hierarchy = BuildClusterHierarchy(vertices, triangles, settings);
			const auto buildEnd = Clock::now();
			if (hierarchy.Groups.empty() || hierarchy.Clusters.empty())
			{
				report << "ERROR: hierarchy construction or validation failed.\n";
				return;
			}

			const uint64_t hash = ComputeClusterHierarchyHash(hierarchy);
			const auto determinismStart = Clock::now();
			const bool deterministic = ValidateClusterHierarchyDeterminism(hierarchy, vertices, triangles, settings);
			const auto statisticsStart = Clock::now();
			const ClusterHierarchyStatistics statistics = ComputeClusterHierarchyStatistics(hierarchy, vertices, triangles, settings);
			const auto statisticsEnd = Clock::now();

			report << "Build including topology and geometry validation: " << Milliseconds(buildEnd - buildStart).count() << " ms\n"
				   << "Determinism check including rebuild: " << Milliseconds(statisticsStart - determinismStart).count() << " ms\n"
				   << "Statistics including BVH construction: " << Milliseconds(statisticsEnd - statisticsStart).count() << " ms\n"
				   << "Hierarchy hash: 0x" << std::hex << std::uppercase << hash << std::dec << std::nouppercase << '\n'
				   << "Topology validation: PASS\nGeometry validation: PASS\n"
				   << "Determinism validation: " << (deterministic ? "PASS" : "FAIL") << '\n'
				   << "Levels: " << statistics.Levels.size() << " | Clusters: " << hierarchy.Clusters.size()
				   << " | Groups: " << hierarchy.Groups.size() << " | BVH8 nodes: " << statistics.BVHNodeCount << '\n';

			AppendLevelStatistics(report, statistics);
			AppendHierarchyMemoryReport(report, statistics);
		}
	}

	std::string BuildClusterLodPrototypeReport(std::span<const MeshVertex> submeshVertices,
											  std::span<const MeshTriangleIndices> submeshTriangles,
											  ClusterLodExperiment experiment)
	{
		std::ostringstream report;
		report << std::fixed << std::setprecision(2)
			   << "\nCluster LOD prototype diagnostics (CPU)\n"
			   << "Source vertices: " << submeshVertices.size() << " | Source triangles: " << submeshTriangles.size() << '\n';

		if (submeshVertices.empty() || submeshTriangles.empty())
		{
			report << "ERROR: empty source geometry.\n";
			return report.str();
		}

		ClusterHierarchyBuildSettings settings{};

		report << "Target ratio: " << settings.SimplificationRatio << " | Stuck threshold: " << settings.SimplificationThreshold
			   << " | Target clusters per group: " << settings.TargetClustersPerGroup << '\n';

		if (experiment == ClusterLodExperiment::ClusterSize)
		{
			report << "\nCluster size comparison\n";
			auto referenceSettings = settings;
			referenceSettings.MaxVerticesPerCluster = 64;
			AppendPrototypeVariantReport(report, submeshVertices, submeshTriangles, referenceSettings);
			AppendPrototypeVariantReport(report, submeshVertices, submeshTriangles, settings);
			return report.str();
		}

		// Adjacent runs differ by exactly one simplification option.
		report << "\nA - Permissive with sloppy fallback";
		AppendPrototypeVariantReport(report, submeshVertices, submeshTriangles, settings);

		settings.SloppyFallback = false;
		report << "\nB - Permissive without fallback";
		AppendPrototypeVariantReport(report, submeshVertices, submeshTriangles, settings);

		settings.PermissiveSimplification = false;
		report << "\nC - Regular without fallback";
		AppendPrototypeVariantReport(report, submeshVertices, submeshTriangles, settings);

		return report.str();
	}

	uint64_t ComputeClusterHierarchyHash(const ClusterHierarchy& hierarchy)
	{
		// Hash each field explicitly to exclude padding and allocation addresses.
		uint64_t hash = HashSeed;

		HashUint64(hash, hierarchy.Clusters.size());
		HashUint64(hash, hierarchy.Groups.size());
		HashUint64(hash, hierarchy.VertexReferences.size());
		HashUint64(hash, hierarchy.LocalTriangles.size());

		for (const Cluster& cluster : hierarchy.Clusters)
		{
			HashUint32(hash, cluster.GroupIndex);
			HashUint32(hash, static_cast<uint32_t>(cluster.RefinedGroupIndex));
			HashUint32(hash, cluster.TriangleCount);

			HashUint32(hash, cluster.LocalRange.VertexReferenceOffset);
			HashUint32(hash, cluster.LocalRange.VertexCount);
			HashUint32(hash, cluster.LocalRange.LocalTriangleOffset);

			HashSphere(hash, cluster.CullingBounds.BoundingSphere);

			HashFloat(hash, cluster.CullingBounds.ConeAxis.x);
			HashFloat(hash, cluster.CullingBounds.ConeAxis.y);
			HashFloat(hash, cluster.CullingBounds.ConeAxis.z);
			HashFloat(hash, cluster.CullingBounds.ConeCutoff);
		}

		for (const ClusterGroup& group : hierarchy.Groups)
		{
			HashUint32(hash, group.FirstCluster);
			HashUint32(hash, group.ClusterCount);
			HashUint32(hash, group.Level);

			HashSphere(hash, group.SimplifiedBounds.BoundingSphere);
			HashFloat(hash, group.SimplifiedBounds.GeometricError);
		}

		for (uint32_t vertexReference : hierarchy.VertexReferences)
		{
			HashUint32(hash, vertexReference);
		}

		for (uint8_t localIndex : hierarchy.LocalTriangles)
		{
			HashByte(hash, localIndex);
		}

		return hash;
	}

	bool ValidateClusterHierarchyDeterminism(const ClusterHierarchy& hierarchy,
											std::span<const MeshVertex> submeshVertices,
											std::span<const MeshTriangleIndices> submeshTriangles,
											const ClusterHierarchyBuildSettings& settings)
	{
		if (hierarchy.Groups.empty() || hierarchy.Clusters.empty())
		{
			NV_CORE_ERROR("Cannot validate an empty cluster hierarchy");
			return false;
		}

		const uint64_t originalHash = ComputeClusterHierarchyHash(hierarchy);

		const ClusterHierarchy rebuiltHierarchy = BuildClusterHierarchy(submeshVertices, submeshTriangles, settings);

		if (rebuiltHierarchy.Groups.empty() || rebuiltHierarchy.Clusters.empty())
		{
			NV_CORE_ERROR("Failed to rebuild cluster hierarchy for determinism validation");
			return false;
		}

		const uint64_t rebuiltHash = ComputeClusterHierarchyHash(rebuiltHierarchy);

		if (originalHash != rebuiltHash)
		{
			NV_CORE_ERROR(
				"Non-deterministic cluster hierarchy: original={0:016X}, rebuilt={1:016X}",
				originalHash, rebuiltHash);

			return false;
		}

		return true;
	}

	ClusterHierarchyStatistics ComputeClusterHierarchyStatistics(const ClusterHierarchy& hierarchy,
																std::span<const MeshVertex> submeshVertices,
																std::span<const MeshTriangleIndices> submeshTriangles,
																const ClusterHierarchyBuildSettings& settings)
	{
		ClusterHierarchyStatistics statistics;

		if (hierarchy.Groups.empty() || hierarchy.Clusters.empty())
		{
			return statistics;
		}

		constexpr float TerminalError = std::numeric_limits<float>::max();

		size_t levelCount = 0;

		for (const ClusterGroup& group : hierarchy.Groups)
		{
			levelCount = std::max(levelCount, size_t(group.Level) + 1);
		}

		statistics.Levels.resize(levelCount);

		for (const ClusterGroup& group : hierarchy.Groups)
		{
			ClusterLevelStatistics& level = statistics.Levels[group.Level];

			const bool terminalGroup = group.SimplifiedBounds.GeometricError == TerminalError;

			++level.GroupCount;

			if (terminalGroup)
			{
				++level.TerminalGroupCount;
			}

			for (size_t i = 0; i < group.ClusterCount; ++i)
			{
				const Cluster& cluster = hierarchy.Clusters[group.FirstCluster + i];

				const double surfaceArea = ComputeClusterSurfaceArea(hierarchy, cluster, submeshVertices);

				++level.ClusterCount;
				level.TriangleCount += cluster.TriangleCount;
				level.VertexReferenceCount += cluster.LocalRange.VertexCount;
				level.SurfaceArea += surfaceArea;

				if (terminalGroup)
				{
					++level.TerminalClusterCount;
					level.TerminalTriangleCount += cluster.TriangleCount;
					level.TerminalSurfaceArea += surfaceArea;
				}
			}
		}

		uint64_t inheritedClusters = 0;
		uint64_t inheritedTriangles = 0;
		double inheritedSurfaceArea = 0.0;

		for (size_t i = 0; i < levelCount; ++i)
		{
			ClusterLevelStatistics& level = statistics.Levels[i];

			level.EffectiveClusterCount = level.ClusterCount + inheritedClusters;
			level.EffectiveTriangleCount = level.TriangleCount + inheritedTriangles;
			level.EffectiveSurfaceArea = level.SurfaceArea + inheritedSurfaceArea;

			if (level.ClusterCount > 0)
			{
				level.AverageTrianglesPerCluster = double(level.TriangleCount) / double(level.ClusterCount);
				level.AverageVerticesPerCluster = double(level.VertexReferenceCount) / double(level.ClusterCount);
				level.TriangleUtilization = level.AverageTrianglesPerCluster / settings.MaxTrianglesPerCluster;
				level.VertexUtilization = level.AverageVerticesPerCluster / settings.MaxVerticesPerCluster;
			}

			if (i > 0)
			{
				const ClusterLevelStatistics& previousLevel = statistics.Levels[i - 1];

				if (previousLevel.EffectiveTriangleCount > 0)
				{
					level.TriangleReduction = 1.0 - double(level.EffectiveTriangleCount) / double(previousLevel.EffectiveTriangleCount);
				}
			}

			const double originalSurfaceArea = statistics.Levels.front().SurfaceArea;

			if (originalSurfaceArea > 0.0)
			{
				level.SurfaceAreaRetention = level.EffectiveSurfaceArea / originalSurfaceArea;
			}

			// Terminal groups remain part of every subsequent complete representation.
			inheritedClusters += level.TerminalClusterCount;
			inheritedTriangles += level.TerminalTriangleCount;
			inheritedSurfaceArea += level.TerminalSurfaceArea;
		}

		const ClusterLevelStatistics& levelZero = statistics.Levels.front();

		// Current packed GPU vertex format. Shared across all hierarchy levels.
		constexpr uint64_t PackedVertexStride = 32;

		ClusterHierarchyMemory& baseMemory = statistics.LevelZeroMemory;

		baseMemory.VertexBytes = uint64_t(submeshVertices.size()) * PackedVertexStride;
		baseMemory.IndexBytes = uint64_t(submeshTriangles.size()) * 3 * sizeof(uint32_t);
		baseMemory.VertexReferenceBytes = levelZero.VertexReferenceCount * sizeof(uint32_t);
		baseMemory.LocalTriangleBytes = levelZero.TriangleCount * 3 * sizeof(uint8_t);
		baseMemory.ClusterMetadataBytes = levelZero.ClusterCount * sizeof(Cluster);
		baseMemory.GroupBytes = levelZero.GroupCount * sizeof(ClusterGroup);

		const uint64_t levelZeroNodeCount = ComputeBvhNodeCount(hierarchy, 1);

		baseMemory.BVHBytes = levelZeroNodeCount * sizeof(clodNode);

		statistics.BVHNodeCount = ComputeBvhNodeCount(hierarchy, levelCount);

		ClusterHierarchyMemory& totalMemory = statistics.TotalMemory;

		totalMemory.VertexBytes = baseMemory.VertexBytes;
		totalMemory.IndexBytes = baseMemory.IndexBytes;
		totalMemory.VertexReferenceBytes = uint64_t(hierarchy.VertexReferences.size()) * sizeof(uint32_t);
		totalMemory.LocalTriangleBytes = uint64_t(hierarchy.LocalTriangles.size()) * sizeof(uint8_t);
		totalMemory.ClusterMetadataBytes = uint64_t(hierarchy.Clusters.size()) * sizeof(Cluster);
		totalMemory.GroupBytes = uint64_t(hierarchy.Groups.size()) * sizeof(ClusterGroup);
		totalMemory.BVHBytes = statistics.BVHNodeCount * sizeof(clodNode);

		return statistics;
	}
}
