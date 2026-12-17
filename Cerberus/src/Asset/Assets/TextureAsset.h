#pragma once
#include "Renderer/RHI/Image.h"
#include "Asset/Asset.h"
#include <vector>
namespace cerberus
{
	struct TextureMipData
	{
		uint32_t Offset = 0;
		uint32_t Size = 0;
		uint32_t Width = 0;
		uint32_t Height = 0;
	};
	enum class TextureType : uint8_t
	{
		Texture2D = 0,
		TextureCube = 1,
		Default = 0
	};
	struct TextureMetadata
	{
		std::string DebugName = "None";
		std::filesystem::path FilePath;
		
		TextureType TextureType = TextureType::Default;
		SamplerWrap SamplerWrap = SamplerWrap::Repeat;
		SamplerFilter SamplerFilter = SamplerFilter::Linear;

		bool GenerateMips = true;
		bool SRGB = false;
		bool Storage = false;
		bool Anisotropy = false;
	};

	// Whether decoded CPU pixels stay in memory once nothing is reading them.
	// Metadata (size, format, mip layout, alpha content) and the asset handle never depend on residency.
	enum class CpuPixelResidency : uint8_t
	{
		ReleaseAfterUse, // dropped when the last PixelLease ends; reloaded from disk on the next lease
		Persistent
	};

	// Asset size texture that contains all the disk data and metadata to load the texture "resource"
	class TextureAsset : public Asset
	{
	public:
		// Keeps decoded pixels resident (reloading them if needed) for the lifetime of the lease.
		class PixelLease
		{
		public:
			PixelLease() = default;
			PixelLease(PixelLease&& other) noexcept : m_Asset(other.m_Asset) { other.m_Asset = nullptr; }
			PixelLease& operator=(PixelLease&& other) noexcept;
			PixelLease(const PixelLease&) = delete;
			PixelLease& operator=(const PixelLease&) = delete;
			~PixelLease() { Reset(); }

			explicit operator bool() const { return m_Asset != nullptr; }
			// Empty (null data, no mips) for an empty lease, so callers need no separate null check.
			const Buffer& GetPixelData() const { static const Buffer emptyBuffer; return m_Asset ? m_Asset->m_ImageData : emptyBuffer; }
			const std::vector<TextureMipData>& GetMipData() const { static const std::vector<TextureMipData> noMips; return m_Asset ? m_Asset->m_MipData : noMips; }
			void Reset();
		private:
			friend class TextureAsset;
			explicit PixelLease(TextureAsset* asset) : m_Asset(asset) {}
			TextureAsset* m_Asset = nullptr;
		};

		TextureAsset(const TextureMetadata& metadata);
		TextureAsset(const TextureAsset&) = delete;
		TextureAsset& operator=(const TextureAsset&) = delete;
		~TextureAsset();

		static AssetType GetStaticType() { return AssetType::Texture; }
		AssetType GetAssetType() const { return GetStaticType(); }

		ImageFormat GetFormat() const { return m_Format; }
		bool HasAlphaContent() const { return m_HasAlphaContent; }
		uint32_t GetWidth() const { return m_Width; }
		uint32_t GetHeight() const { return m_Height; }
		const std::vector<TextureMipData>& GetMipData() const { return m_MipData; }

		// Returns an empty lease when the pixels are gone and cannot be decoded again.
		PixelLease AcquirePixels();
		// No-op while a lease is outstanding.
		void ReleasePixels();
		void SetPixelResidency(CpuPixelResidency residency) { m_Residency = residency; }
		CpuPixelResidency GetPixelResidency() const { return m_Residency; }
		bool ArePixelsResident() const { return m_ImageData.Data != nullptr; }
		uint32_t GetResidentPixelBytes() const { return m_ImageData.Data ? m_ImageData.Size : 0; }
		uint32_t GetReloadCount() const { return m_ReloadCount; }

		static void SetDefaultPixelResidency(CpuPixelResidency residency) { s_DefaultResidency = residency; }
		static uint64_t GetTotalResidentPixelBytes() { return s_TotalResidentPixelBytes; }
		static uint32_t GetResidentTextureCount() { return s_ResidentTextureCount; }
		static uint64_t GetTotalPixelReloads() { return s_TotalPixelReloads; }
		const std::filesystem::path& GetPath() const { return m_Metadata.FilePath; }
		const TextureMetadata& GetTextureMetadata() const { return m_Metadata; }

		// True once the file has decoded successfully; independent of whether pixels are currently resident.
		bool Loaded() const { return m_Decoded && m_Width > 0 && m_Height > 0 && m_Format != ImageFormat::None; }
	private:
		bool DecodeFile();
		bool DecodePixels();
		void FreePixelBuffer();

		TextureMetadata m_Metadata;
		uint32_t m_Width = 0;
		uint32_t m_Height = 0;
		ImageFormat m_Format = ImageFormat::None;
		bool m_HasAlphaContent = false;
		// Allocated with new[] unless m_PixelsOwnedByStb, in which case stbi_image_free releases it.
		Buffer m_ImageData;
		bool m_PixelsOwnedByStb = false;
		bool m_Decoded = false;
		uint32_t m_LeaseCount = 0;
		uint32_t m_ReloadCount = 0;
		CpuPixelResidency m_Residency = s_DefaultResidency;
		std::vector<TextureMipData> m_MipData;

		inline static CpuPixelResidency s_DefaultResidency = CpuPixelResidency::ReleaseAfterUse;
		inline static uint64_t s_TotalResidentPixelBytes = 0;
		inline static uint32_t s_ResidentTextureCount = 0;
		inline static uint64_t s_TotalPixelReloads = 0;
	};
}
