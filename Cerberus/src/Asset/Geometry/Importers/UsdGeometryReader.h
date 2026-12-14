#pragma once
#include "Asset/Geometry/ImportedMeshGeometry.h"

#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usdShade/material.h>
#include <pxr/usd/usdShade/input.h>
#include <pxr/base/gf/matrix4d.h>

// Shared USD geometry and material conversion; internal to the USD importers.
namespace cerberus
{
	glm::mat4 Mat4FromGfMatrix4d(const pxr::GfMatrix4d& matrix);

	// Folds a stage's metersPerUnit and up-axis into one correction transform.
	glm::mat4 ComputeStageCorrectionTransform(const pxr::UsdStageRefPtr& stage);

	// Appends triangulated, welded geometry and one submesh.
	// transform is baked into positions and normals; use identity for object-space geometry.
	void ImportMeshPrim(const pxr::UsdPrim& meshPrim, const glm::mat4& transform,
		ImportedMeshGeometry& outGeometry, uint32_t materialIndex);

	// Supports direct UsdUVTexture connections.
	TextureImportReference ResolveShaderTexture(const pxr::UsdShadeInput& input);

	// Resolves UsdPreviewSurface inputs; unsupported networks retain defaults.
	ImportedMaterialSource ReadUsdPreviewSurfaceMaterial(const pxr::UsdShadeMaterial& material);
}
