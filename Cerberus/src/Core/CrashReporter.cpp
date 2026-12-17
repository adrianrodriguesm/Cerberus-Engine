#include "pch.h"
#include "CrashReporter.h"
#include "Core/Log.h"

#ifdef _WIN32
#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <exception>
#include <typeinfo>
#include <vector>
#include <Psapi.h>
#include <DbgHelp.h>
#endif

namespace cerberus
{
#ifdef _WIN32
	namespace
	{
		constexpr DWORD CppExceptionCode = 0xE06D7363;
		constexpr DWORD TerminateCode = 0xE0CE0001;
		constexpr DWORD AbortCode = 0xE0CE0002;
		constexpr DWORD InvalidParameterCode = 0xE0CE0003;
		constexpr DWORD PureCallCode = 0xE0CE0004;
		constexpr size_t MaxFrames = 64;
		constexpr size_t TextCapacity = 512;
		constexpr size_t ModuleNameCapacity = 260;
		constexpr LONG MaxFirstChanceLogs = 50;

		// Everything the report thread needs, captured on the crashing thread and kept in static storage so
		// the crash path allocates nothing.
		struct CrashSnapshot
		{
			EXCEPTION_RECORD ExceptionRecord{};
			CONTEXT Context{};
			EXCEPTION_POINTERS ExceptionPointers{};
			DWORD CrashingThreadId = 0;
			char CrashingThreadName[64] = {};
			char Kind[48] = {};
			char Detail[TextCapacity] = {};
			char ExceptionTypeName[TextCapacity] = {};
			char ExceptionMessage[TextCapacity] = {};
			char AssetPath[260] = {};
			uint64_t AssetHandle = 0;
		};

		struct ThreadCrashContext
		{
			char ThreadName[64] = {};
			char AssetPath[260] = {};
			uint64_t AssetHandle = 0;
		};

		thread_local ThreadCrashContext t_Context;

		CrashSnapshot s_Snapshot;
		volatile LONG s_ReportStarted = 0;
		DWORD s_ReportingThreadId = 0;
		CrashReporterSettings s_Settings;
		wchar_t s_LogFilePath[MAX_PATH] = {};
		wchar_t s_MiniDumpDirectory[MAX_PATH] = {};
		bool s_Initialized = false;
		bool s_SymbolsReady = false;
		volatile LONG s_FirstChanceLogCount = 0;
		void* s_VectoredHandler = nullptr;

		// ---------------------------------------------------------------- output

		// Appends straight to the session log with Win32 calls: no heap, no spdlog locks.
		class ReportWriter
		{
		public:
			ReportWriter() = default;
			~ReportWriter()
			{
				if (m_File != INVALID_HANDLE_VALUE)
				{
					FlushFileBuffers(m_File);
					CloseHandle(m_File);
				}
			}

			void Open()
			{
				if (s_LogFilePath[0] != L'\0')
				{
					m_File = CreateFileW(s_LogFilePath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
						nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
				}
			}

			void Line(const char* level, const char* format, ...)
			{
				char message[1024];
				va_list arguments;
				va_start(arguments, format);
				vsnprintf(message, sizeof(message), format, arguments);
				va_end(arguments);

				SYSTEMTIME now;
				GetLocalTime(&now);
				char line[1200];
				const int length = snprintf(line, sizeof(line), "[%04u-%02u-%02u %02u:%02u:%02u.%03u] [%-8s] %s\n",
					now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds, level, message);
				if (length <= 0)
				{
					return;
				}

				const DWORD bytes = static_cast<DWORD>((std::min)(static_cast<size_t>(length), sizeof(line) - 1));
				if (m_File != INVALID_HANDLE_VALUE)
				{
					DWORD written = 0;
					WriteFile(m_File, line, bytes, &written, nullptr);
				}
				OutputDebugStringA(line);
				fwrite(line, 1, bytes, stderr);
			}

			void Flush()
			{
				if (m_File != INVALID_HANDLE_VALUE)
				{
					FlushFileBuffers(m_File);
				}
			}

		private:
			HANDLE m_File = INVALID_HANDLE_VALUE;
		};

		void CopyText(char* destination, size_t capacity, const char* source)
		{
			strncpy_s(destination, capacity, source ? source : "", _TRUNCATE);
		}

		// ---------------------------------------------------------------- C++ exception decoding

		struct PointerToMemberData
		{
			int MemberDisplacement;
			int VirtualBaseDisplacementOffset;
			int VirtualBaseDisplacement;
		};

		struct CatchableTypeRecord
		{
			unsigned Properties;
			int TypeDescriptorRva;
			PointerToMemberData ThisDisplacement;
			int SizeOrOffset;
			int CopyFunctionRva;
		};

		struct CatchableTypeArrayRecord
		{
			int Count;
			int TypeRvas[1];
		};

		struct ThrowInfoRecord
		{
			unsigned Attributes;
			int UnwindFunctionRva;
			int ForwardCompatibilityRva;
			int CatchableTypeArrayRva;
		};

		struct TypeDescriptorRecord
		{
			const void* VTable;
			void* Spare;
			char DecoratedName[1];
		};

		// Names the thrown type and, for std::exception-derived types, reads what(). Guarded because the
		// process state is already suspect.
		void DescribeCppException(const EXCEPTION_RECORD& record, char* typeName, size_t typeNameCapacity, char* message, size_t messageCapacity)
		{
			typeName[0] = '\0';
			message[0] = '\0';
			if (record.NumberParameters < 4)
			{
				return;
			}

			__try
			{
				const uintptr_t object = record.ExceptionInformation[1];
				const auto* throwInfo = reinterpret_cast<const ThrowInfoRecord*>(record.ExceptionInformation[2]);
				const uintptr_t imageBase = record.ExceptionInformation[3];
				if (!throwInfo || !throwInfo->CatchableTypeArrayRva)
				{
					return;
				}

				const auto* types = reinterpret_cast<const CatchableTypeArrayRecord*>(imageBase + throwInfo->CatchableTypeArrayRva);
				for (int index = 0; index < types->Count; ++index)
				{
					const auto* type = reinterpret_cast<const CatchableTypeRecord*>(imageBase + types->TypeRvas[index]);
					const auto* descriptor = reinterpret_cast<const TypeDescriptorRecord*>(imageBase + type->TypeDescriptorRva);

					if (index == 0)
					{
						char undecorated[TextCapacity];
						if (UnDecorateSymbolName(descriptor->DecoratedName + 1, undecorated, sizeof(undecorated), UNDNAME_NO_ARGUMENTS | UNDNAME_32_BIT_DECODE))
						{
							CopyText(typeName, typeNameCapacity, undecorated);
						}
						else
						{
							CopyText(typeName, typeNameCapacity, descriptor->DecoratedName);
						}
					}

					const bool derivesFromStdException = strcmp(descriptor->DecoratedName, ".?AVexception@std@@") == 0;
					if (derivesFromStdException && type->ThisDisplacement.VirtualBaseDisplacementOffset < 0)
					{
						const auto* standardException = reinterpret_cast<const std::exception*>(object + type->ThisDisplacement.MemberDisplacement);
						CopyText(message, messageCapacity, standardException->what());
						return;
					}
				}
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
			}
		}

		const char* DescribeExceptionCode(DWORD code)
		{
			switch (code)
			{
			case EXCEPTION_ACCESS_VIOLATION: return "EXCEPTION_ACCESS_VIOLATION";
			case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "EXCEPTION_ARRAY_BOUNDS_EXCEEDED";
			case EXCEPTION_BREAKPOINT: return "EXCEPTION_BREAKPOINT (failed assertion or __debugbreak)";
			case EXCEPTION_DATATYPE_MISALIGNMENT: return "EXCEPTION_DATATYPE_MISALIGNMENT";
			case EXCEPTION_FLT_DIVIDE_BY_ZERO: return "EXCEPTION_FLT_DIVIDE_BY_ZERO";
			case EXCEPTION_ILLEGAL_INSTRUCTION: return "EXCEPTION_ILLEGAL_INSTRUCTION";
			case EXCEPTION_IN_PAGE_ERROR: return "EXCEPTION_IN_PAGE_ERROR";
			case EXCEPTION_INT_DIVIDE_BY_ZERO: return "EXCEPTION_INT_DIVIDE_BY_ZERO";
			case EXCEPTION_PRIV_INSTRUCTION: return "EXCEPTION_PRIV_INSTRUCTION";
			case EXCEPTION_STACK_OVERFLOW: return "EXCEPTION_STACK_OVERFLOW";
			case CppExceptionCode: return "C++ exception";
			case TerminateCode: return "std::terminate";
			case AbortCode: return "abort";
			case InvalidParameterCode: return "invalid CRT parameter";
			case PureCallCode: return "pure virtual call";
			default: return "unknown exception";
			}
		}

		// ---------------------------------------------------------------- report thread

		void WriteMemoryInformation(ReportWriter& writer)
		{
			PROCESS_MEMORY_COUNTERS_EX counters{};
			counters.cb = sizeof(counters);
			if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters)))
			{
				constexpr double MiB = 1024.0 * 1024.0;
				writer.Line("critical", "  Process memory: working set %.0f MiB (peak %.0f), private %.0f MiB, pagefile peak %.0f MiB",
					counters.WorkingSetSize / MiB, counters.PeakWorkingSetSize / MiB, counters.PrivateUsage / MiB, counters.PeakPagefileUsage / MiB);
			}
			MEMORYSTATUSEX system{};
			system.dwLength = sizeof(system);
			if (GlobalMemoryStatusEx(&system))
			{
				constexpr double GiB = 1024.0 * 1024.0 * 1024.0;
				writer.Line("critical", "  System memory: %.1f of %.1f GiB physical available, %.1f of %.1f GiB commit available",
					system.ullAvailPhys / GiB, system.ullTotalPhys / GiB, system.ullAvailPageFile / GiB, system.ullTotalPageFile / GiB);
			}
		}

		void WriteExceptionSummary(ReportWriter& writer, const CrashSnapshot& snapshot)
		{
			const EXCEPTION_RECORD& record = snapshot.ExceptionRecord;
			writer.Line("critical", "===== CRASH REPORT: %s =====", snapshot.Kind);
			writer.Line("critical", "  Exception: code 0x%08lX %s at address %p", record.ExceptionCode, DescribeExceptionCode(record.ExceptionCode), record.ExceptionAddress);
			if (snapshot.ExceptionTypeName[0] != '\0')
			{
				writer.Line("critical", "  C++ type: %s", snapshot.ExceptionTypeName);
			}
			if (snapshot.ExceptionMessage[0] != '\0')
			{
				writer.Line("critical", "  Message: %s", snapshot.ExceptionMessage);
			}
			if (snapshot.Detail[0] != '\0')
			{
				writer.Line("critical", "  Detail: %s", snapshot.Detail);
			}
			if (record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record.NumberParameters >= 2)
			{
				const char* operation = record.ExceptionInformation[0] == 0 ? "reading" : record.ExceptionInformation[0] == 1 ? "writing" : "executing";
				writer.Line("critical", "  Access violation %s address 0x%016llX", operation, static_cast<unsigned long long>(record.ExceptionInformation[1]));
			}
			writer.Line("critical", "  Thread: %lu '%s'", snapshot.CrashingThreadId, snapshot.CrashingThreadName[0] ? snapshot.CrashingThreadName : "unnamed");
			if (snapshot.AssetHandle != 0 || snapshot.AssetPath[0] != '\0')
			{
				writer.Line("critical", "  Asset in progress: handle %llu, path '%s'", static_cast<unsigned long long>(snapshot.AssetHandle), snapshot.AssetPath);
			}
#ifdef NDEBUG
			writer.Line("critical", "  Build: Release-like (NDEBUG), debugger attached: %s", IsDebuggerPresent() ? "yes" : "no");
#else
			writer.Line("critical", "  Build: Debug-like, debugger attached: %s", IsDebuggerPresent() ? "yes" : "no");
#endif
			writer.Line("critical", "  Session so far: %llu warning(s), %llu error(s)",
				static_cast<unsigned long long>(Log::GetWarningCount()), static_cast<unsigned long long>(Log::GetErrorCount()));
			WriteMemoryInformation(writer);
		}

		// Walks the crashing thread's stack from its saved context. The report thread passes its own thread
		// handle: with an explicit context StackWalk64 only needs it for bookkeeping.
		size_t CaptureFrames(CONTEXT context, DWORD64* frames)
		{
			STACKFRAME64 frame{};
			frame.AddrPC.Offset = context.Rip;
			frame.AddrPC.Mode = AddrModeFlat;
			frame.AddrFrame.Offset = context.Rbp;
			frame.AddrFrame.Mode = AddrModeFlat;
			frame.AddrStack.Offset = context.Rsp;
			frame.AddrStack.Mode = AddrModeFlat;

			size_t count = 0;
			__try
			{
				while (count < MaxFrames &&
					StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), GetCurrentThread(), &frame, &context, nullptr,
						SymFunctionTableAccess64, SymGetModuleBase64, nullptr))
				{
					if (frame.AddrPC.Offset == 0)
					{
						break;
					}
					frames[count++] = frame.AddrPC.Offset;
				}
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
			}
			return count;
		}

		void WriteRawFrames(ReportWriter& writer, const DWORD64* frames, size_t count)
		{
			writer.Line("critical", "  Raw stack (module+offset, for offline symbolization):");
			for (size_t index = 0; index < count; ++index)
			{
				char moduleName[ModuleNameCapacity] = "?";
				DWORD64 offset = frames[index];
				HMODULE module = nullptr;
				if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					reinterpret_cast<LPCSTR>(frames[index]), &module))
				{
					char fullPath[ModuleNameCapacity];
					if (GetModuleFileNameA(module, fullPath, sizeof(fullPath)))
					{
						const char* separator = strrchr(fullPath, '\\');
						CopyText(moduleName, sizeof(moduleName), separator ? separator + 1 : fullPath);
					}
					offset = frames[index] - reinterpret_cast<DWORD64>(module);
				}
				writer.Line("critical", "    #%02zu 0x%016llX %s+0x%llX", index, static_cast<unsigned long long>(frames[index]), moduleName, static_cast<unsigned long long>(offset));
			}
		}

		void WriteSymbolizedFrames(ReportWriter& writer, const DWORD64* frames, size_t count)
		{
			if (!s_SymbolsReady)
			{
				writer.Line("critical", "  Symbolized stack unavailable (DbgHelp was not initialized).");
				return;
			}

			writer.Line("critical", "  Call stack:");
			alignas(SYMBOL_INFO) char symbolStorage[sizeof(SYMBOL_INFO) + 512];
			__try
			{
				SymRefreshModuleList(GetCurrentProcess());
				for (size_t index = 0; index < count; ++index)
				{
					auto* symbol = reinterpret_cast<SYMBOL_INFO*>(symbolStorage);
					memset(symbol, 0, sizeof(SYMBOL_INFO));
					symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
					symbol->MaxNameLen = 511;

					DWORD64 displacement = 0;
					const bool hasSymbol = SymFromAddr(GetCurrentProcess(), frames[index], &displacement, symbol) != FALSE;

					IMAGEHLP_LINE64 line{};
					line.SizeOfStruct = sizeof(line);
					DWORD lineDisplacement = 0;
					const bool hasLine = SymGetLineFromAddr64(GetCurrentProcess(), frames[index], &lineDisplacement, &line) != FALSE;

					if (hasSymbol && hasLine)
					{
						writer.Line("critical", "    #%02zu %s +0x%llX  (%s:%lu)", index, symbol->Name, static_cast<unsigned long long>(displacement), line.FileName, line.LineNumber);
					}
					else if (hasSymbol)
					{
						writer.Line("critical", "    #%02zu %s +0x%llX", index, symbol->Name, static_cast<unsigned long long>(displacement));
					}
					else
					{
						writer.Line("critical", "    #%02zu 0x%016llX (no symbol)", index, static_cast<unsigned long long>(frames[index]));
					}
				}
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				writer.Line("critical", "  Symbolization failed part-way; the raw stack above is complete.");
			}
		}

		void WriteMiniDump(ReportWriter& writer, CrashSnapshot& snapshot)
		{
			if (!s_Settings.WriteMiniDump || s_MiniDumpDirectory[0] == L'\0')
			{
				return;
			}

			SYSTEMTIME now;
			GetLocalTime(&now);
			wchar_t path[MAX_PATH];
			swprintf_s(path, L"%s\\%S-%04u%02u%02u-%02u%02u%02u.dmp", s_MiniDumpDirectory, s_Settings.ApplicationName.c_str(),
				now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);

			HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (file == INVALID_HANDLE_VALUE)
			{
				writer.Line("critical", "  Minidump: cannot create file (error %lu)", GetLastError());
				return;
			}

			MINIDUMP_EXCEPTION_INFORMATION exceptionInformation{};
			exceptionInformation.ThreadId = snapshot.CrashingThreadId;
			exceptionInformation.ExceptionPointers = &snapshot.ExceptionPointers;
			exceptionInformation.ClientPointers = FALSE;

			const MINIDUMP_TYPE type = static_cast<MINIDUMP_TYPE>(MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithThreadInfo |
				MiniDumpWithUnloadedModules | MiniDumpWithHandleData);
			const BOOL written = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file, type, &exceptionInformation, nullptr, nullptr);
			const DWORD error = GetLastError();
			CloseHandle(file);
			if (written)
			{
				writer.Line("critical", "  Minidump: %ls", path);
			}
			else
			{
				writer.Line("critical", "  Minidump: MiniDumpWriteDump failed (error 0x%08lX)", error);
			}
		}

		DWORD WINAPI FlushLogThreadMain(LPVOID)
		{
			Log::Flush();
			return 0;
		}

		// The logger lock may be held by the crashed thread; a helper keeps that from blocking the report.
		void FlushSpdlogWithTimeout(DWORD timeoutMilliseconds)
		{
			HANDLE flushThread = CreateThread(nullptr, 0, FlushLogThreadMain, nullptr, 0, nullptr);
			if (flushThread)
			{
				WaitForSingleObject(flushThread, timeoutMilliseconds);
				CloseHandle(flushThread);
			}
		}

		DWORD WINAPI ReportThreadMain(LPVOID)
		{
			CrashSnapshot& snapshot = s_Snapshot;
			FlushSpdlogWithTimeout(2000);

			ReportWriter writer;
			writer.Open();
			WriteExceptionSummary(writer, snapshot);

			DWORD64 frames[MaxFrames];
			const size_t frameCount = CaptureFrames(snapshot.Context, frames);
			WriteRawFrames(writer, frames, frameCount);
			writer.Flush();
			WriteSymbolizedFrames(writer, frames, frameCount);
			writer.Flush();
			WriteMiniDump(writer, snapshot);
			writer.Line("critical", "===== END OF CRASH REPORT =====");
			writer.Flush();
			return 0;
		}

		// ---------------------------------------------------------------- crash entry points

		void SnapshotCrashingThread(DWORD code, const char* kind, const char* detail)
		{
			CrashSnapshot& snapshot = s_Snapshot;
			snapshot.CrashingThreadId = GetCurrentThreadId();
			CopyText(snapshot.CrashingThreadName, sizeof(snapshot.CrashingThreadName), t_Context.ThreadName);
			CopyText(snapshot.AssetPath, sizeof(snapshot.AssetPath), t_Context.AssetPath);
			snapshot.AssetHandle = t_Context.AssetHandle;
			CopyText(snapshot.Kind, sizeof(snapshot.Kind), kind);
			CopyText(snapshot.Detail, sizeof(snapshot.Detail), detail);
			if (snapshot.ExceptionRecord.ExceptionCode == 0)
			{
				snapshot.ExceptionRecord.ExceptionCode = code;
			}
			snapshot.ExceptionPointers.ExceptionRecord = &snapshot.ExceptionRecord;
			snapshot.ExceptionPointers.ContextRecord = &snapshot.Context;
		}

		// Runs the report on its own thread and stack and waits for it, so a stack overflow on the crashing
		// thread cannot stop the report.
		void RunReport()
		{
			HANDLE reportThread = CreateThread(nullptr, 1024 * 1024, ReportThreadMain, nullptr, 0, nullptr);
			if (reportThread)
			{
				WaitForSingleObject(reportThread, 20000);
				CloseHandle(reportThread);
			}
			else
			{
				ReportThreadMain(nullptr);
			}
		}

		// Only the first crash in the process reports; a second thread crashing meanwhile just parks.
		bool BeginReport()
		{
			if (!s_Initialized)
			{
				return false;
			}
			if (InterlockedCompareExchange(&s_ReportStarted, 1, 0) != 0)
			{
				if (s_ReportingThreadId != GetCurrentThreadId())
				{
					Sleep(INFINITE);
				}
				return false;
			}
			s_ReportingThreadId = GetCurrentThreadId();
			return true;
		}

		LONG WINAPI UnhandledExceptionHandler(EXCEPTION_POINTERS* exception)
		{
			if (!BeginReport())
			{
				return EXCEPTION_CONTINUE_SEARCH;
			}

			s_Snapshot.ExceptionRecord = *exception->ExceptionRecord;
			s_Snapshot.Context = *exception->ContextRecord;
			if (exception->ExceptionRecord->ExceptionCode == CppExceptionCode)
			{
				DescribeCppException(*exception->ExceptionRecord, s_Snapshot.ExceptionTypeName, sizeof(s_Snapshot.ExceptionTypeName),
					s_Snapshot.ExceptionMessage, sizeof(s_Snapshot.ExceptionMessage));
			}
			SnapshotCrashingThread(exception->ExceptionRecord->ExceptionCode, "unhandled exception", "");
			RunReport();
			return EXCEPTION_CONTINUE_SEARCH;
		}

		[[noreturn]] void ReportAndTerminate(DWORD code, const char* kind, const char* detail)
		{
			if (BeginReport())
			{
				RtlCaptureContext(&s_Snapshot.Context);
				s_Snapshot.ExceptionRecord.ExceptionCode = code;
				s_Snapshot.ExceptionRecord.ExceptionAddress = reinterpret_cast<PVOID>(s_Snapshot.Context.Rip);

				// std::terminate from an uncaught exception leaves that exception current; rethrowing it names its type.
				if (code == TerminateCode)
				{
					if (const std::exception_ptr pending = std::current_exception())
					{
						try
						{
							std::rethrow_exception(pending);
						}
						catch (const std::exception& error)
						{
							CopyText(s_Snapshot.ExceptionTypeName, sizeof(s_Snapshot.ExceptionTypeName), typeid(error).name());
							CopyText(s_Snapshot.ExceptionMessage, sizeof(s_Snapshot.ExceptionMessage), error.what());
						}
						catch (...)
						{
							CopyText(s_Snapshot.ExceptionTypeName, sizeof(s_Snapshot.ExceptionTypeName), "non-std exception");
						}
					}
				}
				SnapshotCrashingThread(code, kind, detail);
				RunReport();
			}
			TerminateProcess(GetCurrentProcess(), 3);
			for (;;)
			{
				Sleep(1000);
			}
		}

		void TerminateHandler()
		{
			ReportAndTerminate(TerminateCode, "std::terminate", "");
		}

		void AbortSignalHandler(int)
		{
			ReportAndTerminate(AbortCode, "abort", "");
		}

		void InvalidParameterHandler(const wchar_t* expression, const wchar_t* function, const wchar_t* file, unsigned int line, uintptr_t)
		{
			char detail[TextCapacity];
			snprintf(detail, sizeof(detail), "%ls in %ls (%ls:%u)", expression ? expression : L"?", function ? function : L"?", file ? file : L"?", line);
			ReportAndTerminate(InvalidParameterCode, "invalid CRT parameter", detail);
		}

		void PureCallHandler()
		{
			ReportAndTerminate(PureCallCode, "pure virtual call", "");
		}

		// Only installed under a debugger, where the unhandled-exception filter never runs because the
		// debugger takes the exception first. Writes one short line per exception and never stops it.
		LONG WINAPI FirstChanceExceptionLogger(EXCEPTION_POINTERS* exception)
		{
			const DWORD code = exception->ExceptionRecord->ExceptionCode;
			const bool interesting = code == CppExceptionCode || code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_STACK_OVERFLOW ||
				code == EXCEPTION_ILLEGAL_INSTRUCTION || code == EXCEPTION_INT_DIVIDE_BY_ZERO || code == EXCEPTION_IN_PAGE_ERROR;
			if (!interesting || InterlockedIncrement(&s_FirstChanceLogCount) > MaxFirstChanceLogs)
			{
				return EXCEPTION_CONTINUE_SEARCH;
			}

			char typeName[TextCapacity];
			char message[TextCapacity];
			typeName[0] = message[0] = '\0';
			if (code == CppExceptionCode)
			{
				DescribeCppException(*exception->ExceptionRecord, typeName, sizeof(typeName), message, sizeof(message));
			}

			ReportWriter writer;
			writer.Open();
			writer.Line("warning", "[CrashReporter] First-chance %s%s%s%s%s on thread %lu '%s'%s%s",
				DescribeExceptionCode(code), typeName[0] ? ": " : "", typeName, message[0] ? " - " : "", message,
				GetCurrentThreadId(), t_Context.ThreadName[0] ? t_Context.ThreadName : "unnamed",
				t_Context.AssetPath[0] ? ", asset " : "", t_Context.AssetPath);
			return EXCEPTION_CONTINUE_SEARCH;
		}

		struct DumpEntry
		{
			wchar_t Name[MAX_PATH];
			FILETIME Written;
		};

		// Leaves room for one new dump so the folder never exceeds `keep` files.
		void PruneMiniDumps(const wchar_t* directory, uint32_t keep)
		{
			wchar_t pattern[MAX_PATH];
			swprintf_s(pattern, L"%s\\*.dmp", directory);
			std::vector<DumpEntry> entries;
			WIN32_FIND_DATAW data;
			HANDLE find = FindFirstFileW(pattern, &data);
			if (find == INVALID_HANDLE_VALUE)
			{
				return;
			}
			do
			{
				DumpEntry entry{};
				wcscpy_s(entry.Name, data.cFileName);
				entry.Written = data.ftLastWriteTime;
				entries.push_back(entry);
			} while (FindNextFileW(find, &data));
			FindClose(find);

			std::sort(entries.begin(), entries.end(), [](const DumpEntry& a, const DumpEntry& b) { return CompareFileTime(&a.Written, &b.Written) > 0; });
			for (size_t index = keep > 0 ? keep - 1 : 0; index < entries.size(); ++index)
			{
				wchar_t path[MAX_PATH];
				swprintf_s(path, L"%s\\%s", directory, entries[index].Name);
				DeleteFileW(path);
			}
		}

		using SetThreadDescriptionFunction = HRESULT(WINAPI*)(HANDLE, PCWSTR);
	}
#endif

	void CrashReporter::Init(const CrashReporterSettings& settings)
	{
#ifdef _WIN32
		if (s_Initialized)
		{
			return;
		}

		s_Settings = settings;

		const std::filesystem::path& logFile = Log::GetCurrentLogFilePath();
		if (!logFile.empty())
		{
			wcsncpy_s(s_LogFilePath, logFile.wstring().c_str(), _TRUNCATE);
		}

		if (settings.WriteMiniDump && !settings.Directory.empty())
		{
			const std::filesystem::path dumpDirectory = settings.Directory / "crash";
			std::error_code error;
			std::filesystem::create_directories(dumpDirectory, error);
			wcsncpy_s(s_MiniDumpDirectory, dumpDirectory.wstring().c_str(), _TRUNCATE);
			PruneMiniDumps(s_MiniDumpDirectory, settings.MaxMiniDumps);
		}

		// Deferred loading keeps this cheap; symbols are read only when a crash report asks for them.
		SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS);
		s_SymbolsReady = SymInitialize(GetCurrentProcess(), nullptr, TRUE) != FALSE;

		s_Initialized = true;
		SetUnhandledExceptionFilter(UnhandledExceptionHandler);
		std::set_terminate(TerminateHandler);
		signal(SIGABRT, AbortSignalHandler);
		_set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
		_set_invalid_parameter_handler(InvalidParameterHandler);
		_set_purecall_handler(PureCallHandler);

		if (IsDebuggerPresent())
		{
			s_VectoredHandler = AddVectoredExceptionHandler(1, FirstChanceExceptionLogger);
		}

		NV_CORE_INFO("Crash reporter active (symbols: {0}, minidumps: {1}, debugger attached: {2})",
			s_SymbolsReady ? "ready" : "unavailable", settings.WriteMiniDump ? "on" : "off", IsDebuggerPresent() ? "yes" : "no");
#else
		(void)settings;
#endif
	}

	void CrashReporter::SetCurrentThreadName(const char* name)
	{
#ifdef _WIN32
		CopyText(t_Context.ThreadName, sizeof(t_Context.ThreadName), name);
		static const auto setThreadDescription = reinterpret_cast<SetThreadDescriptionFunction>(
			GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"));
		if (setThreadDescription && name)
		{
			wchar_t wideName[64];
			MultiByteToWideChar(CP_UTF8, 0, name, -1, wideName, 64);
			setThreadDescription(GetCurrentThread(), wideName);
		}
#else
		(void)name;
#endif
	}

	CrashReporter::ScopedAssetContext::ScopedAssetContext(uint64_t assetHandle, const std::string& assetPath)
	{
#ifdef _WIN32
		m_PreviousHandle = t_Context.AssetHandle;
		CopyText(m_PreviousPath, sizeof(m_PreviousPath), t_Context.AssetPath);
		t_Context.AssetHandle = assetHandle;
		CopyText(t_Context.AssetPath, sizeof(t_Context.AssetPath), assetPath.c_str());
#else
		(void)assetHandle;
		(void)assetPath;
#endif
	}

	CrashReporter::ScopedAssetContext::~ScopedAssetContext()
	{
#ifdef _WIN32
		t_Context.AssetHandle = m_PreviousHandle;
		CopyText(t_Context.AssetPath, sizeof(t_Context.AssetPath), m_PreviousPath);
#endif
	}

	void ReportAssertionFailure(const char* condition, const char* message, const char* file, int line)
	{
		if (Log::GetCoreLogger())
		{
			NV_CORE_CRITICAL("Assertion failed: ({0}) {1} at {2}:{3}", condition, message ? message : "", file, line);
			Log::Flush();
		}
	}

	void ReportAssertionFailure(const char* condition, const std::string& message, const char* file, int line)
	{
		ReportAssertionFailure(condition, message.c_str(), file, line);
	}
}
