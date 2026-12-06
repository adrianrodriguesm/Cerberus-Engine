#include "pch.h"
#include "DebugLineRenderer.h"

#include "Renderer/Memory/ResourceAllocator.h"
#include "Renderer/RHI/Buffers/GPUBuffer.h"
#include "Renderer/RHI/Command/GraphicsCommandList.h"
#include "Renderer/RHI/ResourceManager.h"

namespace cerberus
{
	namespace
	{
		struct DebugLinePushConstants
		{
			uint64_t VertexBufferAddress = 0;
		};

		// Edges connecting corners 0-3 and 4-7 of the box.
		constexpr uint32_t BoxEdges[12][2] = {
			{ 0, 1 }, { 1, 2 }, { 2, 3 }, { 3, 0 },
			{ 4, 5 }, { 5, 6 }, { 6, 7 }, { 7, 4 },
			{ 0, 4 }, { 1, 5 }, { 2, 6 }, { 3, 7 },
		};
	}

	void RenderDebugLinePass(
		GraphicsCommandList& commandList,
		const DebugLinePassResources& resources,
		const DebugLinePassParameters& parameters)
	{
		if (parameters.VertexCount == 0)
		{
			return;
		}

		commandList.BindGraphicsPipeline(resources.Pipeline);
		if (resources.BindGroup.IsValid())
		{
			commandList.BindDescriptorSets(resources.BindGroup, 0);
		}
		// Set the dynamic line width before drawing.
		commandList.SetLineWidth(1.0f);

		DebugLinePushConstants pushConstants;
		pushConstants.VertexBufferAddress = parameters.VertexBufferAddress;
		commandList.PushConstants(VK_SHADER_STAGE_VERTEX_BIT, AsBytes(pushConstants));

		commandList.Draw(parameters.VertexCount);
	}

	DebugLineRenderer::DebugLineRenderer() = default;

	DebugLineRenderer::~DebugLineRenderer()
	{
		for (Handle<GPUBuffer>& buffer : m_VertexBuffers)
		{
			if (buffer.IsValid())
			{
				ResourceManager::DestroyBuffer(buffer);
			}
		}
	}

	void DebugLineRenderer::BeginFrame()
	{
		m_PendingVertices.clear();
	}

	void DebugLineRenderer::AddLine(const glm::vec3& a, const glm::vec3& b, const glm::vec4& color)
	{
		m_PendingVertices.push_back(DebugLineVertex{ a, 0.0f, color });
		m_PendingVertices.push_back(DebugLineVertex{ b, 0.0f, color });
	}

	void DebugLineRenderer::AddAABB(const glm::vec3& min, const glm::vec3& max, const glm::vec4& color)
	{
		const glm::vec3 corners[8] = {
			{ min.x, min.y, min.z }, { max.x, min.y, min.z }, { max.x, max.y, min.z }, { min.x, max.y, min.z },
			{ min.x, min.y, max.z }, { max.x, min.y, max.z }, { max.x, max.y, max.z }, { min.x, max.y, max.z },
		};
		for (const auto& edge : BoxEdges)
		{
			AddLine(corners[edge[0]], corners[edge[1]], color);
		}
	}

	void DebugLineRenderer::AddFrustum(const glm::mat4& viewProjection, const glm::vec4& color)
	{
		const glm::mat4 inverseViewProjection = glm::inverse(viewProjection);
		// Vulkan NDC z in [0, 1] (GLM_FORCE_DEPTH_ZERO_TO_ONE) -- near slice
		// at z=0, far slice at z=1, unlike OpenGL's [-1, 1].
		const glm::vec3 ndcCorners[8] = {
			{ -1.0f, -1.0f, 0.0f }, { 1.0f, -1.0f, 0.0f }, { 1.0f, 1.0f, 0.0f }, { -1.0f, 1.0f, 0.0f },
			{ -1.0f, -1.0f, 1.0f }, { 1.0f, -1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f }, { -1.0f, 1.0f, 1.0f },
		};
		glm::vec3 worldCorners[8];
		for (uint32_t cornerIndex = 0; cornerIndex < 8; ++cornerIndex)
		{
			const glm::vec4 homogeneousWorldPosition = inverseViewProjection * glm::vec4(ndcCorners[cornerIndex], 1.0f);
			worldCorners[cornerIndex] = glm::vec3(homogeneousWorldPosition) / homogeneousWorldPosition.w;
		}
		for (const auto& edge : BoxEdges)
		{
			AddLine(worldCorners[edge[0]], worldCorners[edge[1]], color);
		}
	}

	uint32_t DebugLineRenderer::Flush(uint32_t frameIndex)
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the debug-line vertex buffer set");

		const uint32_t vertexCount = static_cast<uint32_t>(m_PendingVertices.size());
		if (vertexCount == 0)
		{
			return 0;
		}

		if (vertexCount > m_VertexCapacity[frameIndex])
		{
			Handle<GPUBuffer>& buffer = m_VertexBuffers[frameIndex];
			if (buffer.IsValid())
			{
				ResourceManager::DestroyBuffer(buffer);
			}

			GPUBufferSpecification spec;
			spec.DebugName = "DebugLineVertices";
			// Each frame slot has its own CPU-writable vertex buffer.
			spec.MemoryUsage = VMA_MEMORY_USAGE_CPU_TO_GPU;
			spec.Size = vertexCount * static_cast<uint32_t>(sizeof(DebugLineVertex));
			spec.Usage = GPUBufferUsage::StorageBufferUsage;
			buffer = ResourceManager::CreateBuffer(spec);
			m_VertexCapacity[frameIndex] = vertexCount;
		}

		GPUBuffer* gpuBuffer = ResourceManager::GetBuffer(m_VertexBuffers[frameIndex]);
		CORE_ASSERT(gpuBuffer, "Invalid debug-line vertex buffer");

		ResourceAllocator allocator("DebugLineVertices");
		uint8_t* mappedDestination = allocator.MapMemory<uint8_t>(gpuBuffer->Allocation);
		std::memcpy(mappedDestination, m_PendingVertices.data(), m_PendingVertices.size() * sizeof(DebugLineVertex));
		allocator.UnmapMemory(gpuBuffer->Allocation);

		return vertexCount;
	}

	uint64_t DebugLineRenderer::GetVertexBufferAddress(uint32_t frameIndex) const
	{
		CORE_ASSERT(frameIndex < FrameCount, "Frame index out of range for the debug-line vertex buffer set");
		GPUBuffer* gpuBuffer = ResourceManager::GetBuffer(m_VertexBuffers[frameIndex]);
		return gpuBuffer ? gpuBuffer->GetDeviceAddress() : 0;
	}
}
