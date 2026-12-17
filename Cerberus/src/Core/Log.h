#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

// Ignored the warnings inside the library
#pragma warning(push, 0)
#include <spdlog/spdlog.h>
#include <spdlog/fmt/ostr.h>
#pragma warning(pop)

namespace cerberus
{
	struct LogFileSettings
	{
		std::string ApplicationName = "Cerberus";
		std::filesystem::path Directory;
		uint64_t MaxSessionFileBytes = 32ull * 1024 * 1024; // the current session rolls over past this size
		uint32_t MaxSessionFiles = 3;                       // rolled-over files kept for the current session
		uint32_t MaxArchivedFiles = 30;                     // previous-session files kept in <Directory>/archive
		uint64_t MaxArchiveBytes = 256ull * 1024 * 1024;    // oldest archives are deleted past this total
	};

	// Logs and flushes a failed CORE_ASSERT before it breaks into the debugger or crashes.
	void ReportAssertionFailure(const char* condition, const char* message, const char* file, int line);
	void ReportAssertionFailure(const char* condition, const std::string& message, const char* file, int line);

	class Log
	{
	public:
		// Console (and Visual Studio Output when a debugger is attached). Safe to call more than once.
		static void Init();
		// Adds <Directory>/<App>-latest.log for this session and archives the previous session's files.
		// Warnings and errors are flushed immediately; everything else at most one second later.
		static void AttachFileLogging(const LogFileSettings& settings);
		static void Flush();
		// Writes the session summary (warning/error counts) and flushes.
		static void Shutdown();

		inline static std::shared_ptr<spdlog::logger>& GetCoreLogger() { return s_CoreLogger; }
		static const std::filesystem::path& GetCurrentLogFilePath() { return s_CurrentLogFilePath; }
		static uint64_t GetWarningCount() { return s_WarningCount; }
		static uint64_t GetErrorCount() { return s_ErrorCount; }

		// Called by the logging sink; not for general use.
		static void CountMessage(spdlog::level::level_enum level);

	private:
		static std::shared_ptr<spdlog::logger> s_CoreLogger;
		static std::filesystem::path s_CurrentLogFilePath;
		static std::atomic<uint64_t> s_WarningCount;
		static std::atomic<uint64_t> s_ErrorCount;
	};

}


// Core log macros
#define NV_CORE_TRACE(...)    ::cerberus::Log::GetCoreLogger()->trace(__VA_ARGS__)
#define NV_CORE_INFO(...)     ::cerberus::Log::GetCoreLogger()->info(__VA_ARGS__)
#define NV_CORE_WARN(...)     ::cerberus::Log::GetCoreLogger()->warn(__VA_ARGS__)
#define NV_CORE_ERROR(...)    ::cerberus::Log::GetCoreLogger()->error(__VA_ARGS__)
#define NV_CORE_CRITICAL(...) ::cerberus::Log::GetCoreLogger()->critical(__VA_ARGS__)
