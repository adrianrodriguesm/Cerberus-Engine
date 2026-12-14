#include "pch.h"
#include "MeshProcessing.h"

#include "Asset/MeshletBuilder.h"

#include <chrono>
#include <cmath>
#include <span>

namespace cerberus
{
	ProcessedMeshGeometry BuildProcessedGeometry(ImportedMeshGeometry&& imported, std::vector<Ref<MaterialAsset>>&& resolvedMaterials)
	{
		ProcessedMeshGeometry processed;
		processed.Vertices = std::move(imported.Vertices);
		processed.Indices = std::move(imported.Indices);
		processed.Submeshes = std::move(imported.Submeshes);
		processed.Materials = std::move(resolvedMaterials);

		const auto start = std::chrono::steady_clock::now();

		uint32_t totalMeshlets = 0;
		uint64_t totalTriangles = 0;
		uint64_t totalVertices = 0;
		for (Submesh& submesh : processed.Submeshes)
		{
			// MeshSource indices are local to each submesh's own vertex range
			// (see Submesh::BaseVertex's comment), so no extra offsetting is
			// needed beyond slicing both spans to this submesh's own range --
			// BuildMeshletsForSubmesh's header explains why.
			const std::span<const MeshSource::Vertex> submeshVertices(processed.Vertices.data() + submesh.BaseVertex, submesh.VertexCount);
			const std::span<MeshSource::Index> submeshIndices(processed.Indices.data() + submesh.BaseIndex / 3, submesh.IndexCount / 3);

			submesh.MeshletOffset = static_cast<uint32_t>(processed.MeshletBounds.size());
			const SubmeshMeshletStats stats = BuildMeshletsForSubmesh(submeshVertices, submeshIndices, processed.MeshletBounds, processed.MeshletRanges,
				processed.MeshletVertexReferences, processed.MeshletLocalTriangles, processed.MeshletLocalRanges);
			submesh.MeshletCount = stats.MeshletCount;

			totalMeshlets += stats.MeshletCount;
			totalTriangles += uint64_t(std::llround(double(stats.MeshletCount) * stats.AvgTriangles));
			totalVertices += uint64_t(std::llround(double(stats.MeshletCount) * stats.AvgVertices));
		}

		const float buildTimeMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
		const float avgTriangles = totalMeshlets == 0 ? 0.0f : float(totalTriangles) / float(totalMeshlets);
		const float avgVertices = totalMeshlets == 0 ? 0.0f : float(totalVertices) / float(totalMeshlets);
		NV_CORE_INFO("{0} meshlets built in {1:.2f} ms ({2:.1f} avg triangles/meshlet, {3:.1f} avg vertices/meshlet)",
			totalMeshlets, buildTimeMs, avgTriangles, avgVertices);

		return processed;
	}
}
