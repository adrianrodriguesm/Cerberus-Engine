#pragma once
#include "Renderer/Scene/GlobalTextureRegistry.h"
#include <ostream>
#include <string>

namespace cerberus
{
	struct AssetMemoryStats
	{
		uint64_t RegisteredAssets = 0;
		uint64_t DuplicateIdentityGroups = 0;
		uint64_t DuplicateHandles = 0;

		uint64_t ResidentTexturePixelBytes = 0; // persistent decoded CPU pixels
		uint32_t ResidentTextureCount = 0;
		uint64_t TexturePixelReloads = 0;

		uint64_t StagingCurrentBytes = 0;       // temporary upload allocations
		uint64_t StagingPeakBytes = 0;
		uint64_t StagingTotalBytes = 0;
		uint64_t TextureUploadCount = 0;
	};

	class AssetMemoryDiagnostics
	{
	public:
		static AssetMemoryStats Collect();
		// "# key: value" lines in the benchmark CSV header style. registry may be null.
		static void WriteBenchmarkHeader(std::ostream& out, const GlobalTextureRegistry::Diagnostics* registry);
		static std::string BuildReport(const GlobalTextureRegistry::Diagnostics* registry, size_t maxDuplicateGroups = 25);
		static void LogDuplicateIdentities(size_t maxGroups = 20);
	};
}
