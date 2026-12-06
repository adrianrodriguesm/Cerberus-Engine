#include "pch.h"
#include "RenderQueueManager.h"

namespace cerberus
{
	struct RenderCoreData
	{
		RenderQueue* CommandQueue = nullptr;
	};

	static RenderCoreData* s_RenderCoreData = nullptr;

	void RenderQueueManager::Init()
	{
		CORE_ASSERT(!s_RenderCoreData, "RenderQueueManager already initialized");
		s_RenderCoreData = new RenderCoreData();
		s_RenderCoreData->CommandQueue = new RenderQueue();
	}

	void RenderQueueManager::Shutdown()
	{
		if (!s_RenderCoreData)
		{
			return;
		}

		// The renderer must drain commands before resource and deletion systems shut down.
		delete s_RenderCoreData->CommandQueue;
		s_RenderCoreData->CommandQueue = nullptr;

		delete s_RenderCoreData;
		s_RenderCoreData = nullptr;
	}

	void RenderQueueManager::ExecuteRenderQueue()
	{
		if (!s_RenderCoreData || !s_RenderCoreData->CommandQueue)
		{
			return;
		}

		s_RenderCoreData->CommandQueue->Execute();
	}

	RenderQueue& RenderQueueManager::GetRenderCommandQueue()
	{
		CORE_ASSERT(s_RenderCoreData, "RenderQueueManager is not initialized");
		CORE_ASSERT(s_RenderCoreData->CommandQueue, "Invalid render command queue");
		return *s_RenderCoreData->CommandQueue;
	}
}
