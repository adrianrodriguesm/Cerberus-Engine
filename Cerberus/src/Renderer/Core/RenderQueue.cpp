#include "pch.h"
#include "RenderQueue.h"

namespace cerberus
{
	static constexpr size_t s_CommandBufferSize = 10 * 1024 * 1024; // 10 MB

	RenderQueue::RenderQueue()
		: m_WriteOffset(0)
		, m_ReadOffset(0)
		, m_ExecuteDepth(0)
	{
		m_CommandBuffer = new uint8_t[s_CommandBufferSize];
		memset(m_CommandBuffer, 0, s_CommandBufferSize);
	}
	RenderQueue::~RenderQueue()
	{
		delete[] m_CommandBuffer;
	}

	void* RenderQueue::Allocate(RenderCommandFn function, uint32_t size)
	{
		const size_t entrySize = sizeof(RenderCommandFn) + sizeof(uint32_t) + size;
		CORE_ASSERT(m_WriteOffset + entrySize <= s_CommandBufferSize, "RenderQueue command buffer is full");

		uint8_t* commandPtr = m_CommandBuffer + m_WriteOffset;
		// Store the Render Command
		*(RenderCommandFn*)commandPtr = function;
		commandPtr += sizeof(RenderCommandFn);
		// Store the size of the function that will be executed by the render command
		*(uint32_t*)commandPtr = size;
		commandPtr += sizeof(uint32_t);
		// Point to the memory of the function
		void* functionMemory = commandPtr;
		// Reserve the function's (empty) storage
		m_WriteOffset += entrySize;
		return functionMemory;
	}

	void RenderQueue::Execute()
	{
		// Share the read cursor across recursive Execute calls; only the outermost call may rewind.
		m_ExecuteDepth++;

		while (m_ReadOffset < m_WriteOffset)
		{
			uint8_t* commandPtr = m_CommandBuffer + m_ReadOffset;
			// Get the Render Command Function
			RenderCommandFn renderCommandFn = *(RenderCommandFn*)commandPtr;
			commandPtr += sizeof(RenderCommandFn);
			uint32_t functionSize = *(uint32_t*)commandPtr;
			commandPtr += sizeof(uint32_t);
			// Advance before invoking the command so recursive execution starts at the next entry.
			m_ReadOffset += sizeof(RenderCommandFn) + sizeof(uint32_t) + functionSize;
			// Execute the render command
			renderCommandFn(commandPtr);
		}

		m_ExecuteDepth--;

		// Rewind only when the outermost execution has drained the queue.
		if (m_ExecuteDepth == 0 && m_ReadOffset == m_WriteOffset)
		{
			m_ReadOffset = 0;
			m_WriteOffset = 0;
		}
	}
}
