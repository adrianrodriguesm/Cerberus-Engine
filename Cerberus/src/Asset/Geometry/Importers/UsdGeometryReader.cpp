#include "pch.h"
#include "UsdGeometryReader.h"

#include <pxr/pxr.h>
#include <pxr/base/vt/array.h>
#include <pxr/base/gf/vec2f.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/usdGeom/mesh.h>
#include <pxr/usd/usdGeom/primvarsAPI.h>
#include <pxr/usd/usdGeom/metrics.h>
#include <pxr/usd/usdGeom/tokens.h>
#include <pxr/usd/usdShade/shader.h>
#include <pxr/usd/usdShade/connectableAPI.h>

#include <meshoptimizer.h>
#include <glm/gtc/matrix_inverse.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtx/norm.hpp>

namespace cerberus
{
	glm::mat4 Mat4FromGfMatrix4d(const pxr::GfMatrix4d& matrix)
	{
		// USD matrices are row-major, row-vector (v' = v * M, translation in
		// the last ROW); glm is column-major, column-vector (v' = M * v,
		// translation in the last COLUMN). This is NOT the same situation as
		// AssimpGeometryImporterBackend's Mat4FromAssimpMat4: aiMatrix4x4 is
		// also row-major but already column-vector (translation in its last
		// column too), so that conversion is a pure storage-layout reindex
		// (result[col][row] = matrix[row][col]). GfMatrix4d's row-vector
		// convention additionally needs the mathematical transpose that maps
		// v'=v*M onto v'=M*v, which cancels that reindex rather than
		// compounding with it -- reading matrix[col][row] (matching indices)
		// is what actually lands USD's row-3 translation in glm's column 3.
		glm::mat4 result;
		for (int row = 0; row < 4; ++row)
		{
			for (int col = 0; col < 4; ++col)
			{
				result[col][row] = static_cast<float>(matrix[col][row]);
			}
		}
		return result;
	}

	glm::mat4 ComputeStageCorrectionTransform(const pxr::UsdStageRefPtr& stage)
	{
		const double metersPerUnit = pxr::UsdGeomGetStageMetersPerUnit(stage);
		glm::mat4 correction = glm::scale(glm::mat4(1.0f), glm::vec3(static_cast<float>(metersPerUnit > 0.0 ? metersPerUnit : 1.0)));

		const pxr::TfToken upAxis = pxr::UsdGeomGetStageUpAxis(stage);
		if (upAxis == pxr::UsdGeomTokens->z)
		{
			// Rotate Z-up into the engine's Y-up convention: -90 degrees
			// around X brings +Z to +Y.
			correction = correction * glm::rotate(glm::mat4(1.0f), glm::radians(-90.0f), glm::vec3(1.0f, 0.0f, 0.0f));
		}
		return correction;
	}

	// Normals/UVs can be authored per-point ("vertex") or per-face-corner
	// ("faceVarying"); other interpolations are rare for meshes and are
	// treated as absent (callers fall back to a computed/default value).
	template<typename T>
	static const T* PickInterpolatedValue(const pxr::VtArray<T>& values, const pxr::TfToken& interpolation,
		int pointIndex, int faceCornerIndex)
	{
		if (values.empty())
		{
			return nullptr;
		}
		if (interpolation == pxr::UsdGeomTokens->faceVarying && faceCornerIndex < static_cast<int>(values.size()))
		{
			return &values[faceCornerIndex];
		}
		if (pointIndex < static_cast<int>(values.size()))
		{
			return &values[pointIndex];
		}
		return nullptr;
	}

	void ImportMeshPrim(const pxr::UsdPrim& meshPrim, const glm::mat4& transform,
		ImportedMeshGeometry& outGeometry, uint32_t materialIndex)
	{
		const pxr::UsdGeomMesh mesh(meshPrim);

		pxr::VtArray<pxr::GfVec3f> points;
		mesh.GetPointsAttr().Get(&points);
		pxr::VtArray<int> faceVertexCounts;
		mesh.GetFaceVertexCountsAttr().Get(&faceVertexCounts);
		pxr::VtArray<int> faceVertexIndices;
		mesh.GetFaceVertexIndicesAttr().Get(&faceVertexIndices);
		if (points.empty() || faceVertexCounts.empty())
		{
			return;
		}

		pxr::VtArray<pxr::GfVec3f> normals;
		mesh.GetNormalsAttr().Get(&normals);
		const pxr::TfToken normalsInterpolation = mesh.GetNormalsInterpolation();

		pxr::VtArray<pxr::GfVec2f> uvs;
		pxr::TfToken uvInterpolation = pxr::UsdGeomTokens->vertex;
		if (const pxr::UsdGeomPrimvar uvPrimvar = pxr::UsdGeomPrimvarsAPI(meshPrim).GetPrimvar(pxr::TfToken("st")))
		{
			uvPrimvar.ComputeFlattened(&uvs);
			uvInterpolation = uvPrimvar.GetInterpolation();
		}

		const glm::mat3 normalMatrix = glm::inverseTranspose(glm::mat3(transform));

		// Flatten to one output vertex per face corner -- correct for any
		// combination of vertex/faceVarying interpolation without needing
		// a separate case for each; meshopt_generateVertexRemap below
		// welds identical corners back down afterward.
		std::vector<MeshVertex> flattenedVertices;
		std::vector<uint32_t> triangleIndices;
		flattenedVertices.reserve(faceVertexIndices.size());

		int faceCorner = 0;
		for (int faceVertexCount : faceVertexCounts)
		{
			if (faceVertexCount < 3)
			{
				faceCorner += faceVertexCount;
				continue;
			}

			const uint32_t firstCornerVertex = static_cast<uint32_t>(flattenedVertices.size());
			for (int corner = 0; corner < faceVertexCount; ++corner)
			{
				const int pointIndex = faceVertexIndices[faceCorner + corner];

				MeshVertex vertex{};
				const pxr::GfVec3f& position = points[pointIndex];
				const glm::vec4 transformedPosition = transform * glm::vec4(position[0], position[1], position[2], 1.0f);
				vertex.Position = glm::vec3(transformedPosition);

				if (const pxr::GfVec3f* normal = PickInterpolatedValue(normals, normalsInterpolation, pointIndex, faceCorner + corner))
				{
					vertex.Normal = glm::normalize(normalMatrix * glm::vec3((*normal)[0], (*normal)[1], (*normal)[2]));
				}
				if (const pxr::GfVec2f* uv = PickInterpolatedValue(uvs, uvInterpolation, pointIndex, faceCorner + corner))
				{
					vertex.Texcoord = { (*uv)[0], (*uv)[1] };
				}

				flattenedVertices.push_back(vertex);
			}

			// Fan triangulation from the face's first corner -- correct
			// for the common convex tris/quads/N-gons USD meshes export.
			for (int corner = 1; corner + 1 < faceVertexCount; ++corner)
			{
				triangleIndices.push_back(firstCornerVertex);
				triangleIndices.push_back(firstCornerVertex + corner);
				triangleIndices.push_back(firstCornerVertex + corner + 1);
			}

			faceCorner += faceVertexCount;
		}

		if (triangleIndices.empty())
		{
			return;
		}

		// Normals computed here (smooth-normal fallback) need the welded
		// topology to average correctly across shared corners -- computed
		// after welding, below, when no authored normal was found at all.
		const bool hadAuthoredNormals = !normals.empty();

		// Weld identical face-corner vertices (same position+normal+uv)
		// back down to one entry each -- mirrors
		// aiProcess_JoinIdenticalVertices on the Assimp side.
		std::vector<uint32_t> remap(flattenedVertices.size());
		const size_t uniqueVertexCount = meshopt_generateVertexRemap(remap.data(), triangleIndices.data(), triangleIndices.size(),
			flattenedVertices.data(), flattenedVertices.size(), sizeof(MeshVertex));

		std::vector<MeshVertex> weldedVertices(uniqueVertexCount);
		meshopt_remapVertexBuffer(weldedVertices.data(), flattenedVertices.data(), flattenedVertices.size(), sizeof(MeshVertex), remap.data());
		std::vector<uint32_t> weldedIndices(triangleIndices.size());
		meshopt_remapIndexBuffer(weldedIndices.data(), triangleIndices.data(), triangleIndices.size(), remap.data());

		if (!hadAuthoredNormals)
		{
			for (size_t t = 0; t < weldedIndices.size(); t += 3)
			{
				MeshVertex& v0 = weldedVertices[weldedIndices[t]];
				MeshVertex& v1 = weldedVertices[weldedIndices[t + 1]];
				MeshVertex& v2 = weldedVertices[weldedIndices[t + 2]];
				const glm::vec3 faceNormal = glm::cross(v1.Position - v0.Position, v2.Position - v0.Position);
				v0.Normal += faceNormal;
				v1.Normal += faceNormal;
				v2.Normal += faceNormal;
			}
			for (MeshVertex& vertex : weldedVertices)
			{
				if (glm::length2(vertex.Normal) > 1e-12f)
				{
					vertex.Normal = glm::normalize(vertex.Normal);
				}
			}
		}

		// Tangents are always computed, never read from an authored
		// primvar -- USD meshes rarely author one, same reasoning as
		// aiProcess_CalcTangentSpace on the Assimp side.
		std::vector<glm::vec3> tangentAccumulator(weldedVertices.size(), glm::vec3(0.0f));
		for (size_t t = 0; t < weldedIndices.size(); t += 3)
		{
			const MeshVertex& v0 = weldedVertices[weldedIndices[t]];
			const MeshVertex& v1 = weldedVertices[weldedIndices[t + 1]];
			const MeshVertex& v2 = weldedVertices[weldedIndices[t + 2]];

			const glm::vec3 edge1 = v1.Position - v0.Position;
			const glm::vec3 edge2 = v2.Position - v0.Position;
			const glm::vec2 deltaUV1 = v1.Texcoord - v0.Texcoord;
			const glm::vec2 deltaUV2 = v2.Texcoord - v0.Texcoord;

			const float determinant = deltaUV1.x * deltaUV2.y - deltaUV2.x * deltaUV1.y;
			if (glm::abs(determinant) < 1e-12f)
			{
				continue;
			}
			const float invDeterminant = 1.0f / determinant;
			const glm::vec3 tangent = invDeterminant * (deltaUV2.y * edge1 - deltaUV1.y * edge2);

			tangentAccumulator[weldedIndices[t]] += tangent;
			tangentAccumulator[weldedIndices[t + 1]] += tangent;
			tangentAccumulator[weldedIndices[t + 2]] += tangent;
		}
		for (size_t i = 0; i < weldedVertices.size(); ++i)
		{
			glm::vec3 tangent = tangentAccumulator[i];
			const glm::vec3& normal = weldedVertices[i].Normal;
			// Gram-Schmidt orthogonalize against the normal.
			tangent -= normal * glm::dot(normal, tangent);
			if (glm::length2(tangent) > 1e-12f)
			{
				tangent = glm::normalize(tangent);
			}
			else
			{
				// Degenerate UVs (e.g. all zero) -- fall back to an
				// arbitrary basis orthogonal to the normal rather than a
				// zero/NaN tangent.
				const glm::vec3 reference = glm::abs(normal.y) < 0.999f ? glm::vec3(0.0f, 1.0f, 0.0f) : glm::vec3(1.0f, 0.0f, 0.0f);
				tangent = glm::normalize(glm::cross(reference, normal));
			}
			weldedVertices[i].Tangent = tangent;
			weldedVertices[i].Binormal = glm::normalize(glm::cross(normal, tangent));
		}

		const uint32_t baseVertex = static_cast<uint32_t>(outGeometry.Vertices.size());
		const uint32_t baseIndex = static_cast<uint32_t>(outGeometry.Indices.size()) * 3;

		Submesh& submesh = outGeometry.Submeshes.emplace_back();
		submesh.BaseVertex = baseVertex;
		submesh.BaseIndex = baseIndex;
		submesh.MaterialIndex = materialIndex;
		submesh.VertexCount = static_cast<uint32_t>(weldedVertices.size());
		submesh.IndexCount = static_cast<uint32_t>(weldedIndices.size());
		submesh.MeshName = meshPrim.GetName().GetString();
		submesh.NodeName = meshPrim.GetPath().GetString();
		// `transform` is already baked into every vertex position/normal
		// above -- Submesh::Transform stays identity, matching an
		// already-baked vertex stream (whether that bake was the prim's
		// world transform, or identity for object-space scene-import use).

		outGeometry.Vertices.insert(outGeometry.Vertices.end(), weldedVertices.begin(), weldedVertices.end());
		for (size_t t = 0; t < weldedIndices.size(); t += 3)
		{
			outGeometry.Indices.push_back({ weldedIndices[t], weldedIndices[t + 1], weldedIndices[t + 2] });
		}
	}

	TextureImportReference ResolveShaderTexture(const pxr::UsdShadeInput& input)
	{
		TextureImportReference reference;
		const pxr::UsdShadeInput::SourceInfoVector sources = input.GetConnectedSources();
		if (sources.empty())
		{
			return reference;
		}

		const pxr::UsdShadeShader textureShader(sources[0].source.GetPrim());
		pxr::TfToken shaderId;
		textureShader.GetIdAttr().Get(&shaderId);
		if (shaderId != pxr::TfToken("UsdUVTexture"))
		{
			NV_CORE_WARN("USD material input '{}': unsupported texture source '{}' (shader ID '{}')",
				input.GetAttr().GetPath().GetString(), sources[0].source.GetPrim().GetPath().GetString(), shaderId.GetString());
			return reference;
		}

		pxr::SdfAssetPath assetPath;
		if (!textureShader.GetInput(pxr::TfToken("file")).Get(&assetPath))
		{
			NV_CORE_WARN("USD texture shader '{}': missing file input", textureShader.GetPrim().GetPath().GetString());
			return reference;
		}

		const std::string resolvedPath = assetPath.GetResolvedPath();
		reference.Kind = TextureImportReferenceKind::FilePath;
		reference.Path = resolvedPath.empty() ? assetPath.GetAssetPath() : resolvedPath;
		return reference;
	}

	ImportedMaterialSource ReadUsdPreviewSurfaceMaterial(const pxr::UsdShadeMaterial& material)
	{
		ImportedMaterialSource result;
		result.Name = material.GetPrim().GetName().GetString();

		const pxr::UsdShadeShader surfaceShader = material.ComputeSurfaceSource();
		if (!surfaceShader)
		{
			NV_CORE_WARN("USD material '{}': no supported surface source; using defaults", material.GetPrim().GetPath().GetString());
			return result;
		}

		pxr::TfToken shaderId;
		surfaceShader.GetIdAttr().Get(&shaderId);
		if (shaderId != pxr::TfToken("UsdPreviewSurface"))
		{
			// Not UsdPreviewSurface (a renderer-specific shading network)
			// -- leave default values rather than guess at an unknown
			// shading model's inputs.
			NV_CORE_WARN("USD material '{}': unsupported surface shader '{}' (ID '{}'); using defaults",
				material.GetPrim().GetPath().GetString(), surfaceShader.GetPrim().GetPath().GetString(), shaderId.GetString());
			return result;
		}

		auto readColorOrTexture = [&](const char* inputName, glm::vec3& outColor, TextureImportReference& outTexture)
		{
			const pxr::UsdShadeInput input = surfaceShader.GetInput(pxr::TfToken(inputName));
			if (!input)
			{
				return;
			}
			outTexture = ResolveShaderTexture(input);
			if (outTexture.Kind == TextureImportReferenceKind::None)
			{
				pxr::GfVec3f value;
				if (input.Get(&value))
				{
					outColor = { value[0], value[1], value[2] };
				}
			}
		};
		auto readFloatOrTexture = [&](const char* inputName, float& outValue, TextureImportReference& outTexture)
		{
			const pxr::UsdShadeInput input = surfaceShader.GetInput(pxr::TfToken(inputName));
			if (!input)
			{
				return;
			}
			outTexture = ResolveShaderTexture(input);
			if (outTexture.Kind == TextureImportReferenceKind::None)
			{
				input.Get(&outValue);
			}
		};

		readColorOrTexture("diffuseColor", result.AlbedoColor, result.AlbedoTexture);
		readFloatOrTexture("roughness", result.Roughness, result.RoughnessTexture);
		readFloatOrTexture("metallic", result.Metalness, result.MetalnessTexture);
		readColorOrTexture("emissiveColor", result.EmissiveColor, result.EmissiveTexture);

		if (const pxr::UsdShadeInput normalInput = surfaceShader.GetInput(pxr::TfToken("normal")))
		{
			result.NormalTexture = ResolveShaderTexture(normalInput);
		}
		if (const pxr::UsdShadeInput opacityInput = surfaceShader.GetInput(pxr::TfToken("opacity")))
		{
			result.OpacityTexture = ResolveShaderTexture(opacityInput);
		}

		float opacityThreshold = 0.0f;
		if (const pxr::UsdShadeInput thresholdInput = surfaceShader.GetInput(pxr::TfToken("opacityThreshold")))
		{
			thresholdInput.Get(&opacityThreshold);
		}
		if (opacityThreshold > 0.0f)
		{
			result.AlphaHint = AlphaModeHint::Masked;
			result.AlphaCutoff = opacityThreshold;
		}
		// Else left at AlphaModeHint::InferFromAlbedoAlpha -- decided
		// once the albedo texture (if any) is actually imported, same
		// fallback as a source with no alpha metadata at all.

		return result;
	}

	uint32_t ResolveMeshMaterialSlot(const pxr::UsdPrim& meshPrim, const pxr::UsdPrim& boundMaterialPrim,
		UsdMaterialSlotMap& slotByKey, ImportedMeshGeometry& outGeometry)
	{
		bool doubleSided = false;
		pxr::UsdGeomMesh(meshPrim).GetDoubleSidedAttr().Get(&doubleSided);

		const std::string materialPath = boundMaterialPrim ? boundMaterialPrim.GetPath().GetString() : std::string();
		const std::string slotKey = doubleSided ? materialPath + "#doubleSided" : materialPath;
		const auto existingSlot = slotByKey.find(slotKey);
		if (existingSlot != slotByKey.end())
		{
			return existingSlot->second;
		}

		ImportedMaterialSource source = boundMaterialPrim
			? ReadUsdPreviewSurfaceMaterial(pxr::UsdShadeMaterial(boundMaterialPrim))
			: ImportedMaterialSource{};
		if (doubleSided)
		{
			source.TwoSided = true;
			// USD prim names allow only letters, digits and '_', so '-' cannot collide with an authored material name.
			source.Name = (source.Name.empty() ? "Default" : source.Name) + "-DoubleSided";
			NV_CORE_TRACE("USD material '{}': double-sided variant '{}'", materialPath, source.Name);
		}

		const uint32_t slot = static_cast<uint32_t>(outGeometry.Materials.size());
		outGeometry.Materials.push_back(std::move(source));
		slotByKey[slotKey] = slot;
		return slot;
	}
}
