#pragma once
#include "Asset/Assets/MeshAsset.h"
#include "Core/Handle.h"
#include "Math/Matrix.h"
#include "Renderer/Scene/GeometryPool.h"
#include "Renderer/Scene/Proxies/MaterialProxy.h"

#include <limits>
#include <span>
namespace cerberus
{
	class AccelerationStructure;
	static constexpr uint32_t InvalidRayTracingInstanceIndex = 0xFFFFFFFFu;

	struct SubmeshSourceProxy
	{
		uint32_t BaseVertex;
		uint32_t BaseIndex, IndexCount;
		// MeshletOffset is relative to the owning mesh allocation, like BaseVertex and BaseIndex.
		uint32_t MeshletOffset = 0, MeshletCount = 0;
		uint32_t MaterialIndex;
		glm::mat4 Transform = math::MatFactory::CreateIdentityMat4();
		Handle<AccelerationStructure> BLAS;
		// Conservative local-space sphere derived from the AABB (xyz center, w radius).
		glm::vec4 LocalBoundingSphere = glm::vec4(0.0f, 0.0f, 0.0f, 0.0f);
		SubmeshSourceProxy() = default;
		SubmeshSourceProxy(uint32_t baseVertex, uint32_t baseIndex, uint32_t indexCount)
			: BaseVertex(baseVertex), BaseIndex(baseIndex), IndexCount(indexCount)
		{
		}
	};

	// Geometry is owned by the scene pool; submesh offsets are allocation-relative.
	struct MeshSourceProxy
	{
		GeometryAllocation Allocation;
		GeometryPool* Pool = nullptr; // non-owning; Pool->Free() happens in the destructor
		std::vector<SubmeshSourceProxy> Submeshes;

		MeshSourceProxy(MeshSourceProxy&& other) noexcept
			: Allocation(other.Allocation)
			, Pool(other.Pool)
			, Submeshes(std::move(other.Submeshes))
		{
			other.Pool = nullptr;
			other.Allocation = {};
		}

		MeshSourceProxy(GeometryPool& pool, const GeometryUploadData& geometryData, std::span<const Submesh> submeshes)
			: Pool(&pool)
		{
			CORE_ASSERT(geometryData.MeshletBounds.size() == geometryData.MeshletRanges.size(), "One GPUMeshletBounds per MeshletRange, same order");
			CORE_ASSERT(geometryData.MeshletBounds.size() == geometryData.MeshletLocalRanges.size(), "One GPUMeshletBounds per MeshletLocalRange, same order");

			Allocation = Pool->Allocate(geometryData);
			if (!Allocation.IsValid())
			{
				return;
			}

			Pool->Upload(Allocation, geometryData);

			// Add the submesh info
			const float* vertexFloats = reinterpret_cast<const float*>(geometryData.Vertices.data());
			const uint32_t* indices = geometryData.Indices.data();
			constexpr uint32_t positionStrideFloats = GeometryPool::VertexStrideBytes / sizeof(float);

			Submeshes.reserve(submeshes.size());
			for (const auto& submesh : submeshes)
			{
				SubmeshSourceProxy& submeshProxy = Submeshes.emplace_back();
				submeshProxy.IndexCount = submesh.IndexCount;
				submeshProxy.BaseIndex = submesh.BaseIndex;
				submeshProxy.BaseVertex = submesh.BaseVertex;
				submeshProxy.MeshletOffset = submesh.MeshletOffset;
				submeshProxy.MeshletCount = submesh.MeshletCount;
				submeshProxy.MaterialIndex = submesh.MaterialIndex;
				submeshProxy.Transform = submesh.Transform;

				// AABB over the vertices this submesh's own indices reference
				// (not its whole BaseVertex.. range, which may be shared/
				// padded) -- see LocalBoundingSphere's comment.
				glm::vec3 boundsMin(std::numeric_limits<float>::max());
				glm::vec3 boundsMax(std::numeric_limits<float>::lowest());
				for (uint32_t i = 0; i < submesh.IndexCount; ++i)
				{
					const uint32_t vertexIndex = submeshProxy.BaseVertex + indices[submeshProxy.BaseIndex + i];
					const float* position = vertexFloats + static_cast<size_t>(vertexIndex) * positionStrideFloats;
					boundsMin = glm::min(boundsMin, glm::vec3(position[0], position[1], position[2]));
					boundsMax = glm::max(boundsMax, glm::vec3(position[0], position[1], position[2]));
				}
				const glm::vec3 center = (boundsMin + boundsMax) * 0.5f;
				const float radius = submesh.IndexCount > 0 ? glm::length(boundsMax - center) : 0.0f;
				submeshProxy.LocalBoundingSphere = glm::vec4(center, radius);
			}
		}

		~MeshSourceProxy()
		{
			if (Pool)
			{
				Pool->Free(Allocation);
			}
		}

		uint32_t GlobalVertexOffset(const SubmeshSourceProxy& submesh) const { return Allocation.VertexOffset + submesh.BaseVertex; }
		uint32_t GlobalFirstIndex(const SubmeshSourceProxy& submesh) const { return Allocation.IndexOffset + submesh.BaseIndex; }
		uint32_t GlobalFirstMeshlet(const SubmeshSourceProxy& submesh) const { return Allocation.MeshletOffset + submesh.MeshletOffset; }
		// Shared by every submesh of this asset: MeshletLocalRange's own offsets
		// (set while meshlets are built, across all submeshes of one asset) are
		// already relative to this base, unlike BaseVertex/BaseIndex/MeshletOffset.
		uint32_t GlobalMeshletVertexReferenceOffset() const { return Allocation.MeshletVertexReferenceOffset; }
		uint32_t GlobalMeshletLocalTriangleByteOffset() const { return Allocation.MeshletLocalTriangleByteOffset; }
	};

	// Is basically a submesh instance
	struct MeshInstanceProxy
	{
		Handle<MeshSourceProxy> MeshSource;
		uint32_t SubmeshIndex;
		// Index into RenderScene's MaterialProxy table.
		uint32_t MaterialProxyIndex = InvalidMaterialProxyIndex;
		// Index used by gl_InstanceCustomIndexEXT in the current TLAS.
		uint32_t RayTracingInstanceIndex = InvalidRayTracingInstanceIndex;
		glm::mat4 WorldTransform;

		MeshInstanceProxy(const Handle<MeshSourceProxy>& meshSource, uint32_t submeshIndex, uint32_t materialProxyIndex,
			const glm::mat4& transform)
			: MeshSource(meshSource), SubmeshIndex(submeshIndex), MaterialProxyIndex(materialProxyIndex), WorldTransform(transform)
		{}

		MeshInstanceProxy(const Handle<MeshSourceProxy>& meshSource, uint32_t submeshIndex, uint32_t materialProxyIndex)
			: MeshSource(meshSource), SubmeshIndex(submeshIndex), MaterialProxyIndex(materialProxyIndex), WorldTransform(math::MatFactory::CreateIdentityMat4())
		{}
	};
}
