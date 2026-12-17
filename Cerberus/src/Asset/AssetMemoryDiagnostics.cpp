#include "pch.h"
#include "AssetMemoryDiagnostics.h"
#include "Asset/AssetManager.h"
#include "Asset/Assets/TextureAsset.h"
#include "Renderer/RHI/TextureUploadStats.h"
#include <sstream>

namespace cerberus
{
	AssetMemoryStats AssetMemoryDiagnostics::Collect()
	{
		AssetMemoryStats stats;
		stats.RegisteredAssets = AssetManager::GetRegisteredAssetCount();
		for (const auto& group : AssetManager::FindDuplicateAssetIdentities())
		{
			++stats.DuplicateIdentityGroups;
			stats.DuplicateHandles += group.Handles.size() - 1;
		}

		stats.ResidentTexturePixelBytes = TextureAsset::GetTotalResidentPixelBytes();
		stats.ResidentTextureCount = TextureAsset::GetResidentTextureCount();
		stats.TexturePixelReloads = TextureAsset::GetTotalPixelReloads();

		stats.StagingCurrentBytes = TextureUploadStats::GetCurrentStagingBytes();
		stats.StagingPeakBytes = TextureUploadStats::GetPeakStagingBytes();
		stats.StagingTotalBytes = TextureUploadStats::GetTotalStagedBytes();
		stats.TextureUploadCount = TextureUploadStats::GetUploadCount();
		return stats;
	}

	void AssetMemoryDiagnostics::WriteBenchmarkHeader(std::ostream& out, const GlobalTextureRegistry::Diagnostics* registry)
	{
		const AssetMemoryStats stats = Collect();
		out << "# asset_registry_entries: " << stats.RegisteredAssets << "\n";
		out << "# asset_duplicate_identity_groups: " << stats.DuplicateIdentityGroups << "\n";
		out << "# asset_duplicate_handles: " << stats.DuplicateHandles << "\n";
		out << "# texture_cpu_resident_bytes: " << stats.ResidentTexturePixelBytes << "\n";
		out << "# texture_cpu_resident_count: " << stats.ResidentTextureCount << "\n";
		out << "# texture_cpu_pixel_reloads: " << stats.TexturePixelReloads << "\n";
		out << "# texture_staging_current_bytes: " << stats.StagingCurrentBytes << "\n";
		out << "# texture_staging_peak_bytes: " << stats.StagingPeakBytes << "\n";
		out << "# texture_staging_total_bytes: " << stats.StagingTotalBytes << "\n";
		out << "# texture_upload_count: " << stats.TextureUploadCount << "\n";
		if (registry)
		{
			out << "# texture_gpu_registrations: " << registry->RegisteredTextures << "\n";
			out << "# texture_gpu_duplicate_identity_groups: " << registry->DuplicateIdentityGroups << "\n";
			out << "# texture_gpu_redundant_registrations: " << registry->RedundantRegistrations << "\n";
			out << "# texture_gpu_redundant_base_level_bytes: " << registry->RedundantBaseLevelBytes << "\n";
			out << "# texture_gpu_single_mip: " << registry->SingleMipTextures << "\n";
			out << "# texture_gpu_anisotropic: " << registry->AnisotropicTextures << "\n";
		}
	}

	std::string AssetMemoryDiagnostics::BuildReport(const GlobalTextureRegistry::Diagnostics* registry, size_t maxDuplicateGroups)
	{
		const AssetMemoryStats stats = Collect();
		std::ostringstream report;
		report << "Asset registry: " << stats.RegisteredAssets << " entries, "
			<< stats.DuplicateIdentityGroups << " duplicate identity group(s), " << stats.DuplicateHandles << " redundant handle(s)\n"
			<< "Decoded CPU texture pixels: " << stats.ResidentTexturePixelBytes << " bytes in "
			<< stats.ResidentTextureCount << " texture(s); " << stats.TexturePixelReloads << " reload(s)\n"
			<< "Texture upload staging: current " << stats.StagingCurrentBytes << ", peak " << stats.StagingPeakBytes
			<< ", total " << stats.StagingTotalBytes << " bytes over " << stats.TextureUploadCount << " upload(s)\n";
		if (registry)
		{
			report << "GPU texture registrations: " << registry->RegisteredTextures << ", of which "
				<< registry->RedundantRegistrations << " duplicate the same file under another handle in "
				<< registry->DuplicateIdentityGroups << " group(s) (~" << registry->RedundantBaseLevelBytes << " base-level bytes)\n"
				<< "Sampling: " << registry->SingleMipTextures << " single-mip texture(s), "
				<< registry->AnisotropicTextures << " anisotropic\n";
		}

		size_t listed = 0;
		for (const auto& group : AssetManager::FindDuplicateAssetIdentities())
		{
			if (listed++ >= maxDuplicateGroups)
			{
				report << "  ...\n";
				break;
			}
			report << "  " << group.StoragePath.string() << " :";
			for (AssetHandle handle : group.Handles)
			{
				report << ' ' << static_cast<uint64_t>(handle) << (handle == group.PrimaryHandle ? "*" : "");
			}
			report << '\n';
		}
		return report.str();
	}

	void AssetMemoryDiagnostics::LogDuplicateIdentities(size_t maxGroups)
	{
		const AssetMemoryStats stats = Collect();
		if (stats.DuplicateIdentityGroups == 0)
		{
			return;
		}
		NV_CORE_WARN("[AssetManager] {0} file(s) are registered under more than one AssetHandle ({1} redundant handles). "
			"Run Cerberus-AssetIdentityMigrate to reconcile them; each duplicate currently decodes and uploads its own copy.",
			stats.DuplicateIdentityGroups, stats.DuplicateHandles);
		size_t listed = 0;
		for (const auto& group : AssetManager::FindDuplicateAssetIdentities())
		{
			if (listed++ >= maxGroups)
			{
				break;
			}
			NV_CORE_WARN("[AssetManager]   {0} ({1} handles, primary {2})", group.StoragePath.string(),
				group.Handles.size(), static_cast<uint64_t>(group.PrimaryHandle));
		}
	}
}
