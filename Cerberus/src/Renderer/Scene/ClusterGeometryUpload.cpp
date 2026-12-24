#include "pch.h"
#include "Renderer/Scene/ClusterGeometryUpload.h"

#include "Asset/Assets/MeshAsset.h"
#include "Renderer/Scene/GeometryPool.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <span>
#include <utility>

namespace cerberus
{
	bool MeasureClusterGeometry(const MeshSource& source, ClusterGeometryCounts& counts)
	{
		counts = {};
		constexpr uint64_t maxUint32 = std::numeric_limits<uint32_t>::max();
		const auto& submeshes = source.GetSubmeshes();
		const auto& hierarchies = source.GetClusterHierarchies();
		const size_t meshletCount = source.GetMeshlets().size();
		if (submeshes.empty() || submeshes.size() != hierarchies.size() || meshletCount == 0 ||
			source.GetClusterIndexRanges().size() != meshletCount || source.GetClusterLocalGeometryRanges().size() != meshletCount ||
			source.GetVertices().size() > maxUint32 || source.GetIndices().size() > maxUint32 / 3 || submeshes.size() > maxUint32)
		{
			return false;
		}

		const uint64_t originalIndexCount = source.GetIndices().size() * 3ull;
		counts.Indices = originalIndexCount;
		uint64_t previousIndexEnd = 0;
		uint64_t expectedMeshletOffset = 0;
		for (size_t i = 0; i < submeshes.size(); ++i)
		{
			const Submesh& submesh = submeshes[i];
			const ClusterHierarchy& hierarchy = hierarchies[i];
			if (submesh.MeshletOffset != expectedMeshletOffset)
			{
				return false;
			}
			if (submesh.IndexCount == 0)
			{
				if (submesh.MeshletCount != 0 || !hierarchy.Clusters.empty() || !hierarchy.Groups.empty() ||
					!hierarchy.Nodes.empty() || hierarchy.RootCount != 0 || !hierarchy.VertexReferences.empty() ||
					!hierarchy.LocalTriangles.empty())
				{
					return false;
				}
				continue;
			}

			if (submesh.BaseIndex < previousIndexEnd)
			{
				return false;
			}
			previousIndexEnd = uint64_t(submesh.BaseIndex) + submesh.IndexCount;
			expectedMeshletOffset += submesh.MeshletCount;
			if (submesh.BaseIndex % 3 != 0 || submesh.IndexCount % 3 != 0 || previousIndexEnd > originalIndexCount ||
				uint64_t(submesh.BaseVertex) + submesh.VertexCount > source.GetVertices().size() ||
				submesh.MeshletCount == 0 || expectedMeshletOffset > meshletCount || submesh.MeshletCount > hierarchy.Clusters.size() ||
				hierarchy.RootCount == 0 || hierarchy.RootCount > hierarchy.Nodes.size() ||
				hierarchy.LocalTriangles.size() < submesh.IndexCount)
			{
				return false;
			}

			// One local byte expands to one index. The original index buffer already covers level zero.
			counts.Indices += hierarchy.LocalTriangles.size() - submesh.IndexCount;
			counts.Clusters += hierarchy.Clusters.size();
			counts.VertexReferences += hierarchy.VertexReferences.size();
			counts.LocalTriangleBytes += hierarchy.LocalTriangles.size();
			counts.Groups += hierarchy.Groups.size();
			counts.Nodes += hierarchy.Nodes.size();
			if (counts.Indices > maxUint32 || counts.Clusters > maxUint32 || counts.VertexReferences > maxUint32 ||
				counts.LocalTriangleBytes > maxUint32 || counts.Groups > maxUint32 || counts.Nodes > maxUint32)
			{
				return false;
			}
		}

		// GeometryPool currently stages a source in one buffer with a 32-bit byte size.
		const uint64_t stagingBytes = source.GetVertices().size() * uint64_t(GeometryPool::VertexStrideBytes) +
			counts.Indices * sizeof(uint32_t) + counts.Clusters * GeometryPool::MeshletBytesPerElement +
			counts.VertexReferences * sizeof(uint32_t) + counts.LocalTriangleBytes + counts.Groups * sizeof(GPUClusterGroup) +
			counts.Nodes * sizeof(GPUClusterBVHNode) + submeshes.size() * sizeof(GPUClusterHierarchy);
		if (stagingBytes > maxUint32)
		{
			NV_CORE_ERROR("Cluster upload requires {} staging bytes, exceeding the 32-bit buffer size", stagingBytes);
			return false;
		}
		return expectedMeshletOffset == meshletCount;
	}

	namespace
	{
		bool AppendHierarchy(const ClusterHierarchy& hierarchy, uint32_t levelZeroCount, ClusterGeometryUpload& upload)
		{
			size_t coveredClusters = 0;
			for (const ClusterGroup& group : hierarchy.Groups)
			{
				if (group.FirstCluster != coveredClusters || group.ClusterCount == 0 ||
					group.ClusterCount > hierarchy.Clusters.size() - coveredClusters)
				{
					return false;
				}

				// The flat culler must see exactly the level-zero prefix, without remapping DAG links.
				coveredClusters += group.ClusterCount;
				if ((group.Level == 0 && coveredClusters > levelZeroCount) ||
					(group.Level != 0 && group.FirstCluster < levelZeroCount))
				{
					return false;
				}
				upload.ClusterGroups.push_back({ group.SimplifiedBounds.BoundingSphere, group.SimplifiedBounds.GeometricError,
					group.FirstCluster, group.ClusterCount, group.Level });
			}

			// Mesh processing validated the DAG and BVH. Preserve their order and relative links verbatim.
			for (const ClusterBVHNode& node : hierarchy.Nodes)
			{
				upload.ClusterNodes.push_back({ node.Bounds.BoundingSphere, node.Bounds.GeometricError,
					node.GroupIndex, node.FirstChild, node.ChildCount });
			}
			return coveredClusters == hierarchy.Clusters.size();
		}

		bool MatchesLevelZero(const MeshSource& source, const Submesh& submesh, const ClusterHierarchy& hierarchy)
		{
			const auto& flatRanges = source.GetClusterLocalGeometryRanges();
			const uint32_t flatReferenceBase = flatRanges[submesh.MeshletOffset].VertexReferenceOffset;
			const uint32_t flatTriangleBase = flatRanges[submesh.MeshletOffset].LocalTriangleByteOffset;
			size_t referenceCount = 0;
			size_t indexCount = 0;
			for (size_t i = 0; i < submesh.MeshletCount; ++i)
			{
				const size_t flatIndex = submesh.MeshletOffset + i;
				const Cluster& cluster = hierarchy.Clusters[i];
				const ClusterIndexRange& indices = source.GetClusterIndexRanges()[flatIndex];
				const ClusterLocalGeometryRange& flat = flatRanges[flatIndex];
				if (indices.FirstIndex != indexCount || indices.TriangleCount != cluster.TriangleCount ||
					flat.VertexCount != cluster.LocalGeometryRange.VertexCount ||
					flat.VertexReferenceOffset != flatReferenceBase + referenceCount ||
					flat.LocalTriangleByteOffset != flatTriangleBase + indexCount ||
					std::memcmp(&source.GetMeshlets()[flatIndex], &cluster.CullingBounds, sizeof(GPUMeshletBounds)) != 0)
				{
					return false;
				}
				referenceCount += flat.VertexCount;
				indexCount += size_t(indices.TriangleCount) * 3;
			}

			const auto& flatReferences = source.GetMeshletVertexReferences();
			const auto& flatTriangles = source.GetMeshletLocalTriangles();
			return indexCount == submesh.IndexCount && referenceCount <= hierarchy.VertexReferences.size() &&
				flatReferenceBase + referenceCount <= flatReferences.size() && flatTriangleBase + indexCount <= flatTriangles.size() &&
				std::equal(hierarchy.VertexReferences.begin(), hierarchy.VertexReferences.begin() + referenceCount,
					flatReferences.begin() + flatReferenceBase) &&
				std::equal(hierarchy.LocalTriangles.begin(), hierarchy.LocalTriangles.begin() + indexCount,
					flatTriangles.begin() + flatTriangleBase);
		}

		bool AppendClusters(const Submesh& submesh, const ClusterHierarchy& hierarchy, ClusterGeometryUpload& upload)
		{
			const uint32_t referenceBase = static_cast<uint32_t>(upload.VertexReferences.size());
			const uint32_t triangleByteBase = static_cast<uint32_t>(upload.LocalTriangles.size());
			size_t referenceOffset = 0;
			size_t triangleByteOffset = 0;
			for (size_t i = 0; i < hierarchy.Clusters.size(); ++i)
			{
				const Cluster& cluster = hierarchy.Clusters[i];
				const ClusterLocalGeometryRange& range = cluster.LocalGeometryRange;
				const size_t indexCount = size_t(cluster.TriangleCount) * 3;
				if (cluster.TriangleCount == 0 || cluster.TriangleCount > MaxMeshletTriangles ||
					range.VertexCount == 0 || range.VertexCount > MaxMeshletVertices ||
					range.VertexReferenceOffset != referenceOffset || range.LocalTriangleByteOffset != triangleByteOffset ||
					range.VertexCount > hierarchy.VertexReferences.size() - referenceOffset ||
					indexCount > hierarchy.LocalTriangles.size() - triangleByteOffset)
				{
					return false;
				}

				const bool levelZero = i < submesh.MeshletCount;
				// Local triangles use one byte per corner. Only simplified clusters need new index storage.
				const size_t firstIndex = levelZero ? submesh.BaseIndex + triangleByteOffset : upload.Indices.size();
				const uint32_t relativeFirstIndex = static_cast<uint32_t>(firstIndex - submesh.BaseIndex);
				const auto references = std::span(hierarchy.VertexReferences).subspan(referenceOffset, range.VertexCount);
				const auto localIndices = std::span(hierarchy.LocalTriangles).subspan(triangleByteOffset, indexCount);
				for (size_t corner = 0; corner < indexCount; ++corner)
				{
					const uint8_t localIndex = localIndices[corner];
					if (localIndex >= references.size() || references[localIndex] >= submesh.VertexCount)
					{
						return false;
					}
					const uint32_t vertexIndex = references[localIndex];
					if (!levelZero)
					{
						upload.Indices.push_back(vertexIndex);
					}
					else if (upload.Indices[firstIndex + corner] != vertexIndex)
					{
						return false;
					}
				}

				upload.ClusterBounds.push_back(cluster.CullingBounds);
				upload.ClusterIndexRanges.push_back({ relativeFirstIndex, cluster.TriangleCount });
				upload.ClusterLocalGeometryRanges.push_back({ referenceBase + range.VertexReferenceOffset, range.VertexCount,
					triangleByteBase + range.LocalTriangleByteOffset });
				upload.ClusterLinks.push_back({ cluster.GroupIndex, cluster.RefinedGroupIndex });
				referenceOffset += range.VertexCount;
				triangleByteOffset += indexCount;
			}

			if (referenceOffset != hierarchy.VertexReferences.size() || triangleByteOffset != hierarchy.LocalTriangles.size())
			{
				return false;
			}
			upload.VertexReferences.insert(upload.VertexReferences.end(), hierarchy.VertexReferences.begin(), hierarchy.VertexReferences.end());
			upload.LocalTriangles.insert(upload.LocalTriangles.end(), hierarchy.LocalTriangles.begin(), hierarchy.LocalTriangles.end());
			return true;
		}
	}

	bool PrepareClusterGeometryUpload(const MeshSource& meshSource, ClusterGeometryUpload& output)
	{
		ClusterGeometryCounts counts;
		if (!MeasureClusterGeometry(meshSource, counts))
		{
			NV_CORE_ERROR("Invalid cluster upload ranges or staging size for {} submeshes", meshSource.GetSubmeshes().size());
			return false;
		}

		ClusterGeometryUpload upload;
		upload.Indices.reserve(counts.Indices);
		upload.ClusterBounds.reserve(counts.Clusters);
		upload.ClusterIndexRanges.reserve(counts.Clusters);
		upload.ClusterLocalGeometryRanges.reserve(counts.Clusters);
		upload.VertexReferences.reserve(counts.VertexReferences);
		upload.LocalTriangles.reserve(counts.LocalTriangleBytes);
		upload.ClusterLinks.reserve(counts.Clusters);
		upload.ClusterGroups.reserve(counts.Groups);
		upload.ClusterNodes.reserve(counts.Nodes);
		upload.Hierarchies.reserve(meshSource.GetSubmeshes().size());

		// Preserve every original BaseIndex, including any gaps between submeshes.
		for (const MeshTriangleIndices& triangle : meshSource.GetIndices())
		{
			upload.Indices.push_back(triangle.Index0);
			upload.Indices.push_back(triangle.Index1);
			upload.Indices.push_back(triangle.Index2);
		}

		for (size_t i = 0; i < meshSource.GetSubmeshes().size(); ++i)
		{
			const Submesh& submesh = meshSource.GetSubmeshes()[i];
			const ClusterHierarchy& hierarchy = meshSource.GetClusterHierarchies()[i];
			GPUClusterHierarchy& descriptor = upload.Hierarchies.emplace_back();
			descriptor.ClusterOffset = static_cast<uint32_t>(upload.ClusterBounds.size());
			descriptor.ClusterCount = static_cast<uint32_t>(hierarchy.Clusters.size());
			descriptor.GroupOffset = static_cast<uint32_t>(upload.ClusterGroups.size());
			descriptor.GroupCount = static_cast<uint32_t>(hierarchy.Groups.size());
			descriptor.NodeOffset = static_cast<uint32_t>(upload.ClusterNodes.size());
			descriptor.NodeCount = static_cast<uint32_t>(hierarchy.Nodes.size());
			descriptor.RootCount = hierarchy.RootCount;
			descriptor.LevelZeroClusterCount = submesh.MeshletCount;

			if (submesh.IndexCount == 0)
			{
				continue;
			}
			if (!MatchesLevelZero(meshSource, submesh, hierarchy))
			{
				NV_CORE_ERROR("Cluster upload level-zero table mismatch for submesh {} '{}'", i, submesh.MeshName);
				return false;
			}
			if (!AppendHierarchy(hierarchy, submesh.MeshletCount, upload))
			{
				NV_CORE_ERROR("Invalid cluster group ranges or level-zero prefix for submesh {} '{}'", i, submesh.MeshName);
				return false;
			}
			if (!AppendClusters(submesh, hierarchy, upload))
			{
				NV_CORE_ERROR("Invalid cluster geometry or level-zero indices for submesh {} '{}'", i, submesh.MeshName);
				return false;
			}
		}

		output = std::move(upload);
		return true;
	}
}
