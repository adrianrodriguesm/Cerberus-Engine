# Logging

`Log` (`Cerberus/src/Core/Log.cpp`) wraps one spdlog logger (`NV_CORE_*` macros) with these sinks:

| Sink | When | Pattern |
|---|---|---|
| Console (stdout, coloured) | always | `[HH:MM:SS] ENGINE: message` |
| Visual Studio Output window (`OutputDebugString`) | only when a debugger is attached at startup | `[HH:MM:SS] [level] message` |
| `<ProjectRoot>/Logs/<LogName>-latest.log` | after `FileSystem::Init` in `Application` | `[YYYY-MM-DD HH:MM:SS.mmm] [level   ] message` |
| Severity counter | always | counts warnings/errors for the session summary |

`LogName` comes from `ApplicationSpecification` (`Cerberus-Editor`, `Cerberus-Runtime`), so the two never share a file.

## Files

| Path | Content |
|---|---|
| `Logs/Cerberus-Editor-latest.log` | current editor session (always this name; read this one) |
| `Logs/Cerberus-Editor-latest.1.log`, `.2.log` | rolled-over parts of the current session when it exceeds 32 MiB |
| `Logs/archive/Cerberus-Editor-<yyyymmdd-hhmmss>.log` | previous sessions, named by their last write time |

Limits (`LogFileSettings`): 32 MiB per session file, 3 files per session, 30 archived files, 256 MiB of archive in total; the oldest are deleted first, for all applications together. `Logs/` is git-ignored.

## Durability

Warnings and above are flushed immediately; everything else within one second (`spdlog::flush_every`). An unhandled exception writes a critical entry and flushes before the process dies. `Log::Shutdown()` writes `Session ended: N warning(s), M error(s)`.
A `CORE_ASSERT` break is not intercepted: up to one second of info-level lines may be missing after one.

## Aggregate diagnostics (one line per event, never per entity)

| Line prefix | Source |
|---|---|
| `[Scene] '<name>' deserialized: ...` / `references handles missing from the asset registry` | `SceneSerializer::TryToLoadData` |
| `[Scene] Render registration: ...` / `could not be reconstructed` | `Scene` render submission |
| `[AssetManager] ... duplicate handles` | `AssetMemoryDiagnostics::LogDuplicateIdentities` |
| `[MeshSource] Cannot load native geometry` / `material slot(s) unresolved` | `MeshSourceSerializer` |

Quick triage for developers and agents: search the latest log for `] [error` and `] [warning`, then for `[Scene]`.

## Crash reports

`CrashReporter` (`Cerberus/src/Core/CrashReporter.*`) is initialised right after the log file is attached. On a fatal event it appends a report to the same session log, then writes a minidump to `Logs/crash/<App>-<timestamp>.dmp` (newest 3 kept, `CrashReporterSettings`).

| Trigger | Hook | Stack origin |
|---|---|---|
| SEH exception (access violation, stack overflow, `__debugbreak` from `CORE_ASSERT` without a debugger) | `SetUnhandledExceptionFilter` | the exception's own `CONTEXT` |
| Uncaught C++ exception | `std::set_terminate` (the filter never sees it) | live stack at the terminate call; MSVC has not unwound yet, so the throwing frames are still on it |
| `abort()`, invalid CRT parameter, pure virtual call | `SIGABRT`, `_set_invalid_parameter_handler`, `_set_purecall_handler` | live stack |
| Failed `CORE_ASSERT` | logs condition, message, file and line first, then breaks | n/a |

Report contents: exception code and name, C++ type and `what()` (decoded from the throw info, or via `std::current_exception` for terminate), access-violation operation and address, thread id and name (`CrashReporter::SetCurrentThreadName`), the asset handle and path being loaded or serialized on that thread (`CrashReporter::ScopedAssetContext`, set in `AssetImporter`), build kind, debugger state, warning/error counts, process and system memory, a raw `module+offset` stack, and a DbgHelp-symbolized stack with function, file and line when the PDB is next to the executable.

Safety measures: the report is built on a dedicated thread with its own stack (stack overflows still report), written with `CreateFile`/`WriteFile` into static buffers instead of spdlog, spdlog is flushed first by a helper thread with a 2 s timeout (a logger lock held by the crashed thread cannot block the report), the raw stack is written and flushed before symbolization, symbolization and decoding are SEH-guarded, only the first crash reports and other crashing threads park, and the process ends with `TerminateProcess` after a report from terminate or abort.

With a debugger attached the unhandled-exception filter never runs, because the debugger takes the exception first. In that case a vectored handler writes one `[CrashReporter] First-chance ...` warning line (type, message, thread, asset) for C++ exceptions and fatal SEH codes, capped at 50 per session, so the log still records what Visual Studio stopped on. It does not alter exception flow.

Limits: a heap-corrupting crash may prevent symbolization (the raw stack and minidump still help); crashes before `Application` attaches the log file are not covered.
