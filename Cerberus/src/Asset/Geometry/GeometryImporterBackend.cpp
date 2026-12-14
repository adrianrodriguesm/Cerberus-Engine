#include "pch.h"
#include "GeometryImporterBackend.h"

#include "Asset/Geometry/Importers/AssimpGeometryImporterBackend.h"
#include "Asset/Geometry/Importers/UsdGeometryImporterBackend.h"

#include <algorithm>
#include <cctype>

namespace cerberus
{
	static std::string ToLowerExtension(const std::filesystem::path& filepath)
	{
		std::string extension = filepath.extension().string();
		std::transform(extension.begin(), extension.end(), extension.begin(),
			[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return extension;
	}

	Scope<GeometryImporterBackend> CreateGeometryImporterBackend(const std::filesystem::path& filepath)
	{
		const std::string extension = ToLowerExtension(filepath);

		if (extension == ".usd" || extension == ".usda" || extension == ".usdc" || extension == ".usdz")
		{
			return CreateScope<UsdGeometryImporterBackend>();
		}

		if (extension == ".fbx" || extension == ".gltf" || extension == ".glb" || extension == ".obj" || extension == ".ply")
		{
			return CreateScope<AssimpGeometryImporterBackend>();
		}

		return nullptr;
	}
}
