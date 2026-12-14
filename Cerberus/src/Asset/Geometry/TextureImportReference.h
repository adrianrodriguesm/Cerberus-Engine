#pragma once
#include <cstdint>
#include <filesystem>

namespace cerberus
{
	enum class TextureImportReferenceKind : uint8_t
	{
		None = 0,
		FilePath,   // Ordinary file on disk -- covers today's behavior, including
		            // UDIM-pattern paths passed through as-is (tile resolution is
		            // future work, not implemented here).
		Embedded,   // Reserved: backend-owned in-memory image data (glTF/GLB,
		            // USDZ). No backend may emit this yet -- TextureAsset is
		            // file-backed only today; this is the seam a future change
		            // extracts embedded images through, not an implementation
		            // of that extraction.
	};

	struct TextureImportReference
	{
		TextureImportReferenceKind Kind = TextureImportReferenceKind::None;
		std::filesystem::path Path; // Valid when Kind == FilePath.
	};
}
