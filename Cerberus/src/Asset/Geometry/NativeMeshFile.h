#pragma once
#include "Asset/Geometry/ProcessedMeshGeometry.h"

#include <filesystem>

namespace cerberus
{
	class MeshSource;

	// Flat binary container for one fully processed MeshSource. It is the persistent form of geometry whose
	// original source file is not part of the project (e.g. every prototype and mesh of an imported USD scene),
	// so a saved scene reloads without repeating the import. Material references are not stored here; they
	// stay in the MeshSource's .meta file.
	namespace NativeMeshFile
	{
		constexpr uint32_t Magic = 0x48534D43; // "CMSH"
		constexpr uint32_t Version = 1;

		// Native geometry files use this extension; the registry maps it to AssetType::MeshSource.
		bool IsNativeMeshPath(const std::filesystem::path& path);

		// Writes to a temporary file and renames it, so a crash never leaves a file a later load would trust.
		bool Write(const std::filesystem::path& absolutePath, const MeshSource& meshSource);

		// Fills every field except Materials, which is resized to the stored material slot count.
		// On failure returns false and describes the reason in errorMessage.
		bool Read(const std::filesystem::path& absolutePath, ProcessedMeshGeometry& geometry, std::string& errorMessage);
	}
}
