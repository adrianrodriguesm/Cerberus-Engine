#pragma once
#include "Asset/MeshletData.h" // GPUMeshletBounds, MeshletRange
#include "Renderer/RHI/Buffers/GPUBuffer.h"
#include "Core/Handle.h"

#include <vector>

namespace cerberus
{
	// Allocation offsets are element indices, not byte offsets.
	struct GeometryAllocation
	{
		uint32_t VertexOffset = 0;
		uint32_t VertexCount = 0;
		uint32_t IndexOffset = 0;
		uint32_t IndexCount = 0;
		// Meshlet offsets also use element indices.
		uint32_t MeshletOffset = 0;
		uint32_t MeshletCount = 0;

		bool IsValid() const { return VertexCount > 0; }
	};

	// Fixed-capacity scene-wide geometry (vertex and index) buffers with first-fit suballocation and coalescing.
	class GeometryPool
	{
	public:
		// MeshSource::Vertex / Geometry.glsl's CERBERUS_VERTEX_STRIDE_FLOATS:
		// position, normal, tangent, binormal, uv -- 14 floats, interleaved.
		static constexpr uint32_t VertexStrideBytes = 14u * sizeof(float);

		static constexpr uint32_t DefaultVertexCapacityBytes = 512u * 1024u * 1024u;
		static constexpr uint32_t DefaultIndexCapacityBytes = 256u * 1024u * 1024u;
		// Capacity is sized in bounds-buffer bytes; the range buffer has the same meshlet count.
		static constexpr uint32_t DefaultMeshletCapacityBytes = 16u * 1024u * 1024u;

		explicit GeometryPool(
			uint32_t vertexCapacityBytes = DefaultVertexCapacityBytes,
			uint32_t indexCapacityBytes = DefaultIndexCapacityBytes,
			uint32_t meshletCapacityBytes = DefaultMeshletCapacityBytes);
		~GeometryPool();

		GeometryPool(const GeometryPool&) = delete;
		GeometryPool& operator=(const GeometryPool&) = delete;

		// Returns an empty allocation on capacity exhaustion; meshlets are optional.
		GeometryAllocation Allocate(uint32_t vertexCount, uint32_t indexCount, uint32_t meshletCount = 0);

		// Upload sizes are in bytes and must match allocation counts.
		// SubmitAndWait completes the staging copy before subsequent GPU work.
		void Upload(
			const GeometryAllocation& allocation,
			const void* vertexData, uint32_t vertexDataSize,
			const void* indexData, uint32_t indexDataSize,
			const void* meshletBoundsData = nullptr, uint32_t meshletBoundsDataSize = 0,
			const void* meshletRangeData = nullptr, uint32_t meshletRangeDataSize = 0);

		// Defer reuse until all in-flight draws and BLAS builds referencing the allocation retire.
		void Free(const GeometryAllocation& allocation);

		Handle<GPUBuffer> GetVertexBuffer() const { return m_VertexBuffer; }
		Handle<GPUBuffer> GetIndexBuffer() const { return m_IndexBuffer; }
		Handle<GPUBuffer> GetMeshletBoundsBuffer() const { return m_MeshletBoundsBuffer; }
		Handle<GPUBuffer> GetMeshletRangeBuffer() const { return m_MeshletRangeBuffer; }
		uint64_t GetVertexBufferAddress() const;
		uint64_t GetIndexBufferAddress() const;
		uint64_t GetMeshletBoundsBufferAddress() const;
		uint64_t GetMeshletRangeBufferAddress() const;

		struct Stats
		{
			uint64_t UsedVertexBytes = 0, CapacityVertexBytes = 0;
			uint64_t UsedIndexBytes = 0, CapacityIndexBytes = 0;
			uint64_t UsedMeshletBytes = 0, CapacityMeshletBytes = 0;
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

		FreeList m_VertexFreeList;
		FreeList m_IndexFreeList;
		// Bounds and ranges share meshlet indices and one free list.
		FreeList m_MeshletFreeList;
		Handle<GPUBuffer> m_VertexBuffer;
		Handle<GPUBuffer> m_IndexBuffer;
		Handle<GPUBuffer> m_MeshletBoundsBuffer;
		Handle<GPUBuffer> m_MeshletRangeBuffer;
	};
}
