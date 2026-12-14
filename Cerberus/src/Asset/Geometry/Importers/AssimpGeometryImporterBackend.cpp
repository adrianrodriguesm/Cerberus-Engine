#include "pch.h"
#include "AssimpGeometryImporterBackend.h"

#include <assimp/scene.h>
#include <assimp/postprocess.h>
#include <assimp/Importer.hpp>
#include <assimp/DefaultLogger.hpp>
#include <assimp/LogStream.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cctype>

namespace cerberus
{
	static glm::mat4 Mat4FromAssimpMat4(const aiMatrix4x4& matrix)
	{
		glm::mat4 result;
		//the a,b,c,d in assimp is the row ; the 1,2,3,4 is the column
		result[0][0] = matrix.a1; result[1][0] = matrix.a2; result[2][0] = matrix.a3; result[3][0] = matrix.a4;
		result[0][1] = matrix.b1; result[1][1] = matrix.b2; result[2][1] = matrix.b3; result[3][1] = matrix.b4;
		result[0][2] = matrix.c1; result[1][2] = matrix.c2; result[2][2] = matrix.c3; result[3][2] = matrix.c4;
		result[0][3] = matrix.d1; result[1][3] = matrix.d2; result[2][3] = matrix.d3; result[3][3] = matrix.d4;
		return result;
	}

	static uint32_t GetMeshImportFlags(bool optimizeMeshes)
	{
		uint32_t flags =
			aiProcess_CalcTangentSpace |        // Create binormals/tangents just in case
			aiProcess_Triangulate |             // Make sure we're triangles
			aiProcess_SortByPType |             // Split meshes by primitive type
			// Only runs when the source has no normals of its own -- every real
			// authored asset here (FBX/glTF/OBJ) already ships its own, so this
			// only ever fires for a handful of raw scan PLYs with nothing but
			// vertex positions (Stanford Bunny/Dragon/Happy Buddha). The plain
			// (flat/faceted) variant computes one normal PER FACE, which forces
			// every shared vertex to be split into a separate copy per adjacent
			// face -- aiProcess_JoinIdenticalVertices can't undo that afterward,
			// since each copy now legitimately has a different normal. For
			// dragon_vrip.ply that alone inflates 437,645 vertices to ~2.6M,
			// which overran the GeometryPool budget and crashed the editor
			// outright when added to the Bistro scene. Smooth normals compute
			// one averaged normal per original vertex instead, so a source
			// missing normals altogether -- exactly the organic scanned
			// surfaces this applies to -- gets a reasonable fallback without
			// multiplying its vertex count.
			aiProcess_GenSmoothNormals |
			aiProcess_GenUVCoords |             // Convert UVs if required
			aiProcess_JoinIdenticalVertices |
			aiProcess_ValidateDataStructure;    // Validation

		// Merges meshes sharing a material -- fewer draws, but destroys the
		// per-object granularity later per-instance/mesh culling needs. Off for
		// scenes (e.g. Bistro) that care about that granularity more than draw count
		// at import time; see docs/tasks/done/T5-bistro-baseline.md.
		if (optimizeMeshes)
		{
			flags |= aiProcess_OptimizeMeshes;
		}

		return flags;
	}

	struct AssimpLogStream : public Assimp::LogStream
	{
		static void Initialize()
		{
			if (Assimp::DefaultLogger::isNullLogger())
			{
				Assimp::DefaultLogger::create("", Assimp::Logger::VERBOSE);
				Assimp::DefaultLogger::get()->attachStream(new AssimpLogStream, Assimp::Logger::Err | Assimp::Logger::Warn);
			}
		}

		virtual void write(const char* message) override
		{
			NV_CORE_ERROR("Assimp error: {0}", message);
		}
	};

	static void LoadGeometry(const aiScene* scene, ImportedMeshGeometry& outGeometry)
	{
		outGeometry.Submeshes.reserve(scene->mNumMeshes);
		uint32_t vertexCount = 0;
		uint32_t indexCount = 0;
		for (uint32_t meshIndex = 0; meshIndex < scene->mNumMeshes; meshIndex++)
		{
			aiMesh* mesh = scene->mMeshes[meshIndex];

			Submesh& submesh = outGeometry.Submeshes.emplace_back();
			submesh.BaseVertex = vertexCount;
			submesh.BaseIndex = indexCount;
			submesh.MaterialIndex = mesh->mMaterialIndex;
			submesh.VertexCount = mesh->mNumVertices;
			submesh.IndexCount = mesh->mNumFaces * 3; // Each face is a triangle
			submesh.MeshName = mesh->mName.C_Str();

			vertexCount += submesh.VertexCount;
			indexCount += submesh.IndexCount;

			CORE_ASSERT(mesh->HasPositions(), "Meshes require positions.");
			CORE_ASSERT(mesh->HasNormals(), "Meshes require normals.");

			for (uint32_t i = 0; i < mesh->mNumVertices; i++)
			{
				MeshVertex vertex{};
				vertex.Position = { mesh->mVertices[i].x, mesh->mVertices[i].y, mesh->mVertices[i].z };
				vertex.Normal = { mesh->mNormals[i].x, mesh->mNormals[i].y, mesh->mNormals[i].z };

				if (mesh->HasTangentsAndBitangents())
				{
					vertex.Tangent = { mesh->mTangents[i].x, mesh->mTangents[i].y, mesh->mTangents[i].z };
					vertex.Binormal = { mesh->mBitangents[i].x, mesh->mBitangents[i].y, mesh->mBitangents[i].z };
				}
				// Set tex coords (if they exist)
				// The zero represent the first set of texture coords (a mesh can have multiple tex coords)
				if (mesh->HasTextureCoords(0))
				{
					vertex.Texcoord = { mesh->mTextureCoords[0][i].x, mesh->mTextureCoords[0][i].y };
				}

				outGeometry.Vertices.push_back(vertex);
			}

			for (uint32_t i = 0; i < mesh->mNumFaces; i++)
			{
				CORE_ASSERT(mesh->mFaces[i].mNumIndices == 3, "Must have 3 indices.");
				outGeometry.Indices.push_back({ mesh->mFaces[i].mIndices[0], mesh->mFaces[i].mIndices[1], mesh->mFaces[i].mIndices[2] });
			}
		}
	}

	static void TraverseNodes(std::vector<Submesh>& submeshes, aiNode* node, const glm::mat4& parentTransform, uint32_t level = 0)
	{
		glm::mat4 transform = parentTransform * Mat4FromAssimpMat4(node->mTransformation);

		for (uint32_t i = 0; i < node->mNumMeshes; i++)
		{
			uint32_t mesh = node->mMeshes[i];
			auto& submesh = submeshes[mesh];
			submesh.NodeName = node->mName.C_Str();
			submesh.Transform = transform;
		}
		for (uint32_t i = 0; i < node->mNumChildren; i++)
		{
			TraverseNodes(submeshes, node->mChildren[i], transform, level + 1);
		}
	}

	static std::string ToLowerAscii(std::string value)
	{
		std::transform(value.begin(), value.end(), value.begin(),
			[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return value;
	}

	static TextureImportReference ReadTextureReference(aiMaterial* sourceMaterial, aiTextureType textureType, uint32_t textureIndex = 0)
	{
		TextureImportReference reference;
		if (!sourceMaterial || sourceMaterial->GetTextureCount(textureType) <= textureIndex)
		{
			return reference;
		}

		aiString importedTexturePath;
		if (sourceMaterial->GetTexture(textureType, textureIndex, &importedTexturePath) != AI_SUCCESS)
		{
			return reference;
		}

		std::string importedPathString = importedTexturePath.C_Str();
		if (importedPathString.empty())
		{
			return reference;
		}

		// Assimp uses *N for textures embedded in the source file.
		if (importedPathString.front() == '*')
		{
			reference.Kind = TextureImportReferenceKind::Embedded;
			reference.Path = importedPathString;
			return reference;
		}

		std::replace(importedPathString.begin(), importedPathString.end(), '\\', static_cast<char>(std::filesystem::path::preferred_separator));
		reference.Kind = TextureImportReferenceKind::FilePath;
		reference.Path = importedPathString;
		return reference;
	}

	// Fills one material slot's ImportedMaterialSource from its aiMaterial
	// (nullptr for a slot index beyond the scene's own material count, which
	// an out-of-range submesh.MaterialIndex can in principle create --
	// defaults mirror MeshAsset.cpp's old createMaterialAsset(index, nullptr)
	// path exactly: AlbedoColor 0.8, Metalness 0, Roughness from the same
	// shininess=80 fallback formula, no alpha/texture data at all).
	static ImportedMaterialSource ReadMaterial(aiMaterial* sourceMaterial)
	{
		ImportedMaterialSource result;

		float shininess = 80.0f;
		if (sourceMaterial)
		{
			result.Name = sourceMaterial->GetName().C_Str();

			aiColor3D aiColor;
			if (sourceMaterial->Get(AI_MATKEY_COLOR_DIFFUSE, aiColor) == AI_SUCCESS)
			{
				result.AlbedoColor = { aiColor.r, aiColor.g, aiColor.b };
			}
			sourceMaterial->Get(AI_MATKEY_SHININESS, shininess);
			sourceMaterial->Get(AI_MATKEY_REFLECTIVITY, result.Metalness);
		}
		result.Roughness = glm::clamp(1.0f - glm::sqrt(shininess / 100.0f), 0.0f, 1.0f);

		if (!sourceMaterial)
		{
			return result;
		}

		const std::string lowerName = ToLowerAscii(result.Name);
		aiString gltfAlphaMode;
		sourceMaterial->Get("$mat.gltf.alphaMode", 0, 0, gltfAlphaMode);
		const std::string mode = gltfAlphaMode.C_Str();
		const bool blend = mode == "BLEND" || lowerName.find("blendshader") != std::string::npos;

		int twoSided = 0;
		sourceMaterial->Get(AI_MATKEY_TWOSIDED, twoSided);
		result.TwoSided = twoSided != 0 || lowerName.find("doublesided") != std::string::npos;

		result.OpacityTexture = ReadTextureReference(sourceMaterial, aiTextureType_OPACITY);
		// Mirrors MeshAsset.cpp's old early-block Masked condition. The
		// final mode==OPAQUE/BLEND override, and the no-hint-at-all ->
		// infer-from-albedo-alpha fallback, are MeshImportCommon's job --
		// it alone knows once the albedo texture has actually been imported.
		if (!blend && (mode == "MASK" || lowerName.find("masked") != std::string::npos
			|| result.OpacityTexture.Kind != TextureImportReferenceKind::None))
		{
			result.AlphaHint = AlphaModeHint::Masked;
		}

		float cutoff = 0.5f;
		sourceMaterial->Get("$mat.gltf.alphaCutoff", 0, 0, cutoff);
		result.AlphaCutoff = cutoff;

		result.AlbedoTexture = ReadTextureReference(sourceMaterial, aiTextureType_DIFFUSE);
		result.NormalTexture = ReadTextureReference(sourceMaterial, aiTextureType_NORMALS);
		if (result.NormalTexture.Kind == TextureImportReferenceKind::None)
		{
			result.NormalTexture = ReadTextureReference(sourceMaterial, aiTextureType_HEIGHT);
		}

		// The bundled Assimp predates explicit PBR texture enums. FBX importers
		// commonly expose metallic/roughness as UNKNOWN (and sometimes put base
		// color there too), so classify every referenced texture by filename.
		for (int typeValue = static_cast<int>(aiTextureType_DIFFUSE);
			typeValue <= static_cast<int>(aiTextureType_UNKNOWN); ++typeValue)
		{
			const aiTextureType type = static_cast<aiTextureType>(typeValue);
			for (uint32_t textureIndex = 0; textureIndex < sourceMaterial->GetTextureCount(type); ++textureIndex)
			{
				aiString sourcePath;
				if (sourceMaterial->GetTexture(type, textureIndex, &sourcePath) != AI_SUCCESS)
				{
					continue;
				}

				std::string normalizedSourcePath = sourcePath.C_Str();
				std::replace(normalizedSourcePath.begin(), normalizedSourcePath.end(), '\\', '/');
				const std::string name = ToLowerAscii(std::filesystem::path(normalizedSourcePath).filename().string());
				const auto contains = [&name](const char* token) { return name.find(token) != std::string::npos; };
				const TextureImportReference texture = ReadTextureReference(sourceMaterial, type, textureIndex);
				if (texture.Kind == TextureImportReferenceKind::None)
				{
					continue;
				}

				if (result.OpacityTexture.Kind == TextureImportReferenceKind::None
					&& (contains("opacity") || contains("alpha_mask")))
				{
					result.OpacityTexture = texture;
					result.AlphaHint = AlphaModeHint::Masked;
				}
				else if (result.AlbedoTexture.Kind == TextureImportReferenceKind::None &&
					(contains("basecolor") || contains("base_color") || contains("albedo") || contains("diffuse")))
				{
					result.AlbedoTexture = texture;
				}
				else if (result.NormalTexture.Kind == TextureImportReferenceKind::None &&
					(contains("normal") || contains("_nrm") || contains("_nor")))
				{
					result.NormalTexture = texture;
				}
				else if (result.MetalnessTexture.Kind == TextureImportReferenceKind::None &&
					(contains("metalness") || contains("metallic") || contains("_metal")))
				{
					result.MetalnessTexture = texture;
				}
				else if (result.RoughnessTexture.Kind == TextureImportReferenceKind::None &&
					(contains("roughness") || contains("_rough")))
				{
					result.RoughnessTexture = texture;
				}
				else if (result.EmissiveTexture.Kind == TextureImportReferenceKind::None &&
					(contains("emissive") || contains("emission")))
				{
					result.EmissiveTexture = texture;
				}
				// Lumberyard-style combined "_Specular" map: R unused, G =
				// roughness, B = metalness (verified by decoding real Bistro
				// textures -- see docs/benchmarks/bistro-inspection.md). Only
				// takes the slot if the material has no dedicated metalness/
				// roughness map of its own.
				else if (result.MetalnessTexture.Kind == TextureImportReferenceKind::None &&
					result.RoughnessTexture.Kind == TextureImportReferenceKind::None &&
					(contains("specular") || contains("_spec")))
				{
					result.MetalnessTexture = texture;
					result.RoughnessTexture = texture;
					result.PackedSpecularGB = true;
				}
			}
		}

		if (mode == "OPAQUE" || blend)
		{
			result.AlphaHint = AlphaModeHint::Opaque;
		}

		return result;
	}

	bool AssimpGeometryImporterBackend::Import(const std::filesystem::path& filepath, bool optimizeMeshes, ImportedMeshGeometry& outGeometry)
	{
		AssimpLogStream::Initialize();

		Assimp::Importer importer;
		const aiScene* scene = importer.ReadFile(filepath.string(), GetMeshImportFlags(optimizeMeshes));
		if (!scene || !scene->HasMeshes())
		{
			NV_CORE_ERROR("Failed to load mesh file: {0}", filepath.string());
			return false;
		}

		// FBX stores geometry in the DCC tool's native modeling unit, not a fixed
		// unit, and (at least for this importer's default flags) Assimp does not
		// convert it -- a scene authored in meters (Bistro: UnitScaleFactor=100,
		// i.e. 100 of the file's own units per meter) comes back with raw vertex
		// positions still in those units. Baking 1/UnitScaleFactor into the root
		// transform (rather than rescaling every vertex) folds the conversion into
		// the same node-transform pipeline every other node offset already goes
		// through. Formats with no such metadata (glTF, OBJ -- Sponza, DamagedHelmet,
		// the Cerberus gun) read back 1.0 here and are completely unaffected.
		// Assimp's FBX importer stores this metadata value as a float (see
		// fbx_simple_property(UnitScaleFactor, float, 1) in FBXDocument.h), not a
		// double -- Get<T> checks the stored type exactly, so asking for a double
		// here always silently returns false (this is also why Assimp's own
		// internal up-axis/scale correction in FBXConverter.cpp, which makes the
		// same double-typed request, never actually applies for this vendored
		// Assimp version).
		float unitScaleFactor = 1.0f;
		if (!(scene->mMetaData && scene->mMetaData->Get("UnitScaleFactor", unitScaleFactor) && unitScaleFactor > 0.0f))
		{
			unitScaleFactor = 1.0f;
		}
		const glm::mat4 unitScaleTransform = glm::scale(glm::mat4(1.0f), glm::vec3(1.0f / unitScaleFactor));

		LoadGeometry(scene, outGeometry);
		TraverseNodes(outGeometry.Submeshes, scene->mRootNode, unitScaleTransform);

		uint32_t materialSlotCount = scene->HasMaterials() ? scene->mNumMaterials : 0;
		for (const Submesh& submesh : outGeometry.Submeshes)
		{
			materialSlotCount = std::max(materialSlotCount, submesh.MaterialIndex + 1);
		}
		materialSlotCount = std::max(materialSlotCount, 1u);

		outGeometry.Materials.reserve(materialSlotCount);
		for (uint32_t materialIndex = 0; materialIndex < materialSlotCount; materialIndex++)
		{
			aiMaterial* sourceMaterial = (scene->HasMaterials() && materialIndex < scene->mNumMaterials)
				? scene->mMaterials[materialIndex] : nullptr;
			outGeometry.Materials.push_back(ReadMaterial(sourceMaterial));
		}

		NV_CORE_TRACE("{0}: OptimizeMeshes={1} submeshes={2} vertices={3} indices={4}",
			filepath.string(), optimizeMeshes, outGeometry.Submeshes.size(), outGeometry.Vertices.size(), outGeometry.Indices.size());
		return true;
	}
}
