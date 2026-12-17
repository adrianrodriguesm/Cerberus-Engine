// Offline reconciliation of duplicate asset identities.
//
// Several AssetHandles can point at one physical file (registered once as a relative and once as an
// absolute path). This tool groups registry rows by canonical path, picks one surviving handle per
// group (the most referenced), repoints every serialized reference to it and removes the retired rows.
//
// Dry-run is the default and never writes to the project. --apply backs up every file it touches
// first, rewrites text in place (only the numeric handle on recognised reference lines), and then
// re-scans to validate the result. See README.md.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace
{
	using Handle = uint64_t;

	// Serialized keys whose numeric value is an AssetHandle. Anything else (entity IDs, counts) is untouched.
	const std::set<std::string> HandleKeys = {
		"AlbedoMapHandle", "NormalMapHandle", "MetalnessMapHandle", "RoughnessMapHandle",
		"EmissiveMapHandle", "OpacityMapHandle", "MaterialHandle", "AssetHandle", "MeshSource",
	};
	const std::set<std::string> TextExtensions = { ".cmaterial", ".cscene", ".cmesh", ".meta" };
	const std::string BinaryBatchExtension = ".cinstances";
	constexpr uint32_t InstanceBatchMagic = 0x42414943;

	struct Options
	{
		fs::path ProjectRoot;
		fs::path ReportPath = "asset-identity-migration-report.txt";
		fs::path BackupRoot;
		bool Apply = false;
		bool ResolveTiesByLowestHandle = false;
	};

	struct RegistryEntry
	{
		Handle Id = 0;
		std::string FilePath;
		std::string Type;
		size_t FirstLine = 0; // block [FirstLine, EndLine) in the registry text
		size_t EndLine = 0;
	};

	struct Reference
	{
		fs::path File;
		size_t Line = 0; // text files only
		bool Binary = false;
		Handle Target = 0;
		std::string Key;
	};

	std::vector<std::string> SplitLinesKeepEndings(const std::string& text)
	{
		std::vector<std::string> lines;
		size_t start = 0;
		while (start < text.size())
		{
			size_t end = text.find('\n', start);
			end = end == std::string::npos ? text.size() : end + 1;
			lines.push_back(text.substr(start, end - start));
			start = end;
		}
		return lines;
	}

	bool ReadFile(const fs::path& path, std::string& out)
	{
		std::ifstream stream(path, std::ios::binary);
		if (!stream)
		{
			return false;
		}
		std::ostringstream buffer;
		buffer << stream.rdbuf();
		out = buffer.str();
		return true;
	}

	bool WriteFileAtomically(const fs::path& path, const std::string& content)
	{
		const fs::path temporary = path.string() + ".migrate.tmp";
		{
			std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
			if (!stream)
			{
				return false;
			}
			stream.write(content.data(), static_cast<std::streamsize>(content.size()));
			if (!stream.good())
			{
				return false;
			}
		}
		std::error_code error;
		fs::rename(temporary, path, error);
		if (error)
		{
			fs::remove(path, error);
			error.clear();
			fs::rename(temporary, path, error);
		}
		return !error;
	}

	std::string Trim(const std::string& value)
	{
		const size_t first = value.find_first_not_of(" \t\r\n");
		if (first == std::string::npos)
		{
			return {};
		}
		return value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
	}

	// Parses "<indent>[- ]Key: <digits>" and returns false for anything else.
	bool ParseHandleLine(const std::string& line, std::string& key, Handle& value, size_t& valueBegin, size_t& valueEnd)
	{
		size_t cursor = line.find_first_not_of(" \t");
		if (cursor == std::string::npos)
		{
			return false;
		}
		if (line[cursor] == '-')
		{
			cursor = line.find_first_not_of(" \t", cursor + 1);
			if (cursor == std::string::npos)
			{
				return false;
			}
		}
		const size_t colon = line.find(':', cursor);
		if (colon == std::string::npos)
		{
			return false;
		}
		key = line.substr(cursor, colon - cursor);
		size_t digitsBegin = line.find_first_not_of(" \t", colon + 1);
		if (digitsBegin == std::string::npos)
		{
			return false;
		}
		size_t digitsEnd = digitsBegin;
		while (digitsEnd < line.size() && line[digitsEnd] >= '0' && line[digitsEnd] <= '9')
		{
			++digitsEnd;
		}
		if (digitsEnd == digitsBegin || Trim(line.substr(digitsEnd)).size() != 0)
		{
			return false;
		}
		try
		{
			value = std::stoull(line.substr(digitsBegin, digitsEnd - digitsBegin));
		}
		catch (...)
		{
			return false;
		}
		valueBegin = digitsBegin;
		valueEnd = digitsEnd;
		return true;
	}

	std::wstring IdentityKey(const fs::path& absolute)
	{
		std::wstring key = absolute.make_preferred().wstring();
		for (wchar_t& character : key)
		{
			character = static_cast<wchar_t>(std::towlower(character));
		}
		return key;
	}

	fs::path Canonical(const fs::path& projectRoot, const std::string& storedPath)
	{
		fs::path path(storedPath);
		if (!path.is_absolute())
		{
			path = projectRoot / path;
		}
		std::error_code error;
		fs::path canonical = fs::weakly_canonical(path, error);
		return error ? path.lexically_normal() : canonical;
	}

	std::string Timestamp()
	{
		const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
		std::tm local{};
		localtime_s(&local, &now);
		char buffer[32];
		std::strftime(buffer, sizeof(buffer), "%Y%m%d-%H%M%S", &local);
		return buffer;
	}

	struct Scan
	{
		std::vector<RegistryEntry> Entries;
		std::vector<std::string> RegistryLines;
		std::vector<Reference> References;
		std::vector<fs::path> UnreadableFiles;
	};

	bool ScanProject(const fs::path& projectRoot, Scan& scan)
	{
		const fs::path registryPath = projectRoot / "Resources" / "AssetRegistry.cregistry";
		std::string registryText;
		if (!ReadFile(registryPath, registryText))
		{
			std::cerr << "Cannot read " << registryPath << "\n";
			return false;
		}

		scan.RegistryLines = SplitLinesKeepEndings(registryText);
		for (size_t i = 0; i < scan.RegistryLines.size(); ++i)
		{
			std::string key;
			Handle value = 0;
			size_t begin = 0, end = 0;
			if (ParseHandleLine(scan.RegistryLines[i], key, value, begin, end) && key == "Handle")
			{
				if (!scan.Entries.empty())
				{
					scan.Entries.back().EndLine = i;
				}
				RegistryEntry entry;
				entry.Id = value;
				entry.FirstLine = i;
				scan.Entries.push_back(entry);
			}
			else if (!scan.Entries.empty())
			{
				const std::string trimmed = Trim(scan.RegistryLines[i]);
				if (trimmed.rfind("FilePath:", 0) == 0)
				{
					scan.Entries.back().FilePath = Trim(trimmed.substr(9));
				}
				else if (trimmed.rfind("Type:", 0) == 0)
				{
					scan.Entries.back().Type = Trim(trimmed.substr(5));
				}
			}
		}
		if (!scan.Entries.empty())
		{
			scan.Entries.back().EndLine = scan.RegistryLines.size();
		}

		std::error_code error;
		for (fs::recursive_directory_iterator it(projectRoot / "Resources", fs::directory_options::skip_permission_denied, error), end;
			it != end && !error; it.increment(error))
		{
			if (!it->is_regular_file())
			{
				continue;
			}
			const fs::path path = it->path();
			if (path == registryPath)
			{
				continue;
			}
			std::string extension = path.extension().string();
			std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

			if (TextExtensions.count(extension))
			{
				std::string text;
				if (!ReadFile(path, text))
				{
					scan.UnreadableFiles.push_back(path);
					continue;
				}
				const std::vector<std::string> lines = SplitLinesKeepEndings(text);
				for (size_t i = 0; i < lines.size(); ++i)
				{
					std::string key;
					Handle value = 0;
					size_t begin = 0, endColumn = 0;
					if (ParseHandleLine(lines[i], key, value, begin, endColumn) && HandleKeys.count(key) && value != 0)
					{
						scan.References.push_back({ path, i, false, value, key });
					}
				}
			}
			else if (extension == BinaryBatchExtension)
			{
				std::string bytes;
				if (!ReadFile(path, bytes) || bytes.size() < 16)
				{
					scan.UnreadableFiles.push_back(path);
					continue;
				}
				uint32_t magic = 0;
				uint64_t meshHandle = 0;
				std::memcpy(&magic, bytes.data(), sizeof(magic));
				std::memcpy(&meshHandle, bytes.data() + 8, sizeof(meshHandle));
				if (magic == InstanceBatchMagic && meshHandle != 0)
				{
					scan.References.push_back({ path, 0, true, meshHandle, "MeshHandle" });
				}
			}
		}
		return true;
	}

	struct Group
	{
		std::string StoragePath;
		std::vector<Handle> Handles;
		std::map<Handle, size_t> ReferenceCounts;
		Handle Survivor = 0;
		std::string Conflict; // non-empty: not merged automatically
	};

	int Run(const Options& options)
	{
		Scan scan;
		if (!ScanProject(options.ProjectRoot, scan))
		{
			return 2;
		}

		std::unordered_map<Handle, const RegistryEntry*> entryByHandle;
		std::map<std::wstring, std::vector<const RegistryEntry*>> byIdentity;
		for (const RegistryEntry& entry : scan.Entries)
		{
			entryByHandle[entry.Id] = &entry;
			byIdentity[IdentityKey(Canonical(options.ProjectRoot, entry.FilePath))].push_back(&entry);
		}

		std::map<Handle, size_t> referenceCount;
		std::set<Handle> orphanedTargets;
		for (const Reference& reference : scan.References)
		{
			++referenceCount[reference.Target];
			if (!entryByHandle.count(reference.Target))
			{
				orphanedTargets.insert(reference.Target);
			}
		}

		std::vector<Group> groups;
		for (auto& [identity, members] : byIdentity)
		{
			if (members.size() < 2)
			{
				continue;
			}
			Group group;
			group.StoragePath = members.front()->FilePath;
			std::set<std::string> types;
			for (const RegistryEntry* member : members)
			{
				group.Handles.push_back(member->Id);
				group.ReferenceCounts[member->Id] = referenceCount.count(member->Id) ? referenceCount[member->Id] : 0;
				types.insert(member->Type);
			}
			std::sort(group.Handles.begin(), group.Handles.end());

			if (types.size() > 1)
			{
				group.Conflict = "members have different asset types";
			}
			else
			{
				size_t best = 0;
				for (Handle handle : group.Handles)
				{
					best = std::max(best, group.ReferenceCounts[handle]);
				}
				std::vector<Handle> leaders;
				for (Handle handle : group.Handles)
				{
					if (group.ReferenceCounts[handle] == best)
					{
						leaders.push_back(handle);
					}
				}
				if (leaders.size() == 1 || (options.ResolveTiesByLowestHandle && !leaders.empty()))
				{
					group.Survivor = leaders.front();
				}
				else
				{
					group.Conflict = "reference counts tie between " + std::to_string(leaders.size()) + " handles";
				}
			}
			groups.push_back(std::move(group));
		}

		std::unordered_map<Handle, Handle> remap;
		size_t mergedGroups = 0, conflictGroups = 0;
		for (const Group& group : groups)
		{
			if (!group.Conflict.empty())
			{
				++conflictGroups;
				continue;
			}
			++mergedGroups;
			for (Handle handle : group.Handles)
			{
				if (handle != group.Survivor)
				{
					remap[handle] = group.Survivor;
				}
			}
		}

		std::map<fs::path, size_t> filesToRewrite;
		for (const Reference& reference : scan.References)
		{
			if (remap.count(reference.Target))
			{
				++filesToRewrite[reference.File];
			}
		}

		std::ostringstream report;
		report << "Asset identity migration report (" << (options.Apply ? "APPLY" : "DRY RUN") << ")\n";
		report << "Project root: " << options.ProjectRoot.string() << "\n";
		report << "Registry entries: " << scan.Entries.size() << "\n";
		report << "Serialized handle references scanned: " << scan.References.size() << "\n";
		report << "Duplicate groups: " << groups.size() << " (mergeable " << mergedGroups << ", conflicts " << conflictGroups << ")\n";
		report << "Handles to retire: " << remap.size() << "\n";
		report << "Files to rewrite: " << filesToRewrite.size() << "\n";
		report << "References to unknown handles (not touched here): " << orphanedTargets.size() << " distinct handle(s)\n";
		if (!scan.UnreadableFiles.empty())
		{
			report << "Unreadable files skipped: " << scan.UnreadableFiles.size() << "\n";
		}

		report << "\n== Duplicate groups ==\n";
		for (const Group& group : groups)
		{
			report << "\n" << group.StoragePath << "\n";
			for (Handle handle : group.Handles)
			{
				report << "  " << handle << "  refs=" << group.ReferenceCounts.at(handle)
					<< (handle == group.Survivor ? "  SURVIVOR" : (group.Conflict.empty() ? "  retire" : "")) << "\n";
			}
			if (!group.Conflict.empty())
			{
				report << "  CONFLICT: " << group.Conflict << " -- left untouched\n";
			}
		}

		report << "\n== Files to rewrite ==\n";
		for (const auto& [file, count] : filesToRewrite)
		{
			report << "  " << fs::relative(file, options.ProjectRoot).string() << "  (" << count << " reference(s))\n";
		}

		report << "\n== Orphaned handles (referenced but absent from the registry) ==\n";
		for (Handle handle : orphanedTargets)
		{
			report << "  " << handle << "  refs=" << referenceCount[handle] << "\n";
		}

		if (!options.Apply)
		{
			report << "\nDry run: nothing was written. Re-run with --apply to rewrite.\n";
			const std::string text = report.str();
			std::cout << text;
			std::ofstream(options.ReportPath) << text;
			return conflictGroups > 0 ? 3 : 0;
		}

		// --- apply ---
		const fs::path backupRoot = (options.BackupRoot.empty() ? options.ProjectRoot / "Backups" / ("asset-identity-" + Timestamp()) : options.BackupRoot);
		std::error_code error;
		fs::create_directories(backupRoot, error);
		if (error)
		{
			std::cerr << "Cannot create backup directory " << backupRoot << ": " << error.message() << "\n";
			return 4;
		}

		const fs::path registryPath = options.ProjectRoot / "Resources" / "AssetRegistry.cregistry";
		std::vector<fs::path> touched = { registryPath };
		for (const auto& [file, count] : filesToRewrite)
		{
			touched.push_back(file);
		}
		for (const fs::path& file : touched)
		{
			const fs::path destination = backupRoot / fs::relative(file, options.ProjectRoot);
			fs::create_directories(destination.parent_path(), error);
			fs::copy_file(file, destination, fs::copy_options::overwrite_existing, error);
			if (error)
			{
				std::cerr << "Backup failed for " << file << ": " << error.message() << "; aborting before any write\n";
				return 4;
			}
		}
		report << "\nBackup written to " << backupRoot.string() << "\n";

		std::map<fs::path, std::vector<const Reference*>> referencesByFile;
		for (const Reference& reference : scan.References)
		{
			if (remap.count(reference.Target))
			{
				referencesByFile[reference.File].push_back(&reference);
			}
		}

		for (const auto& [file, references] : referencesByFile)
		{
			std::string content;
			if (!ReadFile(file, content))
			{
				std::cerr << "Cannot re-read " << file << "; aborting (backup is intact)\n";
				return 5;
			}

			if (references.front()->Binary)
			{
				const uint64_t survivor = remap[references.front()->Target];
				std::memcpy(content.data() + 8, &survivor, sizeof(survivor));
			}
			else
			{
				std::vector<std::string> lines = SplitLinesKeepEndings(content);
				for (const Reference* reference : references)
				{
					std::string key;
					Handle value = 0;
					size_t begin = 0, end = 0;
					if (!ParseHandleLine(lines[reference->Line], key, value, begin, end) || value != reference->Target)
					{
						std::cerr << "File changed since the scan: " << file << "; aborting (backup is intact)\n";
						return 5;
					}
					lines[reference->Line].replace(begin, end - begin, std::to_string(remap[value]));
				}
				content.clear();
				for (const std::string& line : lines)
				{
					content += line;
				}
			}
			if (!WriteFileAtomically(file, content))
			{
				std::cerr << "Write failed for " << file << "; restore from " << backupRoot << "\n";
				return 5;
			}
		}

		std::set<size_t> removedLines;
		for (const RegistryEntry& entry : scan.Entries)
		{
			if (remap.count(entry.Id))
			{
				for (size_t line = entry.FirstLine; line < entry.EndLine; ++line)
				{
					removedLines.insert(line);
				}
			}
		}
		std::string registryContent;
		for (size_t i = 0; i < scan.RegistryLines.size(); ++i)
		{
			if (!removedLines.count(i))
			{
				registryContent += scan.RegistryLines[i];
			}
		}
		if (!WriteFileAtomically(registryPath, registryContent))
		{
			std::cerr << "Registry write failed; restore from " << backupRoot << "\n";
			return 5;
		}

		// --- validate ---
		Scan after;
		if (!ScanProject(options.ProjectRoot, after))
		{
			return 6;
		}
		std::set<Handle> registryHandles;
		for (const RegistryEntry& entry : after.Entries)
		{
			registryHandles.insert(entry.Id);
		}
		size_t staleReferences = 0, newOrphans = 0;
		for (const Reference& reference : after.References)
		{
			if (remap.count(reference.Target))
			{
				++staleReferences;
			}
			else if (!registryHandles.count(reference.Target) && !orphanedTargets.count(reference.Target))
			{
				++newOrphans;
			}
		}
		report << "\n== Validation ==\n";
		report << "Registry entries after: " << after.Entries.size() << " (expected " << scan.Entries.size() - remap.size() << ")\n";
		report << "References still pointing at retired handles: " << staleReferences << " (expected 0)\n";
		report << "New orphaned references introduced: " << newOrphans << " (expected 0)\n";
		const bool valid = staleReferences == 0 && newOrphans == 0 && after.Entries.size() == scan.Entries.size() - remap.size();
		report << (valid ? "VALID\n" : "VALIDATION FAILED -- restore from the backup\n");

		const std::string text = report.str();
		std::cout << text;
		std::ofstream(options.ReportPath) << text;
		return valid ? 0 : 6;
	}
}

int main(int argc, char** argv)
{
	Options options;
	for (int i = 1; i < argc; ++i)
	{
		const std::string argument = argv[i];
		if (argument == "--project-root" && i + 1 < argc)
		{
			options.ProjectRoot = argv[++i];
		}
		else if (argument == "--report" && i + 1 < argc)
		{
			options.ReportPath = argv[++i];
		}
		else if (argument == "--backup-dir" && i + 1 < argc)
		{
			options.BackupRoot = argv[++i];
		}
		else if (argument == "--apply")
		{
			options.Apply = true;
		}
		else if (argument == "--resolve-ties-lowest-handle")
		{
			options.ResolveTiesByLowestHandle = true;
		}
		else
		{
			std::cerr << "Unknown or incomplete argument: " << argument << "\n";
			return 1;
		}
	}

	if (options.ProjectRoot.empty())
	{
		std::cerr << "Usage: asset-identity-migrate --project-root <Cerberus-Editor dir> [--report <file>] "
			"[--apply] [--backup-dir <dir>] [--resolve-ties-lowest-handle]\n";
		return 1;
	}
	std::error_code error;
	options.ProjectRoot = fs::weakly_canonical(options.ProjectRoot, error);
	return Run(options);
}
