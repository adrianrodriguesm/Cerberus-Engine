#pragma once

namespace cerberus
{

	typedef void (*RenderCommandFn) (void*);

	class RenderQueue
	{
	public:
		RenderQueue();
		~RenderQueue();
		void* Allocate(RenderCommandFn function, uint32_t size);
		// Reentrant: a queued command may call Execute to drain pending work immediately.
		void Execute();

	private:
		uint8_t* m_CommandBuffer;
		// Next allocation offset; reset only when the outermost execution drains the queue.
		size_t m_WriteOffset;
		// Shared read offset for nested Execute calls.
		size_t m_ReadOffset;
		// >0 while any Execute() call (nested or not) is on the call stack.
		// Only the outermost call is allowed to rewind the buffer.
		int m_ExecuteDepth;
	};
}
