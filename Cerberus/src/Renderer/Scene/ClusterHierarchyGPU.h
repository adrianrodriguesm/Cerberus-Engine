#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <glm/glm.hpp>

namespace cerberus
{
	// Mirrored in Common/ClusterHierarchy.glsl. Links, groups and nodes use prototype-relative indices.
	// RefinedGroupIndex is -1 for original geometry.
	struct GPUClusterLink
	{
		uint32_t GroupIndex = 0;
		int32_t RefinedGroupIndex = -1;
	};
	static_assert(std::is_standard_layout_v<GPUClusterLink> && std::is_trivially_copyable_v<GPUClusterLink>);
	static_assert(sizeof(GPUClusterLink) == 8);
	static_assert(alignof(GPUClusterLink) == 4);
	static_assert(offsetof(GPUClusterLink, GroupIndex) == 0);
	static_assert(offsetof(GPUClusterLink, RefinedGroupIndex) == 4);

	// The simplified sphere and error are in submesh space. Terminal groups retain FLT_MAX.
	struct alignas(16) GPUClusterGroup
	{
		glm::vec4 BoundingSphere = glm::vec4(0.0f);
		float GeometricError = 0.0f;
		uint32_t FirstCluster = 0;
		uint32_t ClusterCount = 0;
		uint32_t Level = 0;
	};
	static_assert(std::is_standard_layout_v<GPUClusterGroup> && std::is_trivially_copyable_v<GPUClusterGroup>);
	static_assert(sizeof(GPUClusterGroup) == 32);
	static_assert(alignof(GPUClusterGroup) == 16);
	static_assert(offsetof(GPUClusterGroup, BoundingSphere) == 0);
	static_assert(offsetof(GPUClusterGroup, GeometricError) == 16);
	static_assert(offsetof(GPUClusterGroup, FirstCluster) == 20);
	static_assert(offsetof(GPUClusterGroup, ClusterCount) == 24);
	static_assert(offsetof(GPUClusterGroup, Level) == 28);

	// Internal nodes use GroupIndex = -1. Leaves reference one group and have no children.
	struct alignas(16) GPUClusterBVHNode
	{
		glm::vec4 BoundingSphere = glm::vec4(0.0f);
		float GeometricError = 0.0f;
		int32_t GroupIndex = -1;
		uint32_t FirstChild = 0;
		uint32_t ChildCount = 0;
	};
	static_assert(std::is_standard_layout_v<GPUClusterBVHNode> && std::is_trivially_copyable_v<GPUClusterBVHNode>);
	static_assert(sizeof(GPUClusterBVHNode) == 32);
	static_assert(alignof(GPUClusterBVHNode) == 16);
	static_assert(offsetof(GPUClusterBVHNode, BoundingSphere) == 0);
	static_assert(offsetof(GPUClusterBVHNode, GeometricError) == 16);
	static_assert(offsetof(GPUClusterBVHNode, GroupIndex) == 20);
	static_assert(offsetof(GPUClusterBVHNode, FirstChild) == 24);
	static_assert(offsetof(GPUClusterBVHNode, ChildCount) == 28);

	// Offsets are pool-wide element indices. The first RootCount nodes are roots in LOD order.
	struct alignas(16) GPUClusterHierarchy
	{
		uint32_t ClusterOffset = 0;
		uint32_t ClusterCount = 0;
		uint32_t GroupOffset = 0;
		uint32_t GroupCount = 0;
		uint32_t NodeOffset = 0;
		uint32_t NodeCount = 0;
		uint32_t RootCount = 0;
		uint32_t LevelZeroClusterCount = 0;
	};
	static_assert(std::is_standard_layout_v<GPUClusterHierarchy> && std::is_trivially_copyable_v<GPUClusterHierarchy>);
	static_assert(sizeof(GPUClusterHierarchy) == 32);
	static_assert(alignof(GPUClusterHierarchy) == 16);
	static_assert(offsetof(GPUClusterHierarchy, ClusterOffset) == 0);
	static_assert(offsetof(GPUClusterHierarchy, ClusterCount) == 4);
	static_assert(offsetof(GPUClusterHierarchy, GroupOffset) == 8);
	static_assert(offsetof(GPUClusterHierarchy, GroupCount) == 12);
	static_assert(offsetof(GPUClusterHierarchy, NodeOffset) == 16);
	static_assert(offsetof(GPUClusterHierarchy, NodeCount) == 20);
	static_assert(offsetof(GPUClusterHierarchy, RootCount) == 24);
	static_assert(offsetof(GPUClusterHierarchy, LevelZeroClusterCount) == 28);
}
