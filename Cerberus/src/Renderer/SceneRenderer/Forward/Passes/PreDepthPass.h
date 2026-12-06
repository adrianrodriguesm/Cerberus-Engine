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

	struct PreDepthPassResources
	{
		Handle<GraphicsPipeline> Pipeline;
		Handle<BindGroup> BindGroup;
	};

	struct PreDepthPassParameters
	{
		std::span<const uint32_t> DrawStream;
		uint32_t DrawCount = 0;
		// Vertex pulling uses the shared geometry buffer.
		uint64_t VertexBufferAddress = 0;
		// Instance data addressed by the vertex shader.
		uint64_t InstanceBufferAddress = 0;
		// Zero for whole-instance draws.
		uint64_t VisibleMeshletBufferAddress = 0;
		// GeometryPool index buffer -- bound directly for the Indirect path
		// (ExecuteDrawStream binds it from the stream instead, for Direct).
		Handle<GPUBuffer> IndexBuffer;

		// Direct (DrawStream replay) vs Indirect (one DrawIndexedIndirect) --
		// see docs/tasks/done/T4-instances-indirect.md. IndirectArgs/
		// IndirectDrawCount are only read when UseIndirect is true.
		bool UseIndirect = false;
		Handle<GPUBuffer> IndirectArgs;
		uint32_t IndirectDrawCount = 0;
		uint64_t IndirectByteOffset = 0;
		uint32_t StreamOffset = 0;

		// IndirectDrawCount is the maximum; the actual count is read from the GPU buffer.
		bool UseIndirectCount = false;
		Handle<GPUBuffer> IndirectCount;
		uint64_t IndirectCountByteOffset = 0;
	};

	// Depth-only pass writing SceneDepth ahead of Forward, so Forward's shading
	// work benefits from early-Z (LessOrEqual + DepthWrite=false) instead of
	// re-writing depth it already knows.
	void RenderPreDepthPass(
		GraphicsCommandList& commandList,
		const PreDepthPassResources& resources,
		const PreDepthPassParameters& parameters);
}
