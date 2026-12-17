#pragma once
#include <algorithm>
#include <cstdint>

namespace cerberus
{
	// Temporary CPU-visible staging allocations used by texture uploads. Single-threaded: texture uploads run
	// synchronously on the render thread (SubmitAndWait), so plain counters are sufficient.
	class TextureUploadStats
	{
	public:
		static void OnStagingAllocated(uint64_t bytes)
		{
			s_CurrentBytes += bytes;
			s_TotalBytes += bytes;
			++s_UploadCount;
			s_PeakBytes = std::max(s_PeakBytes, s_CurrentBytes);
		}
		static void OnStagingReleased(uint64_t bytes) { s_CurrentBytes -= bytes; }

		static uint64_t GetCurrentStagingBytes() { return s_CurrentBytes; }
		static uint64_t GetPeakStagingBytes() { return s_PeakBytes; }
		static uint64_t GetTotalStagedBytes() { return s_TotalBytes; }
		static uint64_t GetUploadCount() { return s_UploadCount; }
		static void ResetPeak() { s_PeakBytes = s_CurrentBytes; }

	private:
		inline static uint64_t s_CurrentBytes = 0;
		inline static uint64_t s_PeakBytes = 0;
		inline static uint64_t s_TotalBytes = 0;
		inline static uint64_t s_UploadCount = 0;
	};
}
