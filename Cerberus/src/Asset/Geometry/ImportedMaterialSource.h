#pragma once
#include "Asset/Assets/MaterialAsset.h"
#include "Asset/Geometry/TextureImportReference.h"

#include <glm/glm.hpp>
#include <string>

namespace cerberus
{
	// If the source has no alpha-mode hint, infer it from the imported albedo texture.
	enum class AlphaModeHint : uint8_t
	{
		InferFromAlbedoAlpha = 0, // No explicit hint -- decide from the imported albedo texture's own alpha channel.
		Opaque,                   // Explicit hint: always opaque.
		Masked,                   // Explicit hint: always masked.
	};

	// Raw material data before asset creation.
	struct ImportedMaterialSource
	{
		std::string Name;
		glm::vec3 AlbedoColor{ 0.8f };
		float Roughness = 0.4f;
		float Metalness = 0.0f;
		// Separate from MaterialData::Emission (intensity, pre-existing):
		// a shading model's emissiveColor input is a color, not a scalar.
		glm::vec3 EmissiveColor{ 0.0f };
		bool TwoSided = false;
		AlphaModeHint AlphaHint = AlphaModeHint::InferFromAlbedoAlpha;
		float AlphaCutoff = 0.5f;
		bool PackedSpecularGB = false; // Combined roughness(G)/metalness(B) texture.

		TextureImportReference AlbedoTexture;
		TextureImportReference NormalTexture;
		TextureImportReference MetalnessTexture;
		TextureImportReference RoughnessTexture;
		TextureImportReference EmissiveTexture;
		TextureImportReference OpacityTexture;
	};
}
