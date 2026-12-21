#include "pch.h"
#include "Asset/ClusterHierarchy/ClusterHierarchyBuilder.h"

#include <meshoptimizer.h>
#include <meshoptimizer/demo/clusterlod.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <vector>

namespace cerberus
{
	namespace
	{
		// Normals contribute to the error metric. UVs occupy slots 3 and 4 for seam protection only.
		constexpr size_t VertexAttributeCount = 5;
		constexpr std::array<float, 3> NormalAttributeWeights = { 0.5f, 0.5f, 0.5f };
		constexpr uint32_t TexcoordProtectionMask = (1u << 3) | (1u << 4);

		struct ClusterLodInput
		{
			std::vector<unsigned int> Indices;
			std::vector<float> Attributes;
		};

		struct ClusterLodBuildContext
		{
			ClusterHierarchy& Hierarchy;
			std::span<const MeshVertex> Vertices;
			const ClusterHierarchyBuildSettings& Settings;

			size_t ExpandedSphereCount = 0;
			size_t LargestExpansionCluster = 0;
			double LargestRadiusExpansion = 0.0;
			bool Failed = false;
		};

		bool ValidateBuildSettings(const ClusterHierarchyBuildSettings& settings)
		{
			if (settings.MaxVerticesPerCluster < 3 ||
				settings.MaxVerticesPerCluster > 256)
			{
				return false;
			}

			if (settings.MaxTrianglesPerCluster < 4 ||
				settings.MaxTrianglesPerCluster > 128)
			{
				return false;
			}

			if (settings.TargetClustersPerGroup < 2)
			{
				return false;
			}

			if (!(settings.SimplificationRatio > 0.0f &&
				settings.SimplificationRatio < 1.0f))
			{
				return false;
			}

			if (!(settings.SimplificationThreshold >= settings.SimplificationRatio &&
				settings.SimplificationThreshold < 1.0f))
			{
				return false;
			}

			if (!std::isfinite(settings.ClusterFillWeight) ||
				settings.ClusterFillWeight < 0.0f)
			{
				return false;
			}

			if (!std::isfinite(settings.SimplificationErrorEdgeLimit) ||
				settings.SimplificationErrorEdgeLimit < 0.0f)
			{
				return false;
			}

			return true;
		}

		clodConfig CreateClusterLodConfig(const ClusterHierarchyBuildSettings& settings)
		{
			clodConfig config = clodDefaultConfig(
				settings.MaxTrianglesPerCluster);

			config.max_vertices = settings.MaxVerticesPerCluster;
			config.partition_size = settings.TargetClustersPerGroup;

			config.simplify_ratio = settings.SimplificationRatio;
			config.simplify_threshold = settings.SimplificationThreshold;

			config.simplify_permissive = settings.PermissiveSimplification;
			config.simplify_fallback_permissive = settings.PermissiveFallback;
			config.simplify_fallback_sloppy = settings.SloppyFallback;

			config.cluster_spatial = settings.SpatialClustering;
			config.cluster_fill_weight = settings.ClusterFillWeight;

			config.simplify_error_edge_limit = settings.SimplificationErrorEdgeLimit;
			// Border dilation would mutate the positions shared by all levels.
			config.simplify_dilate_borders = false;

			return config;
		}

		bool PrepareClusterLodInput(std::span<const MeshVertex> submeshVertices,
									std::span<const MeshTriangleIndices> submeshTriangles, ClusterLodInput& input)
		{
			if (submeshVertices.empty() || submeshTriangles.empty())
			{
				return false;
			}

			input.Indices.resize(submeshTriangles.size() * 3);
			input.Attributes.resize(submeshVertices.size() * VertexAttributeCount);

			for (size_t i = 0; i < submeshTriangles.size(); ++i)
			{
				const MeshTriangleIndices& triangle = submeshTriangles[i];

				if (triangle.Index0 >= submeshVertices.size() ||
					triangle.Index1 >= submeshVertices.size() ||
					triangle.Index2 >= submeshVertices.size())
				{
					return false;
				}

				const size_t indexOffset = i * 3;

				input.Indices[indexOffset + 0] = triangle.Index0;
				input.Indices[indexOffset + 1] = triangle.Index1;
				input.Indices[indexOffset + 2] = triangle.Index2;
			}

			for (size_t i = 0; i < submeshVertices.size(); ++i)
			{
				const MeshVertex& vertex = submeshVertices[i];
				const size_t attributeOffset = i * VertexAttributeCount;

				input.Attributes[attributeOffset + 0] = vertex.Normal.x;
				input.Attributes[attributeOffset + 1] = vertex.Normal.y;
				input.Attributes[attributeOffset + 2] = vertex.Normal.z;
				input.Attributes[attributeOffset + 3] = vertex.Texcoord.x;
				input.Attributes[attributeOffset + 4] = vertex.Texcoord.y;
			}

			return true;
		}

		clodMesh CreateClusterLodMesh(std::span<const MeshVertex> submeshVertices, const ClusterLodInput& input)
		{
			clodMesh mesh{};

			mesh.indices = input.Indices.data();
			mesh.index_count = input.Indices.size();

			mesh.vertex_count = submeshVertices.size();
			mesh.vertex_positions = &submeshVertices.front().Position.x;
			mesh.vertex_positions_stride = sizeof(MeshVertex);

			mesh.vertex_attributes = input.Attributes.data();
			mesh.vertex_attributes_stride = VertexAttributeCount * sizeof(float);

			mesh.attribute_weights = NormalAttributeWeights.data();
			mesh.attribute_count = NormalAttributeWeights.size();
			mesh.attribute_protect_mask = TexcoordProtectionMask;

			return mesh;
		}

		ClusterLODBounds ConvertClusterLodBounds(const clodBounds& bounds)
		{
			ClusterLODBounds result{};

			result.BoundingSphere = glm::vec4(
				bounds.center[0],
				bounds.center[1],
				bounds.center[2],
				bounds.radius);

			result.GeometricError = bounds.error;

			return result;
		}

		bool ExpandClusterSphere(ClusterLodBuildContext& context, std::span<const uint32_t> vertexReferences,
								 glm::vec4& sphere)
		{
			// A zero radius is meshoptimizer's degenerate case. The validator checks every triangle in it.
			if (sphere.w == 0.0f)
			{
				return true;
			}

			if (!std::isfinite(sphere.w) || sphere.w < 0.0f)
			{
				NV_CORE_ERROR("Invalid source radius {} in cluster {}", sphere.w, context.Hierarchy.Clusters.size() - 1);
				return false;
			}

			// Measure from the stored float center, including any rounding introduced by the sphere fit.
			const glm::dvec3 center(sphere);
			const double radius = sphere.w;
			double maxDistanceSquared = radius * radius;
			for (uint32_t vertexIndex : vertexReferences)
			{
				const glm::dvec3 offset = glm::dvec3(context.Vertices[vertexIndex].Position) - center;
				const double distanceSquared = glm::dot(offset, offset);
				if (!std::isfinite(distanceSquared))
				{
					NV_CORE_ERROR("Non-finite distance to cluster center at submesh vertex {}", vertexIndex);
					return false;
				}
				maxDistanceSquared = std::max(maxDistanceSquared, distanceSquared);
			}

			if (maxDistanceSquared > radius * radius)
			{
				const double requiredRadius = std::sqrt(maxDistanceSquared);
				if (requiredRadius > std::numeric_limits<float>::max())
				{
					NV_CORE_ERROR("Cluster radius {} exceeds float range", requiredRadius);
					return false;
				}

				float expandedRadius = static_cast<float>(requiredRadius);
				if (double(expandedRadius) * expandedRadius < maxDistanceSquared)
				{
					expandedRadius = std::nextafter(expandedRadius, std::numeric_limits<float>::infinity());
				}
				sphere.w = expandedRadius;
				++context.ExpandedSphereCount;
				if (double(expandedRadius) - radius > context.LargestRadiusExpansion)
				{
					context.LargestRadiusExpansion = double(expandedRadius) - radius;
					context.LargestExpansionCluster = context.Hierarchy.Clusters.size() - 1;
				}
			}
			return true;
		}

		bool AppendCluster(ClusterLodBuildContext& context, const clodCluster& sourceCluster, uint32_t groupIndex)
		{
			ClusterHierarchy& hierarchy = context.Hierarchy;
			const ClusterHierarchyBuildSettings& settings = context.Settings;

			if (sourceCluster.index_count == 0 ||
				sourceCluster.index_count % 3 != 0 ||
				sourceCluster.vertex_count == 0)
			{
				return false;
			}

			const size_t triangleCount = sourceCluster.index_count / 3;

			if (sourceCluster.vertex_count > settings.MaxVerticesPerCluster ||
				triangleCount > settings.MaxTrianglesPerCluster)
			{
				return false;
			}

			if (sourceCluster.refined < -1 ||
				(sourceCluster.refined >= 0 &&
					static_cast<uint32_t>(sourceCluster.refined) >= groupIndex))
			{
				return false;
			}

			const size_t vertexOffset = hierarchy.VertexReferences.size();
			const size_t triangleOffset = hierarchy.LocalTriangles.size();

			constexpr size_t MaxOffset = std::numeric_limits<uint32_t>::max();

			if (vertexOffset > MaxOffset - sourceCluster.vertex_count ||
				triangleOffset > MaxOffset - sourceCluster.index_count)
			{
				return false;
			}

			hierarchy.VertexReferences.resize(vertexOffset + sourceCluster.vertex_count);
			hierarchy.LocalTriangles.resize(triangleOffset + sourceCluster.index_count);

			uint32_t* vertexReferences = hierarchy.VertexReferences.data() + vertexOffset;
			uint8_t* localTriangles = hierarchy.LocalTriangles.data() + triangleOffset;

			const size_t vertexCount = clodLocalIndices(vertexReferences, localTriangles, sourceCluster.indices, sourceCluster.index_count);

			if (vertexCount != sourceCluster.vertex_count)
			{
				return false;
			}

			const std::span<const uint32_t> references(vertexReferences, vertexCount);
			for (uint32_t vertexIndex : references)
			{
				if (vertexIndex >= context.Vertices.size())
				{
					NV_CORE_ERROR("Invalid vertex reference {} before computing bounds for group {}", vertexIndex, groupIndex);
					return false;
				}
			}

			const meshopt_Bounds bounds = meshopt_computeMeshletBounds(
				vertexReferences,
				localTriangles,
				triangleCount,
				&context.Vertices.front().Position.x,
				context.Vertices.size(),
				sizeof(MeshVertex));

			Cluster& cluster = hierarchy.Clusters.emplace_back();

			cluster.GroupIndex = groupIndex;
			cluster.RefinedGroupIndex = sourceCluster.refined;
			cluster.TriangleCount = static_cast<uint32_t>(triangleCount);

			cluster.LocalRange.VertexReferenceOffset = static_cast<uint32_t>(vertexOffset);
			cluster.LocalRange.VertexCount = static_cast<uint32_t>(vertexCount);
			cluster.LocalRange.LocalTriangleOffset = static_cast<uint32_t>(triangleOffset);

			cluster.CullingBounds.BoundingSphere = glm::vec4(
				bounds.center[0],
				bounds.center[1],
				bounds.center[2],
				bounds.radius);

			cluster.CullingBounds.ConeAxis = glm::vec3(
				bounds.cone_axis[0],
				bounds.cone_axis[1],
				bounds.cone_axis[2]);

			cluster.CullingBounds.ConeCutoff = bounds.cone_cutoff;

			return ExpandClusterSphere(context, references, cluster.CullingBounds.BoundingSphere);
		}

		int OutputClusterGroup(void* outputContext, clodGroup sourceGroup,
							   const clodCluster* sourceClusters, size_t clusterCount)
		{
			auto& context = *static_cast<ClusterLodBuildContext*>(outputContext);

			// The callback cannot stop clodBuild. Ignore subsequent groups after the first failure.
			if (context.Failed)
			{
				return -1;
			}

			ClusterHierarchy& hierarchy = context.Hierarchy;

			constexpr size_t MaxGroupIndex = std::numeric_limits<int>::max();
			constexpr size_t MaxClusterCount = std::numeric_limits<uint32_t>::max();

			if (sourceGroup.depth < 0 ||
				clusterCount == 0 ||
				hierarchy.Groups.size() > MaxGroupIndex ||
				clusterCount > MaxClusterCount ||
				hierarchy.Clusters.size() > MaxClusterCount - clusterCount)
			{
				context.Failed = true;
				return -1;
			}

			const uint32_t groupIndex = static_cast<uint32_t>(hierarchy.Groups.size());

			ClusterGroup group{};
			group.FirstCluster = static_cast<uint32_t>(hierarchy.Clusters.size());
			group.ClusterCount = static_cast<uint32_t>(clusterCount);
			group.Level = static_cast<uint32_t>(sourceGroup.depth);
			group.SimplifiedBounds = ConvertClusterLodBounds(sourceGroup.simplified);

			for (size_t i = 0; i < clusterCount; ++i)
			{
				if (!AppendCluster(context, sourceClusters[i], groupIndex))
				{
					context.Failed = true;
					return -1;
				}
			}

			hierarchy.Groups.push_back(group);

			// clodBuild writes this ID into the refined field of each cluster produced from this group.
			return static_cast<int>(groupIndex);
		}

		bool ValidateClusterHierarchyTopology(const ClusterHierarchy& hierarchy)
		{
			if (hierarchy.Groups.empty() || hierarchy.Clusters.empty())
			{
				NV_CORE_ERROR("Cluster hierarchy is empty");
				return false;
			}

			constexpr float TerminalError = std::numeric_limits<float>::max();

			std::vector<uint8_t> referencedGroups(hierarchy.Groups.size(), 0);

			size_t expectedFirstCluster = 0;

			for (size_t groupIndex = 0; groupIndex < hierarchy.Groups.size(); ++groupIndex)
			{
				const ClusterGroup& group = hierarchy.Groups[groupIndex];

				if (group.FirstCluster != expectedFirstCluster ||
					group.ClusterCount == 0 ||
					group.ClusterCount > hierarchy.Clusters.size() - expectedFirstCluster)
				{
					NV_CORE_ERROR(
						"Invalid cluster range in group {0}: first={1}, count={2}",
						groupIndex, group.FirstCluster, group.ClusterCount);

					return false;
				}

				const float groupError = group.SimplifiedBounds.GeometricError;

				if (!std::isfinite(groupError) || groupError < 0.0f)
				{
					NV_CORE_ERROR(
						"Invalid geometric error in group {0}: {1}",
						groupIndex, groupError);

					return false;
				}

				for (size_t i = 0; i < group.ClusterCount; ++i)
				{
					const size_t clusterIndex = expectedFirstCluster + i;
					const Cluster& cluster = hierarchy.Clusters[clusterIndex];

					if (cluster.GroupIndex != groupIndex)
					{
						NV_CORE_ERROR(
							"Cluster {0} references group {1}, expected {2}",
							clusterIndex, cluster.GroupIndex, groupIndex);

						return false;
					}

					if (group.Level == 0)
					{
						if (cluster.RefinedGroupIndex != -1)
						{
							NV_CORE_ERROR(
								"Level-zero cluster {0} has a refinement reference",
								clusterIndex);

							return false;
						}

						continue;
					}

					if (cluster.RefinedGroupIndex < 0 ||
						static_cast<size_t>(cluster.RefinedGroupIndex) >= groupIndex)
					{
						NV_CORE_ERROR(
							"Invalid refinement reference {0} in cluster {1}",
							cluster.RefinedGroupIndex, clusterIndex);

						return false;
					}

					referencedGroups[cluster.RefinedGroupIndex] = 1;
					const ClusterGroup& refinedGroup = hierarchy.Groups[cluster.RefinedGroupIndex];

					if (refinedGroup.Level != group.Level - 1)
					{
						NV_CORE_ERROR(
							"Invalid refinement level in cluster {0}: level={1}, refinedLevel={2}",
							clusterIndex, group.Level, refinedGroup.Level);

						return false;
					}

					const float refinedError = refinedGroup.SimplifiedBounds.GeometricError;

					if (refinedError == TerminalError)
					{
						NV_CORE_ERROR(
							"Cluster {0} references terminal group {1}",
							clusterIndex, cluster.RefinedGroupIndex);

						return false;
					}

					if (groupError < refinedError)
					{
						NV_CORE_ERROR(
							"Non-monotonic geometric error in group {0}: error={1}, refinedError={2}",
							groupIndex, groupError, refinedError);

						return false;
					}
				}

				expectedFirstCluster += group.ClusterCount;
			}

			if (expectedFirstCluster != hierarchy.Clusters.size())
			{
				NV_CORE_ERROR(
					"Cluster hierarchy contains unassigned clusters: assigned={0}, total={1}",
					expectedFirstCluster, hierarchy.Clusters.size());

				return false;
			}

			for (size_t groupIndex = 0; groupIndex < hierarchy.Groups.size(); ++groupIndex)
			{
				const ClusterGroup& group = hierarchy.Groups[groupIndex];

				const bool terminalGroup = group.SimplifiedBounds.GeometricError == TerminalError;

				if (!terminalGroup && !referencedGroups[groupIndex])
				{
					NV_CORE_ERROR(
						"Non-terminal group {0} has no simplified representation",
						groupIndex);

					return false;
				}
			}

			return true;
		}

		using OrientedTriangle = std::array<uint32_t, 3>;

		// Meshlet optimization can rotate a triangle's corners while preserving its winding.
		OrientedTriangle CanonicalizeTriangle(uint32_t index0, uint32_t index1, uint32_t index2)
		{
			const OrientedTriangle rotation0 = { index0, index1, index2 };
			const OrientedTriangle rotation1 = { index1, index2, index0 };
			const OrientedTriangle rotation2 = { index2, index0, index1 };

			return std::min({ rotation0, rotation1, rotation2 });
		}

		bool ValidateClusterBoundingSphere(const Cluster& cluster,
										   std::span<const uint32_t> vertexReferences,
										   std::span<const uint8_t> localTriangles,
										   std::span<const MeshVertex> submeshVertices)
		{
			const glm::vec4& sphere = cluster.CullingBounds.BoundingSphere;

			const glm::vec3 center(sphere);
			const float radius = sphere.w;

			if (!std::isfinite(center.x) ||
				!std::isfinite(center.y) ||
				!std::isfinite(center.z) ||
				!std::isfinite(radius) ||
				radius < 0.0f)
			{
				return false;
			}

			if (radius == 0.0f)
			{
				for (size_t i = 0; i < localTriangles.size(); i += 3)
				{
					const glm::vec3& p0 = submeshVertices[vertexReferences[localTriangles[i + 0]]].Position;
					const glm::vec3& p1 = submeshVertices[vertexReferences[localTriangles[i + 1]]].Position;
					const glm::vec3& p2 = submeshVertices[vertexReferences[localTriangles[i + 2]]].Position;

					const glm::vec3 normal = glm::cross(p1 - p0, p2 - p0);

					if (glm::dot(normal, normal) != 0.0f)
					{
						return false;
					}
				}

				return true;
			}

			const double radiusSquared = double(radius) * radius;

			for (uint32_t vertexIndex : vertexReferences)
			{
				const glm::dvec3 position(submeshVertices[vertexIndex].Position);
				const glm::dvec3 offset = position - glm::dvec3(center);

				if (!(glm::dot(offset, offset) <= radiusSquared))
				{
					return false;
				}
			}

			return true;
		}

		bool ValidateClusterHierarchyGeometry(
			const ClusterHierarchy& hierarchy,
			std::span<const MeshVertex> submeshVertices,
			std::span<const MeshTriangleIndices> submeshTriangles,
			const ClusterHierarchyBuildSettings& settings)
		{
			std::vector<OrientedTriangle> reconstructedTriangles;
			reconstructedTriangles.reserve(submeshTriangles.size());

			size_t expectedVertexOffset = 0;
			size_t expectedTriangleOffset = 0;

			for (size_t clusterIndex = 0; clusterIndex < hierarchy.Clusters.size(); ++clusterIndex)
			{
				const Cluster& cluster = hierarchy.Clusters[clusterIndex];
				const MeshletLocalRange& range = cluster.LocalRange;

				if (range.VertexCount == 0 ||
					range.VertexCount > settings.MaxVerticesPerCluster ||
					cluster.TriangleCount == 0 ||
					cluster.TriangleCount > settings.MaxTrianglesPerCluster)
				{
					NV_CORE_ERROR(
						"Invalid cluster size at cluster {0}: vertices={1}, triangles={2}",
						clusterIndex, range.VertexCount, cluster.TriangleCount);

					return false;
				}

				const size_t localIndexCount = size_t(cluster.TriangleCount) * 3;

				if (range.VertexReferenceOffset != expectedVertexOffset ||
					range.LocalTriangleOffset != expectedTriangleOffset ||
					range.VertexCount > hierarchy.VertexReferences.size() - expectedVertexOffset ||
					localIndexCount > hierarchy.LocalTriangles.size() - expectedTriangleOffset)
				{
					NV_CORE_ERROR(
						"Invalid geometry range in cluster {0}",
						clusterIndex);

					return false;
				}

				const auto vertexReferences = std::span(hierarchy.VertexReferences).subspan(expectedVertexOffset, range.VertexCount);

				const auto localTriangles = std::span(hierarchy.LocalTriangles).subspan(expectedTriangleOffset, localIndexCount);

				for (uint32_t vertexIndex : vertexReferences)
				{
					if (vertexIndex >= submeshVertices.size())
					{
						NV_CORE_ERROR(
							"Invalid vertex reference {0} in cluster {1}",
							vertexIndex, clusterIndex);

						return false;
					}
				}

				for (uint8_t localIndex : localTriangles)
				{
					if (localIndex >= range.VertexCount)
					{
						NV_CORE_ERROR(
							"Invalid local vertex index {0} in cluster {1}",
							static_cast<uint32_t>(localIndex), clusterIndex);

						return false;
					}
				}

				if (!ValidateClusterBoundingSphere(cluster, vertexReferences, localTriangles, submeshVertices))
				{
					NV_CORE_ERROR(
						"Invalid bounding sphere in cluster {0}, group {1}, level {2}, radius {3}",
						clusterIndex, cluster.GroupIndex, hierarchy.Groups[cluster.GroupIndex].Level, cluster.CullingBounds.BoundingSphere.w);

					return false;
				}

				if (hierarchy.Groups[cluster.GroupIndex].Level == 0)
				{
					for (size_t i = 0; i < localTriangles.size(); i += 3)
					{
						const uint32_t index0 = vertexReferences[localTriangles[i + 0]];
						const uint32_t index1 = vertexReferences[localTriangles[i + 1]];
						const uint32_t index2 = vertexReferences[localTriangles[i + 2]];

						reconstructedTriangles.push_back(CanonicalizeTriangle(index0, index1, index2));
					}
				}

				expectedVertexOffset += range.VertexCount;
				expectedTriangleOffset += localIndexCount;
			}

			if (expectedVertexOffset != hierarchy.VertexReferences.size() ||
				expectedTriangleOffset != hierarchy.LocalTriangles.size())
			{
				NV_CORE_ERROR("Cluster hierarchy contains unassigned geometry data");
				return false;
			}

			if (reconstructedTriangles.size() != submeshTriangles.size())
			{
				NV_CORE_ERROR(
					"Level-zero triangle count mismatch: expected={0}, actual={1}",
					submeshTriangles.size(), reconstructedTriangles.size());

				return false;
			}

			std::vector<OrientedTriangle> originalTriangles;
			originalTriangles.reserve(submeshTriangles.size());

			for (const MeshTriangleIndices& triangle : submeshTriangles)
			{
				originalTriangles.push_back(CanonicalizeTriangle(triangle.Index0, triangle.Index1, triangle.Index2));
			}

			std::sort(originalTriangles.begin(), originalTriangles.end());
			std::sort(reconstructedTriangles.begin(), reconstructedTriangles.end());

			if (originalTriangles != reconstructedTriangles)
			{
				NV_CORE_ERROR(
					"Level-zero clusters do not reproduce the original submesh triangles");

				return false;
			}

			return true;
		}
	}

	ClusterHierarchy BuildClusterHierarchy(std::span<const MeshVertex> submeshVertices,
										   std::span<const MeshTriangleIndices> submeshTriangles,
										   const ClusterHierarchyBuildSettings& settings)
	{
		if (!ValidateBuildSettings(settings))
		{
			return {};
		}

		ClusterLodInput input;

		if (!PrepareClusterLodInput(submeshVertices, submeshTriangles, input))
		{
			return {};
		}

		const clodConfig config = CreateClusterLodConfig(settings);
		const clodMesh mesh = CreateClusterLodMesh(submeshVertices, input);

		ClusterHierarchy hierarchy;

		ClusterLodBuildContext context{ hierarchy, submeshVertices, settings };

		clodBuild(config, mesh, &context, OutputClusterGroup);

		if (context.Failed)
		{
			NV_CORE_ERROR("Cluster hierarchy generation failed at group {}, cluster count {}",
						  hierarchy.Groups.size(), hierarchy.Clusters.size());
			return {};
		}

		if (context.ExpandedSphereCount > 0)
		{
			NV_CORE_INFO("Cluster LOD {}v/{}t: expanded {} culling spheres, largest radius increase {} at cluster {} (final radius {})",
						 settings.MaxVerticesPerCluster, settings.MaxTrianglesPerCluster, context.ExpandedSphereCount,
						 context.LargestRadiusExpansion, context.LargestExpansionCluster,
						 hierarchy.Clusters[context.LargestExpansionCluster].CullingBounds.BoundingSphere.w);
		}

		if (!ValidateClusterHierarchyTopology(hierarchy))
		{
			return {};
		}

		if (!ValidateClusterHierarchyGeometry(hierarchy, submeshVertices, submeshTriangles, settings))
		{
			return {};
		}

		return hierarchy;
	}
}
