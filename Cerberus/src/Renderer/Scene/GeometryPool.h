#pragma once
#include "Asset/Assets/MeshAsset.h"
#include "Renderer/Scene/ClusterHierarchyGPU.h"
#include "Renderer/RHI/Buffers/GPUBuffer.h"
#include "Core/Handle.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace cerberus
{
	// GPU vertex layout, mirrored by Common/VertexPulling.glsl. Position stays
	// at offset zero for BLAS builds; each packed uint holds an octahedral SNORM16 direction.
	struct alignas(8) GPUMeshVertex
	{
		float Position[3];
		uint32_t NormalOct;
		uint32_t TangentOct;
		uint32_t BinormalOct;
		float TexCoord[2];
	};
	static_assert(sizeof(GPUMeshVertex) == 32);
	static_assert(alignof(GPUMeshVertex) == 8);
	static_assert(offsetof(GPUMeshVertex, Position) == 0);
	static_assert(offsetof(GPUMeshVertex, NormalOct) == 12);
	static_assert(offsetof(GPUMeshVertex, TangentOct) == 16);
	static_assert(offsetof(GPUMeshVertex, BinormalOct) == 20);
	static_assert(offsetof(GPUMeshVertex, TexCoord) == 24);

	// Source vertices remain full precision; the pool packs them during upload.
	struct GeometryUploadData
	{
		std::span<const MeshVertex> Vertices;
		std::span<const uint32_t> Indices;
		std::span<const GPUMeshletBounds> MeshletBounds;
		std::span<const ClusterIndexRange> ClusterIndexRanges;
		std::span<const ClusterLocalGeometryRange> ClusterLocalGeometryRanges;
		// Mesh-shader data: MeshletVertexReferences' values are submesh-local
		// vertex indices, same convention as the indices ClusterIndexRange points
		// into -- a consumer resolves them the same way MeshSourceProxy::
		// GlobalVertexOffset() does (allocation base + submesh BaseVertex).
		std::span<const uint32_t> MeshletVertexReferences;
		std::span<const uint8_t> MeshletLocalTriangles;
		std::span<const GPUClusterLink> ClusterLinks;
		std::span<const GPUClusterGroup> ClusterGroups;
		std::span<const GPUClusterBVHNode> ClusterNodes;
		std::span<const GPUClusterHierarchy> Hierarchies;
	};

	// Allocation offsets/counts are element indices, except where named ByteOffset/ByteCount.
	struct GeometryAllocation
	{
		uint32_t VertexOffset = 0;
		uint32_t VertexCount = 0;
		uint32_t IndexOffset = 0;
		uint32_t IndexCount = 0;
		// Meshlet offsets also use element indices.
		uint32_t MeshletOffset = 0;
		uint32_t MeshletCount = 0;
		// Pool-wide base for this allocation's vertex-reference/local-triangle tables.
		uint32_t MeshletVertexReferenceOffset = 0;
		uint32_t MeshletVertexReferenceCount = 0;
		uint32_t MeshletLocalTriangleByteOffset = 0;
		uint32_t MeshletLocalTriangleByteCount = 0;
		uint32_t ClusterGroupOffset = 0, ClusterGroupCount = 0;
		uint32_t ClusterNodeOffset = 0, ClusterNodeCount = 0;
		uint32_t ClusterHierarchyOffset = 0, ClusterHierarchyCount = 0;

		bool IsValid() const { return VertexCount > 0; }
	};

	struct GeometryPoolSpecification;

	// Fixed-capacity scene-wide geometry (vertex and index) buffers with first-fit suballocation and coalescing.
	class GeometryPool
	{
	public:
		static constexpr uint32_t VertexStrideBytes = sizeof(GPUMeshVertex);

		static constexpr uint32_t DefaultVertexCapacityBytes = 2048u * 1024u * 1024u;
		static constexpr uint32_t DefaultIndexCapacityBytes = 256u * 1024u * 1024u;
		// One slot reserves bounds, both geometry ranges and a DAG link at the same index.
		static constexpr uint32_t MeshletBytesPerElement = sizeof(GPUMeshletBounds) + sizeof(ClusterIndexRange) +
			sizeof(ClusterLocalGeometryRange) + sizeof(GPUClusterLink);
		// Round up to whole MiB to preserve the original 64 MiB pool capacity at 52 bytes per slot.
		static constexpr uint32_t DefaultMeshletCapacityBytes = 74u * 1024u * 1024u;
		// Budgeted independently of DefaultMeshletCapacityBytes: sizing these off its
		// worst case (every meshlet at MaxMeshletVertices/MaxMeshletTriangles) would overallocate VRAM.
		static constexpr uint32_t DefaultMeshletVertexReferenceCapacityBytes = 256u * 1024u * 1024u;
		static constexpr uint32_t DefaultMeshletLocalTriangleCapacityBytes = 128u * 1024u * 1024u;

		explicit GeometryPool(const GeometryPoolSpecification& spec);
		~GeometryPool();

		GeometryPool(const GeometryPool&) = delete;
		GeometryPool& operator=(const GeometryPool&) = delete;

		// Publish only after the staging copy completes. Pre-submit failures return an empty allocation.
		[[nodiscard]] GeometryAllocation AllocateAndUpload(const GeometryUploadData& data);

		// Defer reuse until all in-flight draws and BLAS builds referencing the allocation retire.
		void Free(const GeometryAllocation& allocation);

		Handle<GPUBuffer> GetVertexBuffer() const { return m_VertexBuffer; }
		Handle<GPUBuffer> GetIndexBuffer() const { return m_IndexBuffer; }
		Handle<GPUBuffer> GetMeshletBoundsBuffer() const { return m_MeshletBoundsBuffer; }
		Handle<GPUBuffer> GetClusterIndexRangeBuffer() const { return m_ClusterIndexRangeBuffer; }
		Handle<GPUBuffer> GetMeshletVertexReferencesBuffer() const { return m_MeshletVertexReferencesBuffer; }
		Handle<GPUBuffer> GetMeshletLocalTrianglesBuffer() const { return m_MeshletLocalTrianglesBuffer; }
		Handle<GPUBuffer> GetClusterLocalGeometryRangeBuffer() const { return m_ClusterLocalGeometryRangeBuffer; }
		Handle<GPUBuffer> GetClusterLinkBuffer() const { return m_ClusterLinkBuffer; }
		Handle<GPUBuffer> GetClusterGroupBuffer() const { return m_ClusterGroupBuffer; }
		Handle<GPUBuffer> GetClusterNodeBuffer() const { return m_ClusterNodeBuffer; }
		Handle<GPUBuffer> GetClusterHierarchyBuffer() const { return m_ClusterHierarchyBuffer; }
		uint64_t GetVertexBufferAddress() const;
		uint64_t GetIndexBufferAddress() const;
		uint64_t GetMeshletBoundsBufferAddress() const;
		uint64_t GetClusterIndexRangeBufferAddress() const;
		uint64_t GetMeshletVertexReferencesBufferAddress() const;
		uint64_t GetMeshletLocalTrianglesBufferAddress() const;
		uint64_t GetClusterLocalGeometryRangeBufferAddress() const;

		struct Stats
		{
			uint64_t UsedVertexBytes = 0, CapacityVertexBytes = 0;
			uint64_t UsedIndexBytes = 0, CapacityIndexBytes = 0;
			uint64_t UsedMeshletBytes = 0, CapacityMeshletBytes = 0;
			// Independent budgets: either can run out ahead of the other.
			uint64_t UsedMeshletVertexReferenceBytes = 0, CapacityMeshletVertexReferenceBytes = 0;
			uint64_t UsedMeshletLocalTriangleBytes = 0, CapacityMeshletLocalTriangleBytes = 0;
			uint64_t UsedClusterGroupBytes = 0, CapacityClusterGroupBytes = 0;
			uint64_t UsedClusterNodeBytes = 0, CapacityClusterNodeBytes = 0;
			uint64_t UsedClusterHierarchyBytes = 0, CapacityClusterHierarchyBytes = 0;
		};
		Stats GetStats() const;

	private:
		struct FreeRegion
		{
			uint32_t Offset;
			uint32_t Count;
		};

		// First-fit free list with adjacent-region coalescing.
		struct FreeList
		{
			std::vector<FreeRegion> Regions;
			uint32_t Capacity = 0;
			uint32_t UsedElements = 0;

			void Init(uint32_t capacity);
			bool Allocate(uint32_t count, uint32_t& outOffset);
			void Free(uint32_t offset, uint32_t count);
		};

		GeometryAllocation Allocate(const GeometryUploadData& data);
		bool Upload(const GeometryAllocation& allocation, const GeometryUploadData& data);
		void ReleaseRegions(const GeometryAllocation& allocation);

		FreeList m_VertexFreeList;
		FreeList m_IndexFreeList;
		// Bounds, index ranges, local geometry ranges and links share meshlet indices and one free list.
		FreeList m_MeshletFreeList;
		// Variable-sized per meshlet, so these can't share m_MeshletFreeList's one-slot-per-meshlet indexing.
		FreeList m_MeshletVertexReferenceFreeList;
		FreeList m_MeshletLocalTriangleFreeList;
		FreeList m_ClusterGroupFreeList;
		FreeList m_ClusterNodeFreeList;
		FreeList m_ClusterHierarchyFreeList;
		Handle<GPUBuffer> m_VertexBuffer;
		Handle<GPUBuffer> m_IndexBuffer;
		Handle<GPUBuffer> m_MeshletBoundsBuffer;
		Handle<GPUBuffer> m_ClusterIndexRangeBuffer;
		Handle<GPUBuffer> m_MeshletVertexReferencesBuffer;
		Handle<GPUBuffer> m_MeshletLocalTrianglesBuffer;
		Handle<GPUBuffer> m_ClusterLocalGeometryRangeBuffer;
		Handle<GPUBuffer> m_ClusterLinkBuffer;
		Handle<GPUBuffer> m_ClusterGroupBuffer;
		Handle<GPUBuffer> m_ClusterNodeBuffer;
		Handle<GPUBuffer> m_ClusterHierarchyBuffer;
	};

	struct GeometryPoolSpecification
	{
		uint32_t VertexCapacityBytes = GeometryPool::DefaultVertexCapacityBytes;
		uint32_t IndexCapacityBytes = GeometryPool::DefaultIndexCapacityBytes;
		uint32_t MeshletCapacityBytes = GeometryPool::DefaultMeshletCapacityBytes;
		uint32_t MeshletVertexReferenceCapacityBytes = GeometryPool::DefaultMeshletVertexReferenceCapacityBytes;
		uint32_t MeshletLocalTriangleCapacityBytes = GeometryPool::DefaultMeshletLocalTriangleCapacityBytes;
		uint32_t ClusterGroupCapacityBytes = 1024u * 1024u;
		uint32_t ClusterNodeCapacityBytes = 1024u * 1024u;
		uint32_t ClusterHierarchyCapacityBytes = 1024u * 1024u;

		bool operator==(const GeometryPoolSpecification&) const = default;
		uint64_t TotalBytes() const
		{
			return uint64_t(VertexCapacityBytes) + IndexCapacityBytes + MeshletCapacityBytes + MeshletVertexReferenceCapacityBytes +
				MeshletLocalTriangleCapacityBytes + ClusterGroupCapacityBytes + ClusterNodeCapacityBytes + ClusterHierarchyCapacityBytes;
		}
	};

	// Required payload for a fresh pool, deduplicated by MeshSource handle.
	struct GeometryPoolRequirements
	{
		uint64_t VertexBytes = 0;
		uint64_t IndexBytes = 0;
		uint64_t MeshletBytes = 0;
		uint64_t MeshletVertexReferenceBytes = 0;
		uint64_t MeshletLocalTriangleBytes = 0;
		uint64_t ClusterGroupBytes = 0;
		uint64_t ClusterNodeBytes = 0;
		uint64_t ClusterHierarchyBytes = 0;
		uint64_t InvalidSources = 0;

		uint64_t TotalBytes() const
		{
			return VertexBytes + IndexBytes + MeshletBytes + MeshletVertexReferenceBytes + MeshletLocalTriangleBytes +
				ClusterGroupBytes + ClusterNodeBytes + ClusterHierarchyBytes;
		}

		uint64_t MeshSourceCount = 0;
		uint64_t UnresolvedReferences = 0;
		// Unlike the geometry payload, these totals count every scene occurrence.
		uint64_t SubmeshInstanceCount = 0;
		uint64_t PotentialMeshletSlots = 0;
		uint64_t InitialMeshletWorkItems = 0;
	};
}
