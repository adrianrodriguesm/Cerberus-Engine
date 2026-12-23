#include "pch.h"
#include "Asset/Geometry/GeometryHash.h"

#include "Asset/Assets/MeshAsset.h"

namespace cerberus
{
	uint64_t ComputeGeometryHash(std::span<const MeshVertex> vertices, std::span<const MeshTriangleIndices> triangles,
								 std::span<const Submesh> submeshes)
	{
		using namespace GeometryHash;

		uint64_t hash = HashSeed;
		HashUint64(hash, vertices.size());
		HashUint64(hash, triangles.size());
		HashUint64(hash, submeshes.size());

		// Only the attributes passed to the cluster builder affect the hierarchy.
		for (const MeshVertex& vertex : vertices)
		{
			HashFloat(hash, vertex.Position.x);
			HashFloat(hash, vertex.Position.y);
			HashFloat(hash, vertex.Position.z);
			HashFloat(hash, vertex.Normal.x);
			HashFloat(hash, vertex.Normal.y);
			HashFloat(hash, vertex.Normal.z);
			HashFloat(hash, vertex.Texcoord.x);
			HashFloat(hash, vertex.Texcoord.y);
		}

		for (const MeshTriangleIndices& triangle : triangles)
		{
			HashUint32(hash, triangle.Index0);
			HashUint32(hash, triangle.Index1);
			HashUint32(hash, triangle.Index2);
		}

		for (const Submesh& submesh : submeshes)
		{
			HashUint32(hash, submesh.BaseVertex);
			HashUint32(hash, submesh.VertexCount);
			HashUint32(hash, submesh.BaseIndex);
			HashUint32(hash, submesh.IndexCount);
		}

		return hash;
	}
}
