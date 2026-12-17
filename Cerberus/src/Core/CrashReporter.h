#pragma once
#include <cstdint>
#include <filesystem>
#include <string>

namespace cerberus
{
	struct CrashReporterSettings
	{
		std::string ApplicationName = "Cerberus";
		std::filesystem::path Directory;  // minidumps go to <Directory>/crash
		bool WriteMiniDump = true;
		uint32_t MaxMiniDumps = 3;
	};

	// Appends a diagnostic report to the session log when the process dies from an unhandled SEH exception,
	// an uncaught C++ exception (std::terminate), abort(), an invalid CRT parameter or a failed CORE_ASSERT.
	// The report is written from a dedicated thread with plain Win32 I/O, never through spdlog, so it still
	// works when the crash happened while the logger was locked or the crashing thread's stack is exhausted.
	class CrashReporter
	{
	public:
		// Call after Log::AttachFileLogging so the report lands in the session log.
		static void Init(const CrashReporterSettings& settings);

		// Names the calling thread in crash reports and debuggers.
		static void SetCurrentThreadName(const char* name);

		// Attaches the asset being loaded or serialized on this thread to any crash report.
		class ScopedAssetContext
		{
		public:
			ScopedAssetContext(uint64_t assetHandle, const std::string& assetPath);
			~ScopedAssetContext();
			ScopedAssetContext(const ScopedAssetContext&) = delete;
			ScopedAssetContext& operator=(const ScopedAssetContext&) = delete;

		private:
			uint64_t m_PreviousHandle = 0;
			char m_PreviousPath[260] = {};
		};
	};
}
