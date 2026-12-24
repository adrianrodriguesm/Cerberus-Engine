#pragma once

#include <cstdint>
#include <glm/glm.hpp>

namespace cerberus
{
	// Keep these limits in sync with Common/MeshletData.glsl. The visibility ID
	// reserves seven bits for the triangle index within a meshlet.
	constexpr uint32_t MaxMeshletVertices = 128;
	constexpr uint32_t MaxMeshletTriangles = 124;

	// Submesh-local bounds mirror Common/MeshletData.glsl. Cone culling uses
	// the bounding sphere center and requires no separate cone apex.
	struct GPUMeshletBounds
	{
		glm::vec4 BoundingSphere = glm::vec4(0.0f); // xyz center, w radius
		glm::vec3 ConeAxis = glm::vec3(0.0f);
		float ConeCutoff = 0.0f;
	};
	static_assert(sizeof(GPUMeshletBounds) == 32, "GPUMeshlet must match Common/MeshletData.glsl's std430 layout");

	// FirstIndex is relative to the submesh's first index in the reordered index buffer.
	struct ClusterIndexRange
	{
		uint32_t FirstIndex = 0;
		uint32_t TriangleCount = 0;
	};
	static_assert(sizeof(ClusterIndexRange) == 8, "ClusterIndexRange must match Common/MeshletData.glsl's std430 layout");

	// Mesh shaders read TriangleCount from the parallel ClusterIndexRange entry.
	struct ClusterLocalGeometryRange
	{
		uint32_t VertexReferenceOffset = 0;
		uint32_t VertexCount = 0;
		uint32_t LocalTriangleByteOffset = 0;
	};
	static_assert(sizeof(ClusterLocalGeometryRange) == 12, "ClusterLocalGeometryRange must match Common/MeshletData.glsl's std430 layout");
}
