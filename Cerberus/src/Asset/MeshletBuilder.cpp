#include "pch.h"
#include "MeshletBuilder.h"

#include "Asset/MeshletData.h"

#include <meshoptimizer.h>

namespace cerberus
{
	namespace
	{
		constexpr float ConeWeight = 0.25f;
	}

	SubmeshMeshletStats BuildMeshletsForSubmesh(
		std::span<const MeshSource::Vertex> submeshVertices,
		std::span<MeshSource::Index> submeshIndices,
		std::vector<GPUMeshletBounds>& outMeshlets,
		std::vector<MeshletRange>& outRanges,
		std::vector<uint32_t>& outVertexReferences,
		std::vector<uint8_t>& outLocalTriangles,
		std::vector<MeshletLocalRange>& outLocalRanges)
	{
		SubmeshMeshletStats stats;
		if (submeshIndices.empty())
		{
			return stats;
		}

		const unsigned int* rawIndices = reinterpret_cast<const unsigned int*>(submeshIndices.data());
		const size_t indexCount = submeshIndices.size() * 3;

		const size_t maxMeshlets = meshopt_buildMeshletsBound(indexCount, MaxMeshletVertices, MaxMeshletTriangles);
		std::vector<meshopt_Meshlet> meshlets(maxMeshlets);
		std::vector<unsigned int> meshletVertices(maxMeshlets * MaxMeshletVertices);
		std::vector<unsigned char> meshletTriangles(maxMeshlets * MaxMeshletTriangles * 3);

		const size_t meshletCount = meshopt_buildMeshlets(
			meshlets.data(), meshletVertices.data(), meshletTriangles.data(),
			rawIndices, indexCount,
			&submeshVertices[0].Position.x, submeshVertices.size(), sizeof(MeshSource::Vertex),
			MaxMeshletVertices, MaxMeshletTriangles, ConeWeight);
		meshlets.resize(meshletCount);

		// Rebuild the submesh's index range in meshlet order: each meshlet's
		// triangles (meshlet-local vertex indices via meshletTriangles) are
		// translated back through meshletVertices into the submesh's own
		// (unchanged) local vertex indexing, then appended contiguously.
		// Bounds/range are recorded in this same pass, in the same order, so
		// outMeshlets[i]/outRanges[i] line up with each other and with where
		// that meshlet's triangles actually end up in submeshIndices.
		std::vector<unsigned int> reorderedIndices;
		reorderedIndices.reserve(indexCount);
		outMeshlets.reserve(outMeshlets.size() + meshlets.size());
		outRanges.reserve(outRanges.size() + meshlets.size());
		outLocalRanges.reserve(outLocalRanges.size() + meshlets.size());
		uint64_t totalTriangles = 0;
		uint64_t totalVertices = 0;
		for (const meshopt_Meshlet& meshlet : meshlets)
		{
			meshopt_optimizeMeshlet(
				&meshletVertices[meshlet.vertex_offset],
				&meshletTriangles[meshlet.triangle_offset],
				meshlet.triangle_count, meshlet.vertex_count);

			const meshopt_Bounds bounds = meshopt_computeMeshletBounds(
				&meshletVertices[meshlet.vertex_offset], &meshletTriangles[meshlet.triangle_offset],
				meshlet.triangle_count, &submeshVertices[0].Position.x, submeshVertices.size(), sizeof(MeshSource::Vertex));

			GPUMeshletBounds& gpuMeshlet = outMeshlets.emplace_back();
			gpuMeshlet.BoundingSphere = glm::vec4(bounds.center[0], bounds.center[1], bounds.center[2], bounds.radius);
			gpuMeshlet.ConeAxis = glm::vec3(bounds.cone_axis[0], bounds.cone_axis[1], bounds.cone_axis[2]);
			gpuMeshlet.ConeCutoff = bounds.cone_cutoff;

			MeshletRange& range = outRanges.emplace_back();
			range.FirstIndex = static_cast<uint32_t>(reorderedIndices.size());
			range.TriangleCount = meshlet.triangle_count;

			MeshletLocalRange& localRange = outLocalRanges.emplace_back();
			localRange.VertexReferenceOffset = static_cast<uint32_t>(outVertexReferences.size());
			localRange.VertexCount = meshlet.vertex_count;
			localRange.LocalTriangleOffset = static_cast<uint32_t>(outLocalTriangles.size());
			outVertexReferences.insert(outVertexReferences.end(),
				&meshletVertices[meshlet.vertex_offset],
				&meshletVertices[meshlet.vertex_offset] + meshlet.vertex_count);
			outLocalTriangles.insert(outLocalTriangles.end(),
				&meshletTriangles[meshlet.triangle_offset],
				&meshletTriangles[meshlet.triangle_offset] + size_t(meshlet.triangle_count) * 3);

			for (uint32_t t = 0; t < meshlet.triangle_count; ++t)
			{
				const unsigned char* triangle = &meshletTriangles[meshlet.triangle_offset + size_t(t) * 3];
				reorderedIndices.push_back(meshletVertices[meshlet.vertex_offset + triangle[0]]);
				reorderedIndices.push_back(meshletVertices[meshlet.vertex_offset + triangle[1]]);
				reorderedIndices.push_back(meshletVertices[meshlet.vertex_offset + triangle[2]]);
			}

#ifdef NV_DEBUG
			// Local triangles, expanded through vertex references, must reproduce reorderedIndices.
			for (uint32_t t = 0; t < meshlet.triangle_count; ++t)
			{
				for (uint32_t corner = 0; corner < 3; ++corner)
				{
					const uint8_t localVertexIndex = outLocalTriangles[localRange.LocalTriangleOffset + size_t(t) * 3 + corner];
					const uint32_t expanded = outVertexReferences[localRange.VertexReferenceOffset + localVertexIndex];
					CORE_ASSERT(expanded == reorderedIndices[range.FirstIndex + size_t(t) * 3 + corner],
						"Meshlet local triangles/vertex references do not reproduce the reordered index buffer");
				}
			}
#endif

			totalTriangles += meshlet.triangle_count;
			totalVertices += meshlet.vertex_count;
		}

		if (reorderedIndices.size() != indexCount)
		{
			NV_CORE_ERROR("Meshlet reorder produced {} indices, expected {}", reorderedIndices.size(), indexCount);
			return {};
		}
		std::memcpy(submeshIndices.data(), reorderedIndices.data(), indexCount * sizeof(unsigned int));

		stats.MeshletCount = static_cast<uint32_t>(meshlets.size());
		stats.AvgTriangles = meshlets.empty() ? 0.0f : static_cast<float>(totalTriangles) / static_cast<float>(meshlets.size());
		stats.AvgVertices = meshlets.empty() ? 0.0f : static_cast<float>(totalVertices) / static_cast<float>(meshlets.size());
		return stats;
	}
}
