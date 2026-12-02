#pragma once

#include "Core/Handle.h"

#include <cstdint>
#include <span>

namespace cerberus
{
	class BindGroup;
	struct GPUBuffer;
	class GraphicsCommandList;
	class GraphicsPipeline;

	struct ForwardPassResources
	{
		Handle<GraphicsPipeline> Pipeline;
		Handle<BindGroup> BindGroup;
	};

	struct ForwardPassParameters
	{
		std::span<const uint32_t> DrawStream;
		uint32_t DrawCount = 0;
		// GeometryPool vertex buffer address, for vertex pulling -- see
		// docs/tasks/done/T3-geometry-pool.md.
		uint64_t VertexBufferAddress = 0;
		// GPUInstanceData buffer address, read via Instances[gl_InstanceIndex]
		// -- see docs/tasks/done/T4-instances-indirect.md.
		uint64_t InstanceBufferAddress = 0;
		Handle<GPUBuffer> IndexBuffer;

		bool UseIndirect = false;
		Handle<GPUBuffer> IndirectArgs;
		uint32_t IndirectDrawCount = 0;
		uint64_t IndirectByteOffset = 0;
		uint32_t StreamOffset = 0;

		// T6 GPU-culling Compact mode -- see PreDepthPassParameters' identical
		// fields and GraphicsCommandList::ExecuteDrawIndirectCount.
		bool UseIndirectCount = false;
		Handle<GPUBuffer> IndirectCount;
		uint64_t IndirectCountByteOffset = 0;

		// Cluster-instanced draw (design point C) -- see PreDepthPassParameters'
		// identical fields and GraphicsCommandList::ExecuteClusterDraw.
		bool UseClusterDraw = false;
		Handle<GPUBuffer> ClusterDrawArgs;
		uint64_t ClusterDrawByteOffset = 0;
		uint64_t IndexBufferAddress = 0;
		uint64_t VisibleMeshletBufferAddress = 0;
		uint64_t MeshletRangeBufferAddress = 0;
	};

	void RenderForwardPass(
		GraphicsCommandList& commandList,
		const ForwardPassResources& resources,
		const ForwardPassParameters& parameters);
}
