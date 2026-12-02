#pragma once
#include "Renderer/Descriptor/BindGroup.h"
#include "Renderer/Scene/Proxies/MeshProxy.h"
#include "Renderer/Shader/Shader.h"
#include "Renderer/RHI/Pipeline/Pipeline.h"
#include <cstring>
#include <span>
#include <type_traits>
namespace cerberus
{
	// Mirrors VkDrawIndexedIndirectCommand's layout exactly (same field order
	// and widths), so an array of these can be uploaded straight into an
	// IndirectBufferUsage buffer and read by vkCmdDrawIndexedIndirect(Count)
	// with no raw Vulkan type above the RHI. See
	// docs/tasks/done/T4-instances-indirect.md.
	struct IndirectDrawCommand
	{
		uint32_t IndexCount = 0;
		uint32_t InstanceCount = 1;
		uint32_t FirstIndex = 0;
		int32_t VertexOffset = 0;
		uint32_t FirstInstance = 0;
	};
	static_assert(sizeof(IndirectDrawCommand) == 20, "IndirectDrawCommand must match VkDrawIndexedIndirectCommand's layout");

	// Mirrors VkDrawIndirectCommand's layout exactly -- the non-indexed
	// counterpart of IndirectDrawCommand above, for vkCmdDrawIndirect.
	struct DrawIndirectCommand
	{
		uint32_t VertexCount = 0;
		uint32_t InstanceCount = 0;
		uint32_t FirstVertex = 0;
		uint32_t FirstInstance = 0;
	};
	static_assert(sizeof(DrawIndirectCommand) == 16, "DrawIndirectCommand must match VkDrawIndirectCommand's layout");

	// 0 -> Global Perisistent data (env map)
	// 1 -> Global dynamic data (once per frame) (e.g shadow map, camera)
	// 2 -> Global dynamic data per render pass (once per frame)
	// 3 -> material data (once per draw)
	struct DrawArea
	{
		Handle<GraphicsPipeline> GraphicsPipeline;
		Handle<RayTracingPipeline> RayTracingPipeline;

		Handle<BindGroup> BindGroup0;
		Handle<BindGroup> BindGroup1;
		// Word offset into the encoded draw stream. The stream uses uint32_t words.
		uint32_t DrawOffset = 0;
		uint32_t DrawCount = 0;

		// The scene's GeometryPool index buffer -- constant across every draw
		// in the area, same reasoning as VertexBufferAddress below. Bound by
		// both ExecuteDrawStream (already was, via the stream's own
		// INDEX_BUFFER flag) and ExecuteDrawIndirect (which has no stream to
		// read it from).
		Handle<GPUBuffer> IndexBuffer;

		// The scene's GeometryPool vertex buffer address, for vertex pulling --
		// constant across every draw in the area (one pool per RenderScene), so
		// it lives here rather than in the per-draw stream. See
		// docs/tasks/done/T3-geometry-pool.md and ExecuteDrawStream.
		uint64_t VertexBufferAddress = 0;
		// The scene's current-frame GPUInstanceData buffer address -- same
		// reasoning as above. See docs/tasks/done/T4-instances-indirect.md.
		uint64_t InstanceBufferAddress = 0;
	};

	enum DrawStreamFlags : uint16_t
	{
		SHADER = BIT(1),

		// No VERTEX_BUFFER bind -- PreDepth/Shadow/Forward pull vertices
		// through BDA now (see docs/tasks/done/T3-geometry-pool.md); VERTEX_OFFSET
		// still matters, since vkCmdDrawIndexed's vertexOffset feeds
		// gl_VertexIndex regardless of whether a vertex buffer is bound.
		VERTEX_OFFSET = BIT(3),

		INDEX_BUFFER = BIT(4),
		INDEX_OFFSET = BIT(5),
		INDEX_COUNT = BIT(6),

		// Index into the scene's GPUInstanceData buffer this draw's instance
		// reads (gl_InstanceIndex, via vkCmdDrawIndexed's firstInstance --
		// see docs/tasks/done/T4-instances-indirect.md). Replaces the old
		// per-draw WorldTransform/MaterialIndex push constants: the shader
		// now reads both from Instances[gl_InstanceIndex] instead. Differs
		// on essentially every draw, so SetFirstInstance() always marks the
		// stream dirty rather than diffing.
		FIRST_INSTANCE = BIT(7),
	};

	struct DrawCallInfo
	{
		Handle<GPUBuffer> IndexBuffer;
		uint32_t VertexOffset = 0;
		uint32_t IndexOffset = 0;
		uint32_t IndexCount = 0;
		uint32_t FirstInstance = 0;
	};

	// Reads the uint32_t-word stream produced by DrawStreamBuilder. Values are
	// copied byte-for-byte so 64-bit generational handles keep both their index
	// and generation without relying on pointer casts or strict-aliasing UB.
	class DrawStreamReader final
	{
	public:
		explicit DrawStreamReader(std::span<const uint32_t> stream)
			: m_Stream(stream)
		{
		}

		template<typename T>
		T Read()
		{
			static_assert(std::is_trivially_copyable_v<T>, "Draw stream values must be trivially copyable");

			constexpr size_t wordCount = (sizeof(T) + sizeof(uint32_t) - 1) / sizeof(uint32_t);
			CORE_ASSERT(m_Cursor + wordCount <= m_Stream.size(), "Malformed draw stream");

			T value{};
			std::memcpy(&value, m_Stream.data() + m_Cursor, sizeof(T));
			m_Cursor += wordCount;
			return value;
		}

		bool Empty() const { return m_Cursor == m_Stream.size(); }
		size_t GetCursor() const { return m_Cursor; }

	private:
		std::span<const uint32_t> m_Stream;
		size_t m_Cursor = 0;
	};

	class DrawStreamBuilder final
	{
	public:
		explicit DrawStreamBuilder(uint32_t initialSize = 0)
		{
			m_Stream.reserve(initialSize);
		}

		inline void SetVertexBufferOffset(const uint32_t vertexBufferOffset)
		{
			if (vertexBufferOffset != m_Draw.VertexOffset)
			{
				m_DirtyFlags |= DrawStreamFlags::VERTEX_OFFSET;
				m_Draw.VertexOffset = vertexBufferOffset;
			}

		}

		void SetIndexBuffer(const Handle<GPUBuffer> indexBuffer)
		{
			if (indexBuffer != m_Draw.IndexBuffer)
			{
				m_DirtyFlags |= DrawStreamFlags::INDEX_BUFFER;
				m_Draw.IndexBuffer = indexBuffer;
			}
		}

		void SetIndexBufferOffset(const uint32_t indexBufferOffset)
		{
			if (indexBufferOffset != m_Draw.IndexOffset)
			{
				m_DirtyFlags |= DrawStreamFlags::INDEX_OFFSET;
				m_Draw.IndexOffset = indexBufferOffset;
			}
		}

		void SetIndexBufferCount(const uint32_t indexBufferCount)
		{
			if (indexBufferCount != m_Draw.IndexCount)
			{
				m_DirtyFlags |= DrawStreamFlags::INDEX_COUNT;
				m_Draw.IndexCount = indexBufferCount;
			}
		}

		// Essentially unique per draw (sequential instance index), so this
		// always marks the stream dirty instead of diffing against the last value.
		void SetFirstInstance(const uint32_t firstInstance)
		{
			m_DirtyFlags |= DrawStreamFlags::FIRST_INSTANCE;
			m_Draw.FirstInstance = firstInstance;
		}

		std::span<const uint32_t> GetStream() const { return m_Stream; }
		uint32_t GetDrawCount() const { return m_DrawCount; }

		// Starts a self-contained stream range from the current state. The first
		// Draw() after this call re-emits every state value required by a decoder
		// that begins at the returned word offset.
		uint32_t BeginDrawArea()
		{
			m_DirtyFlags = 0;
			if (m_Draw.IndexBuffer.IsValid())
			{
				m_DirtyFlags |= DrawStreamFlags::INDEX_BUFFER;
			}
			if (m_Draw.VertexOffset != 0)
			{
				m_DirtyFlags |= DrawStreamFlags::VERTEX_OFFSET;
			}
			if (m_Draw.IndexOffset != 0)
			{
				m_DirtyFlags |= DrawStreamFlags::INDEX_OFFSET;
			}
			if (m_Draw.IndexCount != 0)
			{
				m_DirtyFlags |= DrawStreamFlags::INDEX_COUNT;
			}
			m_DirtyFlags |= DrawStreamFlags::FIRST_INSTANCE;

			return static_cast<uint32_t>(m_Stream.size());
		}

		void Clear()
		{
			m_Stream.clear();
			m_DrawCount = 0;
			m_Draw = {};
			m_DirtyFlags = 0;
		}

		inline void Draw()
		{
			Append(m_DirtyFlags);
			if (m_DirtyFlags & DrawStreamFlags::INDEX_BUFFER)
			{
				Append(m_Draw.IndexBuffer);
			}
			if (m_DirtyFlags & DrawStreamFlags::VERTEX_OFFSET)
			{
				Append(m_Draw.VertexOffset);
			}
			if (m_DirtyFlags & DrawStreamFlags::INDEX_OFFSET)
			{
				Append(m_Draw.IndexOffset);
			}
			if (m_DirtyFlags & DrawStreamFlags::INDEX_COUNT)
			{
				Append(m_Draw.IndexCount);
			}
			if (m_DirtyFlags & DrawStreamFlags::FIRST_INSTANCE)
			{
				Append(m_Draw.FirstInstance);
			}

			m_DirtyFlags = 0;
			m_DrawCount++;
		}

	private:
		template<typename T>
		void Append(const T& value)
		{
			static_assert(std::is_trivially_copyable_v<T>, "Draw stream values must be trivially copyable");

			constexpr size_t wordCount = (sizeof(T) + sizeof(uint32_t) - 1) / sizeof(uint32_t);
			const size_t offset = m_Stream.size();
			m_Stream.resize(offset + wordCount, 0);
			std::memcpy(m_Stream.data() + offset, &value, sizeof(T));
		}

		std::vector<uint32_t> m_Stream;
		DrawCallInfo m_Draw{};
		uint32_t m_DirtyFlags = 0;
		uint32_t m_DrawCount = 0;
	};
}
