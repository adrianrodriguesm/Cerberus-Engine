#pragma once
#include "Asset/Geometry/ImportedMeshGeometry.h"
#include "Core/Base.h"

#include <filesystem>

namespace cerberus
{
	// One interface, selected by extension where extension-based dispatch
	// already happens (AssetExtension.h maps every extension below to
	// AssetType::MeshSource; MeshSource's compatibility constructor does the
	// actual backend lookup via CreateGeometryImporterBackend below).
	// Returns ImportedMeshGeometry, never ProcessedMeshGeometry: a backend's
	// job is reading the source format, not running mesh processing.
	class GeometryImporterBackend
	{
	public:
		virtual ~GeometryImporterBackend() = default;
		virtual bool Import(const std::filesystem::path& filepath, bool optimizeMeshes, ImportedMeshGeometry& outGeometry) = 0;
	};

	// Returns nullptr for an extension no backend handles. Case-insensitive,
	// matching std::filesystem::path::extension()'s own convention of
	// returning the extension verbatim (callers normalize case themselves,
	// as this does).
	Scope<GeometryImporterBackend> CreateGeometryImporterBackend(const std::filesystem::path& filepath);
}
