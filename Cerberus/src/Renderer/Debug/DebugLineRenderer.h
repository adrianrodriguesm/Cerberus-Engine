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

	// Explicit padding matches the shader's std430 layout.
	struct DebugLineVertex
	{
		glm::vec3 Position = glm::vec3(0.0f);
		float Padding0 = 0.0f;
		glm::vec4 Color = glm::vec4(1.0f);
	};
	static_assert(sizeof(DebugLineVertex) == 32, "DebugLineVertex must match Debug/DebugLine.vert's std430 layout");

	// The scene renderer owns the pipeline and bind group.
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

	// No-op when VertexCount is zero.
	void RenderDebugLinePass(
		GraphicsCommandList& commandList,
		const DebugLinePassResources& resources,
		const DebugLinePassParameters& parameters);

	// Owns dynamic debug-line vertex buffers for each frame in flight.
	class DebugLineRenderer
	{
	public:
		DebugLineRenderer();
		~DebugLineRenderer();

		DebugLineRenderer(const DebugLineRenderer&) = delete;
		DebugLineRenderer& operator=(const DebugLineRenderer&) = delete;

		// Clear pending vertices before adding lines for the new frame.
		void BeginFrame();
		void AddLine(const glm::vec3& a, const glm::vec3& b, const glm::vec4& color);
		void AddAABB(const glm::vec3& min, const glm::vec3& max, const glm::vec4& color);
		// Inverse-project the eight Vulkan NDC corners to world space.
		void AddFrustum(const glm::mat4& viewProjection, const glm::vec4& color);

		// Upload pending vertices to the frame slot and return their count.
		uint32_t Flush(uint32_t frameIndex);
		uint64_t GetVertexBufferAddress(uint32_t frameIndex) const;

	private:
		static constexpr uint32_t FrameCount = 3;

		std::vector<DebugLineVertex> m_PendingVertices;
		std::array<Handle<GPUBuffer>, FrameCount> m_VertexBuffers;
		std::array<uint32_t, FrameCount> m_VertexCapacity{};
	};
}
