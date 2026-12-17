#include "pch.h"
#include "Log.h"
#include "spdlog/sinks/stdout_color_sinks.h"
#include "spdlog/sinks/rotating_file_sink.h"
#include "spdlog/sinks/base_sink.h"
#ifdef _WIN32
#include "spdlog/sinks/msvc_sink.h"
#endif
#include <algorithm>
#include <chrono>
#include <ctime>
#include <mutex>
#include <vector>

namespace cerberus
{
	std::shared_ptr<spdlog::logger> Log::s_CoreLogger;
	std::filesystem::path Log::s_CurrentLogFilePath;
	std::atomic<uint64_t> Log::s_WarningCount = 0;
	std::atomic<uint64_t> Log::s_ErrorCount = 0;

	namespace
	{
		constexpr const char* ConsolePattern = "%^[%T] %n: %v%$";
		constexpr const char* FilePattern = "[%Y-%m-%d %H:%M:%S.%e] [%^%-8l%$] %v";
		constexpr const char* DebuggerPattern = "[%T] [%l] %v\n";

		// Counts warnings and errors for the end-of-session summary without formatting anything.
		class SeverityCounterSink final : public spdlog::sinks::base_sink<std::mutex>
		{
		protected:
			void sink_it_(const spdlog::details::log_msg& message) override { Log::CountMessage(message.level); }
			void flush_() override {}
		};

		std::string FormatTimestamp(std::filesystem::file_time_type fileTime)
		{
			const auto systemTime = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
				fileTime - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
			const std::time_t seconds = std::chrono::system_clock::to_time_t(systemTime);
			std::tm localTime{};
			localtime_s(&localTime, &seconds);
			char buffer[32];
			std::strftime(buffer, sizeof(buffer), "%Y%m%d-%H%M%S", &localTime);
			return buffer;
		}

		bool StartsWith(const std::string& text, const std::string& prefix)
		{
			return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
		}

		// Moves the previous session's "<App>-latest*.log" files to archive/<App>-<last-write time>*.log.
		void ArchivePreviousSession(const LogFileSettings& settings)
		{
			std::error_code error;
			const std::string latestPrefix = settings.ApplicationName + "-latest";
			const std::filesystem::path archiveDirectory = settings.Directory / "archive";

			std::vector<std::filesystem::path> previousFiles;
			for (const auto& entry : std::filesystem::directory_iterator(settings.Directory, error))
			{
				const std::string name = entry.path().filename().string();
				if (entry.is_regular_file() && StartsWith(name, latestPrefix) && entry.path().extension() == ".log")
				{
					previousFiles.push_back(entry.path());
				}
			}
			if (previousFiles.empty())
			{
				return;
			}

			std::filesystem::create_directories(archiveDirectory, error);
			for (const std::filesystem::path& file : previousFiles)
			{
				const std::string timestamp = FormatTimestamp(std::filesystem::last_write_time(file, error));
				const std::string suffix = file.filename().string().substr(latestPrefix.size());
				std::filesystem::path destination = archiveDirectory / (settings.ApplicationName + "-" + timestamp + suffix);
				for (int collision = 1; std::filesystem::exists(destination, error); ++collision)
				{
					destination = archiveDirectory / (settings.ApplicationName + "-" + timestamp + "-" + std::to_string(collision) + suffix);
				}
				std::filesystem::rename(file, destination, error);
			}
		}

		// Keeps the newest MaxArchivedFiles files and at most MaxArchiveBytes in total, for every application.
		void PruneArchive(const LogFileSettings& settings)
		{
			struct ArchivedFile
			{
				std::filesystem::path Path;
				std::filesystem::file_time_type LastWrite;
				uint64_t Bytes = 0;
			};

			std::error_code error;
			std::vector<ArchivedFile> files;
			for (const auto& entry : std::filesystem::directory_iterator(settings.Directory / "archive", error))
			{
				if (entry.is_regular_file() && entry.path().extension() == ".log")
				{
					files.push_back({ entry.path(), entry.last_write_time(error), static_cast<uint64_t>(entry.file_size(error)) });
				}
			}
			std::sort(files.begin(), files.end(), [](const ArchivedFile& a, const ArchivedFile& b) { return a.LastWrite > b.LastWrite; });

			uint64_t keptBytes = 0;
			for (size_t index = 0; index < files.size(); ++index)
			{
				keptBytes += files[index].Bytes;
				if (index >= settings.MaxArchivedFiles || keptBytes > settings.MaxArchiveBytes)
				{
					std::filesystem::remove(files[index].Path, error);
				}
			}
		}

	}

	void Log::Init()
	{
		if (s_CoreLogger)
		{
			return;
		}

		std::vector<spdlog::sink_ptr> sinks;
		auto consoleSink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
		consoleSink->set_pattern(ConsolePattern);
		sinks.push_back(consoleSink);

#ifdef _WIN32
		if (IsDebuggerPresent())
		{
			auto debuggerSink = std::make_shared<spdlog::sinks::msvc_sink_mt>();
			debuggerSink->set_pattern(DebuggerPattern);
			sinks.push_back(debuggerSink);
		}
#endif
		sinks.push_back(std::make_shared<SeverityCounterSink>());

		s_CoreLogger = std::make_shared<spdlog::logger>("ENGINE", sinks.begin(), sinks.end());
		s_CoreLogger->set_level(spdlog::level::trace);
		s_CoreLogger->flush_on(spdlog::level::warn);
		spdlog::register_logger(s_CoreLogger);

	}

	void Log::AttachFileLogging(const LogFileSettings& settings)
	{
		Init();
		if (settings.Directory.empty())
		{
			return;
		}

		std::error_code error;
		std::filesystem::create_directories(settings.Directory, error);
		if (error)
		{
			NV_CORE_WARN("Cannot create log directory '{0}': {1}", settings.Directory.string(), error.message());
			return;
		}

		ArchivePreviousSession(settings);
		PruneArchive(settings);

		s_CurrentLogFilePath = settings.Directory / (settings.ApplicationName + "-latest.log");
		try
		{
			auto fileSink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
				s_CurrentLogFilePath.string(), settings.MaxSessionFileBytes, settings.MaxSessionFiles);
			fileSink->set_pattern(FilePattern);
			s_CoreLogger->sinks().push_back(fileSink);
		}
		catch (const spdlog::spdlog_ex& exception)
		{
			NV_CORE_WARN("Cannot open log file '{0}': {1}", s_CurrentLogFilePath.string(), exception.what());
			s_CurrentLogFilePath.clear();
			return;
		}

		spdlog::flush_every(std::chrono::seconds(1));

		NV_CORE_INFO("===== {0} session started =====", settings.ApplicationName);
		NV_CORE_INFO("Log file: {0}", s_CurrentLogFilePath.string());
		NV_CORE_INFO("Working directory: {0}", std::filesystem::current_path().string());
#ifdef NDEBUG
		NV_CORE_INFO("Build: Release-like (NDEBUG)");
#else
		NV_CORE_INFO("Build: Debug-like");
#endif
		Flush();
	}

	void Log::CountMessage(spdlog::level::level_enum level)
	{
		if (level == spdlog::level::warn)
		{
			++s_WarningCount;
		}
		else if (level >= spdlog::level::err)
		{
			++s_ErrorCount;
		}
	}

	void Log::Flush()
	{
		if (s_CoreLogger)
		{
			s_CoreLogger->flush();
		}
	}

	void Log::Shutdown()
	{
		if (!s_CoreLogger)
		{
			return;
		}

		NV_CORE_INFO("===== Session ended: {0} warning(s), {1} error(s) =====", s_WarningCount.load(), s_ErrorCount.load());
		Flush();
	}
}
