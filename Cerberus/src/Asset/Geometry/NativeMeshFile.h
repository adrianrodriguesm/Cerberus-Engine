#pragma once
#include "Asset/Geometry/ProcessedMeshGeometry.h"

#include <filesystem>
#include <iosfwd>
#include <span>

namespace cerberus
{
	struct ImportedMeshGeometry;

	// Binary container for one fully processed MeshSource. It is the persistent form of geometry whose
	// original source file is not part of the project (e.g. every prototype and mesh of an imported USD scene),
	// so a saved scene reloads without repeating the import. Material references are not stored here; they
	// stay in the MeshSource's .meta file.
	namespace NativeMeshFile
	{
		constexpr uint32_t Magic = 0x48534D43; // "CMSH"
		constexpr uint32_t VersionV1 = 1;

		// Native geometry files use this extension; the registry maps it to AssetType::MeshSource.
		bool IsNativeMeshPath(const std::filesystem::path& path);

		// Reuse a matching native asset or publish verified geometry before registering the mesh source.
		[[nodiscard]] bool Import(const std::filesystem::path& absolutePath, ImportedMeshGeometry&& imported,
								 std::vector<Ref<MaterialAsset>>&& materials, ProcessedMeshGeometry& geometry, std::string& errorMessage);

		// Supply both outputs of the same BuildProcessedGeometry call and an empty seekable binary stream.
		// The caller owns the temporary file and must discard it on failure.
		[[nodiscard]] bool WriteV2(std::ostream& stream, const ProcessedMeshGeometry& geometry,
								   std::span<const MeshTriangleIndices> sourceTriangles, std::string& errorMessage);

		// Migrates v1 and repairs obsolete or damaged hierarchies from a verified base.
		// Materials are resized to the stored slot count and resolved separately from metadata.
		// On failure leaves geometry unchanged and describes the reason in errorMessage.
		bool Read(const std::filesystem::path& absolutePath, ProcessedMeshGeometry& geometry, std::string& errorMessage);
	}
}
