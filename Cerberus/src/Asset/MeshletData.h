#pragma once

#include <glm/glm.hpp>

namespace cerberus
{
	// docs/tasks/T7-meshlets.md Step 2: one meshlet's bounds, in the owning
	// submesh's local space (not world space -- transformed per-instance by
	// whatever reads this later, same as SubmeshSourceProxy::LocalBoundingSphere).
	// Mirrors Common/MeshletData.glsl's GPUMeshletBounds exactly. No ConeApex: Step 3's
	// cone test is meshopt's apex-free formulation (dot(normalize(center-cam),
	// axis) >= cutoff), which doesn't need it -- see the task doc's own note.
	//
	// Split into its own header (not MeshletBuilder.h, which needs
	// MeshSource::Vertex/Index) so both MeshAsset.h (Submesh::MeshletOffset/
	// MeshletCount, MeshSource::GetMeshlets()) and MeshletBuilder.h can include
	// it without a cycle.
	struct GPUMeshletBounds
	{
		glm::vec4 BoundingSphere = glm::vec4(0.0f); // xyz center, w radius
		glm::vec3 ConeAxis = glm::vec3(0.0f);
		float ConeCutoff = 0.0f;
	};
	static_assert(sizeof(GPUMeshletBounds) == 32, "GPUMeshlet must match Common/MeshletData.glsl's std430 layout");

	// A meshlet's triangle range within the submesh's own (already-reordered)
	// index range -- FirstIndex is local to the submesh, same convention as
	// Submesh::BaseIndex. Kept as a separate parallel table instead of packed
	// into GPUMeshlet: that struct is a deliberate, documented 32B (no free
	// slots to pack these two uint32s into without growing it).
	struct MeshletRange
	{
		uint32_t FirstIndex = 0;
		uint32_t TriangleCount = 0;
	};
	static_assert(sizeof(MeshletRange) == 8, "MeshletRange must match Common/MeshletData.glsl's std430 layout");
}
