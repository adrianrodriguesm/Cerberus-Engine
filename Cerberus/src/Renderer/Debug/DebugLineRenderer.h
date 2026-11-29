#pragma once

#include "Core/Handle.h"

#include <array>
#include <cstdint>
#include <glm/glm.hpp>
#include <vector>

namespace cerberus
{
	class BindGroup;
	struct GPUBuffer;
	class GraphicsCommandList;
	class GraphicsPipeline;

	// Mirrors Debug/DebugLine.vert's buffer_reference struct exactly -- the
	// explicit padding is spelled out rather than relying on std430's
	// implicit vec3->vec4 alignment, same convention as e.g.
	// InstanceCulling.cpp's InstanceCullPushConstants.
	struct DebugLineVertex
	{
		glm::vec3 Position = glm::vec3(0.0f);
		float Padding0 = 0.0f;
		glm::vec4 Color = glm::vec4(1.0f);
	};
	static_assert(sizeof(DebugLineVertex) == 32, "DebugLineVertex must match Debug/DebugLine.vert's std430 layout");

	// Resources/parameters follow the same split as every other raster pass
	// in this engine (CompositePass, PreDepthPass, ...): the owning
	// SceneRenderer holds the pipeline/bind group (created once, alongside
	// its other pipelines), this is just the per-draw call -- unlike
	// InstanceCulling, which owns its compute pipeline internally because a
	// compute dispatch needs no attachment-format/bind-group knowledge at
	// all; a graphics pipeline does, which is renderer-specific.
	struct DebugLinePassResources
	{
		Handle<GraphicsPipeline> Pipeline;
		Handle<BindGroup> BindGroup;
	};

	struct DebugLinePassParameters
	{
		uint64_t VertexBufferAddress = 0;
		uint32_t VertexCount = 0;
	};

	// No-op when parameters.VertexCount is 0, so a caller can add this pass
	// unconditionally without a separate "anything to draw?" check.
	void RenderDebugLinePass(
		GraphicsCommandList& commandList,
		const DebugLinePassResources& resources,
		const DebugLinePassParameters& parameters);

	// Owns the per-frame-in-flight dynamic line-vertex buffer -- real GPU
	// state/lifetime, so a persistent object rather than free functions
	// (CLAUDE.md section 3). Reusable by any SceneRenderer even though only
	// HybridDeferredSceneRenderer uses one today (docs/tasks/T7-meshlets.md
	// Step 0: visualize-culling debug draw).
	class DebugLineRenderer
	{
	public:
		DebugLineRenderer();
		~DebugLineRenderer();

		DebugLineRenderer(const DebugLineRenderer&) = delete;
		DebugLineRenderer& operator=(const DebugLineRenderer&) = delete;

		// Clears the CPU-side pending line list for a new frame -- call once
		// per frame before any AddLine/AddAABB/AddFrustum.
		void BeginFrame();
		void AddLine(const glm::vec3& a, const glm::vec3& b, const glm::vec4& color);
		void AddAABB(const glm::vec3& min, const glm::vec3& max, const glm::vec4& color);
		// Draws the 12 edges of the frustum a view-projection matrix defines,
		// by inverse-projecting the 8 NDC corners back to world space.
		// Vulkan NDC z range is [0, 1] here (GLM_FORCE_DEPTH_ZERO_TO_ONE --
		// see InstanceCulling.cpp's BuildCullView).
		void AddFrustum(const glm::mat4& viewProjection, const glm::vec4& color);

		// Uploads everything added since BeginFrame to this frame-in-flight's
		// GPU buffer and returns the vertex count -- 0 if nothing was added,
		// in which case RenderDebugLinePass is a no-op anyway.
		uint32_t Flush(uint32_t frameIndex);
		uint64_t GetVertexBufferAddress(uint32_t frameIndex) const;

	private:
		static constexpr uint32_t FrameCount = 3;

		std::vector<DebugLineVertex> m_PendingVertices;
		std::array<Handle<GPUBuffer>, FrameCount> m_VertexBuffers;
		std::array<uint32_t, FrameCount> m_VertexCapacity{};
	};
}
