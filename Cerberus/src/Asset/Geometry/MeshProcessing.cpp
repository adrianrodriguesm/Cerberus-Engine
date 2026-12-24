#include "pch.h"
#include "MeshProcessing.h"

#include "Asset/ClusterHierarchy/ClusterHierarchy.h"
#include "Asset/ClusterHierarchy/ClusterHierarchyBuilder.h"
#include "Asset/MeshletData.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <span>
#include <utility>

namespace cerberus
{
	namespace
	{
		bool HasValidSubmeshRange(const Submesh& submesh, const ProcessedMeshGeometry& geometry)
		{
			constexpr uint64_t MaxOffset = std::numeric_limits<uint32_t>::max();

			const size_t firstTriangle = submesh.BaseIndex / 3;
			const size_t triangleCount = submesh.IndexCount / 3;
			return submesh.VertexCount > 0 && submesh.IndexCount > 0 &&
				submesh.BaseIndex % 3 == 0 && submesh.IndexCount % 3 == 0 &&
				uint64_t(submesh.BaseIndex) + submesh.IndexCount <= MaxOffset &&
				uint64_t(submesh.BaseVertex) + submesh.VertexCount <= MaxOffset &&
				firstTriangle <= geometry.Indices.size() && triangleCount <= geometry.Indices.size() - firstTriangle &&
				submesh.BaseVertex <= geometry.Vertices.size() && submesh.VertexCount <= geometry.Vertices.size() - submesh.BaseVertex;
		}

		bool ValidateLevelZeroExtraction(const ClusterHierarchy& hierarchy, const Submesh& submesh,
										 const ProcessedMeshGeometry& geometry)
		{
			constexpr uint64_t MaxOffset = std::numeric_limits<uint32_t>::max();
			if (!HasValidSubmeshRange(submesh, geometry))
			{
				NV_CORE_ERROR("Invalid submesh range for level-zero extraction: {}", submesh.MeshName);
				return false;
			}

			if (geometry.MeshletBounds.size() != geometry.ClusterIndexRanges.size() ||
				geometry.MeshletBounds.size() != geometry.ClusterLocalGeometryRanges.size())
			{
				NV_CORE_ERROR("Inconsistent meshlet tables before level-zero extraction: {}", submesh.MeshName);
				return false;
			}

			// Preflight every range before overwriting the submesh's original indices.
			uint64_t meshletCount = geometry.MeshletBounds.size();
			uint64_t referenceCount = geometry.MeshletVertexReferences.size();
			uint64_t indexCount = 0;
			for (size_t groupIndex = 0; groupIndex < hierarchy.Groups.size(); ++groupIndex)
			{
				const ClusterGroup& group = hierarchy.Groups[groupIndex];
				if (group.Level != 0)
				{
					continue;
				}

				if (group.ClusterCount == 0 || group.FirstCluster > hierarchy.Clusters.size() ||
					group.ClusterCount > hierarchy.Clusters.size() - group.FirstCluster)
				{
					NV_CORE_ERROR("Invalid level-zero cluster range in group {}", groupIndex);
					return false;
				}

				meshletCount += group.ClusterCount;
				for (const Cluster& cluster : std::span(hierarchy.Clusters).subspan(group.FirstCluster, group.ClusterCount))
				{
					const ClusterLocalGeometryRange& range = cluster.LocalGeometryRange;
					const size_t localIndexCount = size_t(cluster.TriangleCount) * 3;
					if (cluster.GroupIndex != groupIndex || range.VertexCount == 0 || range.VertexCount > MaxMeshletVertices ||
						cluster.TriangleCount == 0 || cluster.TriangleCount > MaxMeshletTriangles ||
						uint64_t(range.VertexReferenceOffset) + range.VertexCount > hierarchy.VertexReferences.size() ||
						uint64_t(range.LocalTriangleByteOffset) + localIndexCount > hierarchy.LocalTriangles.size())
					{
						NV_CORE_ERROR("Invalid level-zero cluster in group {}", groupIndex);
						return false;
					}

					const auto references = std::span(hierarchy.VertexReferences).subspan(range.VertexReferenceOffset, range.VertexCount);
					const auto localIndices = std::span(hierarchy.LocalTriangles).subspan(range.LocalTriangleByteOffset, localIndexCount);
					if (std::any_of(references.begin(), references.end(), [&](uint32_t vertex) { return vertex >= submesh.VertexCount; }) ||
						std::any_of(localIndices.begin(), localIndices.end(), [&](uint8_t index) { return index >= range.VertexCount; }))
					{
						NV_CORE_ERROR("Invalid level-zero vertex reference in group {}", groupIndex);
						return false;
					}

					referenceCount += range.VertexCount;
					indexCount += localIndexCount;
				}
			}

			if (indexCount != submesh.IndexCount || meshletCount > MaxOffset || referenceCount > MaxOffset ||
				geometry.MeshletLocalTriangles.size() > MaxOffset - submesh.IndexCount)
			{
				NV_CORE_ERROR("Level-zero index mismatch or meshlet offset overflow for {}: expected {}, got {} indices",
							  submesh.MeshName, submesh.IndexCount, indexCount);
				return false;
			}

			return true;
		}

		// The hierarchy must have been built and validated against this submesh's original triangles.
		bool ExtractLevelZeroMeshlets(const ClusterHierarchy& hierarchy, Submesh& submesh, ProcessedMeshGeometry& geometry)
		{
			if (!ValidateLevelZeroExtraction(hierarchy, submesh, geometry))
			{
				return false;
			}

			auto triangles = std::span(geometry.Indices).subspan(submesh.BaseIndex / 3, submesh.IndexCount / 3);
			const size_t firstMeshlet = geometry.MeshletBounds.size();
			size_t writtenTriangles = 0;

			for (const ClusterGroup& group : hierarchy.Groups)
			{
				if (group.Level != 0)
				{
					continue;
				}

				for (const Cluster& cluster : std::span(hierarchy.Clusters).subspan(group.FirstCluster, group.ClusterCount))
				{
					const ClusterLocalGeometryRange& range = cluster.LocalGeometryRange;
					const auto references = std::span(hierarchy.VertexReferences).subspan(range.VertexReferenceOffset, range.VertexCount);
					const size_t localIndexCount = size_t(cluster.TriangleCount) * 3;
					const auto localIndices = std::span(hierarchy.LocalTriangles).subspan(range.LocalTriangleByteOffset, localIndexCount);

					// FirstIndex is submesh-relative. Compact offsets address the entire mesh source.
					geometry.MeshletBounds.push_back(cluster.CullingBounds);
					geometry.ClusterIndexRanges.push_back({ static_cast<uint32_t>(writtenTriangles * 3), cluster.TriangleCount });
					geometry.ClusterLocalGeometryRanges.push_back({
						static_cast<uint32_t>(geometry.MeshletVertexReferences.size()),
						range.VertexCount,
						static_cast<uint32_t>(geometry.MeshletLocalTriangles.size())
					});
					geometry.MeshletVertexReferences.insert(geometry.MeshletVertexReferences.end(), references.begin(), references.end());
					geometry.MeshletLocalTriangles.insert(geometry.MeshletLocalTriangles.end(), localIndices.begin(), localIndices.end());

					for (size_t i = 0; i < localIndices.size(); i += 3)
					{
						triangles[writtenTriangles++] = {
							references[localIndices[i]],
							references[localIndices[i + 1]],
							references[localIndices[i + 2]]
						};
					}
				}
			}

			if (writtenTriangles != triangles.size())
			{
				NV_CORE_ERROR("Level-zero extraction wrote {} triangles, expected {}", writtenTriangles, triangles.size());
				return false;
			}
			submesh.MeshletOffset = static_cast<uint32_t>(firstMeshlet);
			submesh.MeshletCount = static_cast<uint32_t>(geometry.MeshletBounds.size() - firstMeshlet);
			return true;
		}

		enum class HierarchySource
		{
			Build,
			Decoded
		};

		bool PrepareClusterHierarchies(ProcessedMeshGeometry& geometry, const ClusterHierarchyBuildSettings& settings,
									   HierarchySource source)
		{
			if (geometry.IsEmpty())
			{
				NV_CORE_ERROR("Cannot process empty mesh geometry");
				return false;
			}

			if (source == HierarchySource::Build)
			{
				geometry.ClusterHierarchies.resize(geometry.Submeshes.size());
			}
			else if (geometry.ClusterHierarchies.size() != geometry.Submeshes.size())
			{
				NV_CORE_ERROR("Expected one hierarchy per submesh, got {} for {} submeshes",
							  geometry.ClusterHierarchies.size(), geometry.Submeshes.size());
				return false;
			}

			// Extraction rewrites each index range in place. Two submeshes cannot share that storage.
			uint64_t previousIndexEnd = 0;
			for (size_t i = 0; i < geometry.Submeshes.size(); ++i)
			{
				const Submesh& submesh = geometry.Submeshes[i];
				ClusterHierarchy& hierarchy = geometry.ClusterHierarchies[i];
				if (submesh.IndexCount == 0)
				{
					if (!hierarchy.Clusters.empty() || !hierarchy.Groups.empty() || !hierarchy.Nodes.empty() ||
						hierarchy.RootCount != 0 || !hierarchy.VertexReferences.empty() || !hierarchy.LocalTriangles.empty())
					{
						NV_CORE_ERROR("Unexpected hierarchy for empty submesh {} '{}'", i, submesh.MeshName);
						return false;
					}
					continue;
				}

				if (!HasValidSubmeshRange(submesh, geometry) || submesh.BaseIndex < previousIndexEnd)
				{
					NV_CORE_ERROR("Invalid or out-of-order geometry range for submesh {} '{}' ({} vertices, {} indices)",
								  i, submesh.MeshName, submesh.VertexCount, submesh.IndexCount);
					return false;
				}
				previousIndexEnd = uint64_t(submesh.BaseIndex) + submesh.IndexCount;

				const auto vertices = std::span<const MeshVertex>(geometry.Vertices).subspan(submesh.BaseVertex, submesh.VertexCount);
				const auto triangles = std::span<const MeshTriangleIndices>(geometry.Indices).subspan(submesh.BaseIndex / 3, submesh.IndexCount / 3);
				if (source == HierarchySource::Build)
				{
					hierarchy = BuildClusterHierarchy(vertices, triangles, settings);
					if (hierarchy.Clusters.empty())
					{
						NV_CORE_ERROR("Cluster hierarchy build failed for submesh {} '{}' ({} vertices, {} triangles)",
									  i, submesh.MeshName, vertices.size(), triangles.size());
						return false;
					}
				}
				else if (!ValidateClusterHierarchy(hierarchy, vertices, triangles, settings))
				{
					NV_CORE_ERROR("Decoded cluster hierarchy validation failed for submesh {} '{}'", i, submesh.MeshName);
					return false;
				}
			}
			return true;
		}

		bool ExtractLevelZeroGeometry(ProcessedMeshGeometry& geometry)
		{
			if (!geometry.MeshletBounds.empty() || !geometry.ClusterIndexRanges.empty() || !geometry.ClusterLocalGeometryRanges.empty() ||
				!geometry.MeshletVertexReferences.empty() || !geometry.MeshletLocalTriangles.empty())
			{
				NV_CORE_ERROR("Level-zero extraction requires empty meshlet tables");
				return false;
			}

			for (size_t i = 0; i < geometry.Submeshes.size(); ++i)
			{
				Submesh& submesh = geometry.Submeshes[i];
				if (submesh.IndexCount == 0)
				{
					submesh.MeshletOffset = static_cast<uint32_t>(geometry.MeshletBounds.size());
					submesh.MeshletCount = 0;
					continue;
				}

				if (!ExtractLevelZeroMeshlets(geometry.ClusterHierarchies[i], submesh, geometry))
				{
					NV_CORE_ERROR("Level-zero extraction failed for submesh {} '{}' ({} vertices, {} triangles)",
								  i, submesh.MeshName, submesh.VertexCount, submesh.IndexCount / 3);
					return false;
				}
			}

			if (geometry.MeshletBounds.empty())
			{
				NV_CORE_ERROR("Mesh processing produced no meshlets");
				return false;
			}
			return true;
		}
	}

	ProcessedMeshGeometry PrepareGeometryFromHierarchies(ProcessedMeshGeometry&& decoded, const ClusterHierarchyBuildSettings& settings)
	{
		ProcessedMeshGeometry processed = std::move(decoded);
		if (!PrepareClusterHierarchies(processed, settings, HierarchySource::Decoded) || !ExtractLevelZeroGeometry(processed))
		{
			return {};
		}
		return processed;
	}

	ProcessedMeshGeometry BuildProcessedGeometry(ImportedMeshGeometry&& imported, std::vector<Ref<MaterialAsset>>&& resolvedMaterials,
												std::vector<MeshTriangleIndices>* sourceTriangles)
	{
		ProcessedMeshGeometry processed;
		processed.Vertices = std::move(imported.Vertices);
		processed.Indices = std::move(imported.Indices);
		processed.Submeshes = std::move(imported.Submeshes);
		processed.Materials = std::move(resolvedMaterials);

		const auto start = std::chrono::steady_clock::now();
		const ClusterHierarchyBuildSettings settings{};
		if (!PrepareClusterHierarchies(processed, settings, HierarchySource::Build))
		{
			return {};
		}

		std::vector<MeshTriangleIndices> originalTriangles;
		if (sourceTriangles)
		{
			originalTriangles = processed.Indices;
		}
		if (!ExtractLevelZeroGeometry(processed))
		{
			return {};
		}
		if (sourceTriangles)
		{
			*sourceTriangles = std::move(originalTriangles);
		}

		size_t hierarchyCount = 0;
		uint64_t totalClusters = 0;
		uint64_t totalGroups = 0;
		uint64_t totalNodes = 0;
		uint64_t totalTriangles = 0;
		for (size_t i = 0; i < processed.Submeshes.size(); ++i)
		{
			const ClusterHierarchy& hierarchy = processed.ClusterHierarchies[i];
			if (!hierarchy.Clusters.empty())
			{
				++hierarchyCount;
				totalClusters += hierarchy.Clusters.size();
				totalGroups += hierarchy.Groups.size();
				totalNodes += hierarchy.Nodes.size();
				totalTriangles += processed.Submeshes[i].IndexCount / 3;
			}
		}

		const float buildTimeMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
		const size_t levelZeroMeshlets = processed.MeshletBounds.size();
		NV_CORE_INFO("Cluster LOD build ({}v/{}t): {} hierarchies, {} clusters, {} groups, {} BVH8 nodes in {:.2f} ms. "
					 "LOD 0: {} meshlets, {} triangles ({:.1f} avg triangles/meshlet, {:.1f} avg vertices/meshlet)",
					 settings.MaxVerticesPerCluster, settings.MaxTrianglesPerCluster, hierarchyCount, totalClusters,
					 totalGroups, totalNodes, buildTimeMs, levelZeroMeshlets, totalTriangles,
					 double(totalTriangles) / levelZeroMeshlets, double(processed.MeshletVertexReferences.size()) / levelZeroMeshlets);

		return processed;
	}
}
