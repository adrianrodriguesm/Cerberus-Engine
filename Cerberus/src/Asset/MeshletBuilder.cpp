#include "pch.h"
#include "MeshletBuilder.h"

#include <meshoptimizer.h>

namespace cerberus
{
	namespace
	{
		constexpr size_t MaxMeshletVertices = 64;
		constexpr size_t MaxMeshletTriangles = 124;
		constexpr float ConeWeight = 0.25f;
	}

	SubmeshMeshletStats BuildMeshletsForSubmesh(
		std::span<const MeshSource::Vertex> submeshVertices,
		std::span<MeshSource::Index> submeshIndices)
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
		std::vector<unsigned int> reorderedIndices;
		reorderedIndices.reserve(indexCount);
		uint64_t totalTriangles = 0;
		uint64_t totalVertices = 0;
		for (const meshopt_Meshlet& meshlet : meshlets)
		{
			meshopt_optimizeMeshlet(
				&meshletVertices[meshlet.vertex_offset],
				&meshletTriangles[meshlet.triangle_offset],
				meshlet.triangle_count, meshlet.vertex_count);

			for (uint32_t t = 0; t < meshlet.triangle_count; ++t)
			{
				const unsigned char* triangle = &meshletTriangles[meshlet.triangle_offset + size_t(t) * 3];
				reorderedIndices.push_back(meshletVertices[meshlet.vertex_offset + triangle[0]]);
				reorderedIndices.push_back(meshletVertices[meshlet.vertex_offset + triangle[1]]);
				reorderedIndices.push_back(meshletVertices[meshlet.vertex_offset + triangle[2]]);
			}

			totalTriangles += meshlet.triangle_count;
			totalVertices += meshlet.vertex_count;
		}

		CORE_ASSERT(reorderedIndices.size() == indexCount, "Meshlet reorder dropped or duplicated triangles");
		std::memcpy(submeshIndices.data(), reorderedIndices.data(), indexCount * sizeof(unsigned int));

		stats.MeshletCount = static_cast<uint32_t>(meshlets.size());
		stats.AvgTriangles = meshlets.empty() ? 0.0f : static_cast<float>(totalTriangles) / static_cast<float>(meshlets.size());
		stats.AvgVertices = meshlets.empty() ? 0.0f : static_cast<float>(totalVertices) / static_cast<float>(meshlets.size());
		return stats;
	}
}
