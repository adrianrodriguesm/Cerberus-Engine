#include "pch.h"
#include "Utils/SerializationUtils.h"
#include "Asset/AssetSerializer.h"
#include "Asset/AssetManager.h"
#include "Renderer/Core/RendererResources.h"
#include "Scene/Entity.h"
#include "Utils/FileSystem.h"
#include "Asset/AssetImporter.h"
#include "Asset/Assets/TextureAsset.h"
#include "Asset/Assets/InstanceBatchAsset.h"
#include "Asset/Geometry/NativeMeshFile.h"
#include "Renderer/Core/Renderer.h"
#include <fstream>
namespace cerberus
{
	void MeshSourceSerializer::Serialize(const AssetMetadata& metadata, const Ref<Asset>& asset)
	{
		const std::filesystem::path filepath = FileSystem::ResolveAssetPath(metadata.FilePath).string() + ".meta";
		YAML::Emitter out;
		out << YAML::BeginMap;
		out << YAML::Key << "MeshSourceImporter" << YAML::Value << YAML::BeginMap;
		out << YAML::Key << "Version" << YAML::Value << 2;

		Ref<MeshSource> meshSource = std::dynamic_pointer_cast<MeshSource>(asset);
		out << YAML::Key << "OptimizeMeshes" << YAML::Value << meshSource->GetOptimizeMeshes();
		out << YAML::Key << "Materials" << YAML::Value << YAML::BeginSeq;

		const auto& materialAssets = meshSource->GetMaterialsAsset();
		for (uint32_t materialSlot = 0; materialSlot < materialAssets.size(); materialSlot++)
		{
			if (!materialAssets[materialSlot] || !materialAssets[materialSlot]->Handle)
			{
				continue;
			}

			out << YAML::BeginMap;
			out << YAML::Key << "MaterialSlot" << YAML::Value << materialSlot;
			out << YAML::Key << "MaterialHandle" << YAML::Value << (uint64_t)materialAssets[materialSlot]->Handle;
			out << YAML::EndMap;
		}

		out << YAML::EndSeq;
		out << YAML::EndMap;
		out << YAML::EndMap;
		std::ofstream fout(filepath);
		fout << out.c_str();
		fout.close();

		// Geometry that has no original source file is persisted next to its .meta so a saved scene
		// can rebuild it without repeating the import.
		if (NativeMeshFile::IsNativeMeshPath(metadata.FilePath) && !meshSource->GetIndices().empty())
		{
			const std::filesystem::path geometryPath = FileSystem::ResolveAssetPath(metadata.FilePath);
			if (!NativeMeshFile::Write(geometryPath, *meshSource))
			{
				NV_CORE_ERROR("[MeshSource] Failed to write native geometry file '{0}'", geometryPath.string());
			}
		}
	}

	static MeshSourceProperties LoadMeshSourceImportSettings(const std::filesystem::path filepath)
	{
		std::filesystem::path metafilepath = FileSystem::ResolveAssetPath(filepath).string() + ".meta";
		// Verify if it is a valid filepath
		std::ifstream stream(metafilepath);
		if (!stream)
		{
			return MeshSourceProperties();
		}
		
		std::stringstream strStream;
		strStream << stream.rdbuf();

		YAML::Node data = YAML::Load(strStream.str());
		if(!data["MeshSourceImporter"])
		{
			return MeshSourceProperties();
		}

		const YAML::Node importerNode = data["MeshSourceImporter"];
		MeshSourceProperties meshSourceProp;

		// Version 2 persists the complete Assimp material table. This includes
		// material slots that are not currently referenced by a submesh.
		if (importerNode.IsMap())
		{
			// Absent on every .meta written before this existed -- defaults to
			// true there, matching the aiProcess_OptimizeMeshes-always-on behavior
			// those imports already happened with.
			if (importerNode["OptimizeMeshes"])
			{
				meshSourceProp.OptimizeMeshes = importerNode["OptimizeMeshes"].as<bool>();
			}

			const YAML::Node materials = importerNode["Materials"];
			if (materials && materials.IsSequence())
			{
				for (const auto& material : materials)
				{
					if (!material["MaterialSlot"] || !material["MaterialHandle"])
					{
						continue;
					}

					const uint32_t materialSlot = material["MaterialSlot"].as<uint32_t>();
					const AssetHandle materialHandle = material["MaterialHandle"].as<uint64_t>();
					if (materialHandle)
					{
						meshSourceProp.MaterialSlots[materialSlot] = materialHandle;
					}
				}
			}
		}
		// Version 1 stored only submeshes. Keep reading it so existing projects
		// migrate automatically when TryToLoadData serializes the MeshSource.
		else if (importerNode.IsSequence())
		{
			for (const auto& submesh : importerNode)
			{
				if (!submesh["SubmeshIndex"] || !submesh["MaterialHandle"])
				{
					continue;
				}

				const uint32_t submeshIndex = submesh["SubmeshIndex"].as<uint32_t>();
				const AssetHandle materialHandle = submesh["MaterialHandle"].as<uint64_t>();
				if (materialHandle)
				{
					meshSourceProp.SubmeshMaterials[submeshIndex] = materialHandle;
				}
			}
		}

		return meshSourceProp;
	}

	bool MeshSourceSerializer::TryToLoadData(const AssetMetadata& metadata, Ref<Asset>& asset)
	{
		// MeshSource Importer
		MeshSourceProperties meshSourceProperties = LoadMeshSourceImportSettings(metadata.FilePath);
		meshSourceProperties.Filepath = FileSystem::ResolveAssetPath(metadata.FilePath);

		if (NativeMeshFile::IsNativeMeshPath(metadata.FilePath))
		{
			ProcessedMeshGeometry geometry;
			std::string errorMessage;
			if (!NativeMeshFile::Read(meshSourceProperties.Filepath, geometry, errorMessage))
			{
				NV_CORE_ERROR("[MeshSource] Cannot load native geometry '{0}': {1}. Re-import the scene that produced it.",
					metadata.FilePath.string(), errorMessage);
				return false;
			}
			if (geometry.IsEmpty())
			{
				NV_CORE_ERROR("[MeshSource] Empty native geometry '{}'", metadata.FilePath.string());
				return false;
			}

			uint32_t missingMaterialSlots = 0;
			const Ref<MaterialAsset> defaultMaterial = RendererResources::GetDefaultPBRMaterial();
			for (uint32_t slot = 0; slot < geometry.Materials.size(); ++slot)
			{
				const auto slotEntry = meshSourceProperties.MaterialSlots.find(slot);
				Ref<MaterialAsset> material = slotEntry != meshSourceProperties.MaterialSlots.end()
					? AssetManager::GetAsset<MaterialAsset>(slotEntry->second)
					: nullptr;
				if (!material)
				{
					++missingMaterialSlots;
					material = defaultMaterial;
				}
				geometry.Materials[slot] = material;
			}
			if (missingMaterialSlots > 0)
			{
				NV_CORE_WARN("[MeshSource] '{0}': {1} of {2} material slot(s) unresolved; using the default material",
					metadata.FilePath.string(), missingMaterialSlots, geometry.Materials.size());
			}

			Ref<MeshSource> nativeMeshSource = CreateRef<MeshSource>(std::move(geometry));
			nativeMeshSource->m_Properties = meshSourceProperties;
			nativeMeshSource->Handle = metadata.Handle;
			asset = nativeMeshSource;
			return true;
		}

		Ref<MeshSource> meshSource = CreateRef<MeshSource>(meshSourceProperties);
		if (meshSource->GetIndices().empty())
		{
			NV_CORE_ERROR("[MeshSource] Failed to process geometry '{}'", metadata.FilePath.string());
			return false;
		}

		meshSource->Handle = metadata.Handle;
		asset = meshSource;
		AssetImporter::Serialize(asset);
		return true;
	}

	void MeshSerializer::Serialize(const AssetMetadata& metadata, const Ref<Asset>& asset)
	{
		Ref<Mesh> mesh = std::dynamic_pointer_cast<Mesh>(asset);
		YAML::Emitter out;
		out << YAML::BeginMap;
		out << YAML::Key << "Mesh";
		{
			out << YAML::BeginMap;
			out << YAML::Key << "MeshSource";
			out << YAML::Value << mesh->GetMeshSource()->Handle;
			out << YAML::EndMap;
		}
		out << YAML::EndMap;

		const std::filesystem::path serializePath = FileSystem::ResolveAssetPath(metadata.FilePath);
		NV_CORE_WARN("Serializing to {0}", serializePath.string());
		std::ofstream fout(serializePath);
		if (fout.good())
		{
			fout << out.c_str();
		}
		else
		{
			NV_CORE_ERROR("[Mesh] Cannot write '{0}'", serializePath.string());
		}
	}
	bool MeshSerializer::TryToLoadData(const AssetMetadata& metadata, Ref<Asset>& asset)
	{
		const std::filesystem::path filepath = FileSystem::ResolveAssetPath(metadata.FilePath);
		std::ifstream stream(filepath);
		if (!stream)
		{
			NV_CORE_ERROR("[Mesh] Cannot open '{0}'", filepath.string());
			return false;
		}
		std::stringstream strStream;
		strStream << stream.rdbuf();

		YAML::Node data = YAML::Load(strStream.str());
		if (!data["Mesh"])
		{
			return false;
		}

		YAML::Node rootNode = data["Mesh"];
		if (!rootNode["MeshSource"])
		{
			return false;
		}

		AssetHandle meshSourceHandle = 0;
		meshSourceHandle = rootNode["MeshSource"].as<uint64_t>();

		Ref<MeshSource> meshSource = AssetManager::GetAsset<MeshSource>(meshSourceHandle);
		if (!meshSource)
		{
			NV_CORE_ERROR("Invalid mesh source attache to {0}", filepath);
			return false;
		}
		Ref<Mesh> mesh = CreateRef<Mesh>(meshSource);
		mesh->Handle = metadata.Handle;
		asset = mesh;
		return true;
	}

	static void SerializeEntity(YAML::Emitter& out, Entity entity)
	{
		out << YAML::BeginMap; // Entity
		out << YAML::Key << "Entity" << YAML::Value << entity.GetComponent<IDComponent>().ID;

		{
			auto& relationship = entity.GetComponent<RelationshipComponent>();
			out << YAML::Key << "RelationshipComponent";
			out << YAML::BeginMap; // RelationshipComponent
			out << YAML::Key << "Parent" << YAML::Value << (uint64_t)relationship.Parent;
			out << YAML::Key << "Children" << YAML::Value << YAML::BeginSeq;
			for (UUID childID : relationship.Children)
			{
				out << (uint64_t)childID;
			}
			out << YAML::EndSeq;
			out << YAML::EndMap; // RelationshipComponent
		}

		if (entity.HasComponent<TagComponent>())
		{
			out << YAML::Key << "TagComponent";
			out << YAML::BeginMap; // TagComponent

			auto& tag = entity.GetComponent<TagComponent>().Tag;
			out << YAML::Key << "Tag" << YAML::Value << tag;

			out << YAML::EndMap; // TagComponent
		}

		if (entity.HasComponent<TransformComponent>())
		{
			out << YAML::Key << "TransformComponent";
			out << YAML::BeginMap; // TransformComponent

			auto& tc = entity.GetComponent<TransformComponent>();
			out << YAML::Key << "Translation" << YAML::Value << tc.GetTranslation();
			out << YAML::Key << "Rotation" << YAML::Value << tc.GetRotation();
			out << YAML::Key << "Scale" << YAML::Value << tc.GetScale();

			out << YAML::EndMap; // TransformComponent
		}

		if (entity.HasComponent<DirectionalLightComponent>())
		{
			out << YAML::Key << "DirectionalLightComponent";
			out << YAML::BeginMap; // DirectionalLightComponent
			auto& directionalLightComponent = entity.GetComponent<DirectionalLightComponent>();
			out << YAML::Key << "Radiance" << YAML::Value << directionalLightComponent.Radiance;
			out << YAML::Key << "Intensity" << YAML::Value << directionalLightComponent.Intensity;
			out << YAML::EndMap;
		}

		if (entity.HasComponent<MeshComponent>())
		{
			out << YAML::Key << "MeshComponent";
			out << YAML::BeginMap; // MeshComponent
			auto& meshComponent = entity.GetComponent<MeshComponent>();
			out << YAML::Key << "AssetHandle" << YAML::Value << meshComponent.MeshHandle;
			if (meshComponent.SubmeshIndex != -1)
			{
				out << YAML::Key << "SubmeshIndex" << YAML::Value << meshComponent.SubmeshIndex;
			}
			auto materialTable = meshComponent.MaterialTable;
			if (materialTable->GetMaterialCount() > 0)
			{
				out << YAML::Key << "MaterialTable" << YAML::Value << YAML::BeginMap; // MaterialTable
				Ref<MaterialAsset> defaultMaterial = RendererResources::GetDefaultPBRMaterial();
				for (uint32_t i = 0; i < materialTable->GetMaterialCount(); i++)
				{
					AssetHandle handle = 0;
					if (materialTable->HasMaterial(i))
					{
						const AssetHandle sourceHandle = materialTable->GetMaterial(i);
						Ref<MaterialAsset> material = AssetManager::GetAsset<MaterialAsset>(sourceHandle);
						if (material && material != defaultMaterial)
						{
							handle = material->Handle;
						}
					}
					out << YAML::Key << i << YAML::Value << handle;

				}

				out << YAML::EndMap; // MaterialTable
			}
			out << YAML::EndMap;
		}

		if (entity.HasComponent<InstancedMeshComponent>())
		{
			out << YAML::Key << "InstancedMeshComponent";
			out << YAML::BeginMap; // InstancedMeshComponent
			auto& instancedMeshComponent = entity.GetComponent<InstancedMeshComponent>();
			out << YAML::Key << "InstanceBatchHandle" << YAML::Value << instancedMeshComponent.InstanceBatchHandle;
			if (instancedMeshComponent.MaterialTable && instancedMeshComponent.MaterialTable->GetMaterialCount() > 0)
			{
				out << YAML::Key << "MaterialTable" << YAML::Value << YAML::BeginMap; // MaterialTable
				Ref<MaterialAsset> defaultMaterial = RendererResources::GetDefaultPBRMaterial();
				const auto& materialTable = instancedMeshComponent.MaterialTable;
				for (uint32_t i = 0; i < materialTable->GetMaterialCount(); i++)
				{
					AssetHandle handle = 0;
					if (materialTable->HasMaterial(i))
					{
						const AssetHandle sourceHandle = materialTable->GetMaterial(i);
						Ref<MaterialAsset> material = AssetManager::GetAsset<MaterialAsset>(sourceHandle);
						if (material && material != defaultMaterial)
						{
							handle = material->Handle;
						}
					}
					out << YAML::Key << i << YAML::Value << handle;
				}
				out << YAML::EndMap; // MaterialTable
			}
			out << YAML::EndMap;
		}

		if (entity.HasComponent<SkyLightComponent>())
		{
			out << YAML::Key << "SkyLightComponent";
			out << YAML::BeginMap; // SkyLightComponent
			auto& skyLightComponent = entity.GetComponent<SkyLightComponent>();
			out << YAML::Key << "AssetHandle" << YAML::Value << skyLightComponent.EnvironmentHandle;
			out << YAML::Key << "Intensity" << YAML::Value << skyLightComponent.Intensity;
			out << YAML::Key << "SampleLOD" << YAML::Value << skyLightComponent.SampleLOD;
			out << YAML::EndMap;
		}

		out << YAML::EndMap; // Entity
	}

	namespace
	{
		struct SceneDependencyReport
		{
			uint32_t MeshComponents = 0;
			uint32_t InstancedComponents = 0;
			uint64_t Instances = 0;
			uint32_t UnresolvedMeshes = 0;
			uint32_t UnresolvedBatches = 0;
			std::vector<std::string> Examples;

			uint32_t UnresolvedCount() const { return UnresolvedMeshes + UnresolvedBatches; }

			void NoteUnresolved(const std::string& entityName, const char* reason)
			{
				if (Examples.size() < 3)
				{
					Examples.push_back("'" + entityName + "' (" + reason + ")");
				}
			}
		};

		bool AssetFileExists(AssetHandle handle)
		{
			const AssetMetadata& metadata = AssetManager::GetMetadata(handle);
			return metadata.IsValid() && FileSystem::AssetPathExists(metadata.FilePath);
		}

		// A saved scene must be reloadable without the original import: every mesh and batch it names has
		// to resolve now and its persisted files have to exist.
		SceneDependencyReport CollectSceneDependencies(Scene& scene, entt::registry& registry)
		{
			SceneDependencyReport report;
			registry.view<MeshComponent>().each([&](entt::entity entityID, MeshComponent& component)
			{
				++report.MeshComponents;
				Entity entity = { entityID, &scene };
				Ref<Mesh> mesh = AssetManager::GetAsset<Mesh>(component.MeshHandle);
				if (!mesh || !mesh->GetMeshSource())
				{
					++report.UnresolvedMeshes;
					report.NoteUnresolved(entity.GetComponent<TagComponent>().Tag, "mesh handle does not resolve");
				}
				else if (!AssetFileExists(component.MeshHandle) || !AssetFileExists(mesh->GetMeshSource()->Handle))
				{
					++report.UnresolvedMeshes;
					report.NoteUnresolved(entity.GetComponent<TagComponent>().Tag, "mesh or mesh source file is missing on disk");
				}
			});
			registry.view<InstancedMeshComponent>().each([&](entt::entity entityID, InstancedMeshComponent& component)
			{
				++report.InstancedComponents;
				Entity entity = { entityID, &scene };
				Ref<InstanceBatchAsset> batch = AssetManager::GetAsset<InstanceBatchAsset>(component.InstanceBatchHandle);
				Ref<Mesh> mesh = batch ? AssetManager::GetAsset<Mesh>(batch->GetMeshHandle()) : nullptr;
				if (!batch || !mesh || !mesh->GetMeshSource())
				{
					++report.UnresolvedBatches;
					report.NoteUnresolved(entity.GetComponent<TagComponent>().Tag, "instance batch or its mesh does not resolve");
					return;
				}
				report.Instances += batch->GetTransforms().size();
				if (!AssetFileExists(component.InstanceBatchHandle) || !AssetFileExists(batch->GetMeshHandle()) || !AssetFileExists(mesh->GetMeshSource()->Handle))
				{
					++report.UnresolvedBatches;
					report.NoteUnresolved(entity.GetComponent<TagComponent>().Tag, "batch, mesh or mesh source file is missing on disk");
				}
			});
			return report;
		}
	}

	void SceneSerializer::Serialize(const AssetMetadata& metadata, const Ref<Asset>& asset)
	{
		Ref<Scene> scene = std::dynamic_pointer_cast<Scene>(asset);
		if (!scene)
		{
			NV_CORE_ERROR("Cannot serialize a null or non-Scene asset");
			return;
		}

		const std::filesystem::path filepath = FileSystem::ResolveProjectPath(metadata.FilePath);
		if (filepath.empty())
		{
			NV_CORE_ERROR("Cannot serialize scene '{0}': invalid asset path", scene->m_Name);
			return;
		}

		YAML::Emitter out;
		out << YAML::BeginMap;
		out << YAML::Key << "Scene" << YAML::Value << scene->m_Name;
		out << YAML::Key << "Renderer" << YAML::Value << std::string(SceneRendererTypeToString(scene->m_RendererType));
		if (scene->m_HasEditorCameraPose)
		{
			out << YAML::Key << "EditorCamera" << YAML::Value << YAML::BeginMap;
			out << YAML::Key << "Position" << YAML::Value << scene->m_EditorCameraPosition;
			out << YAML::Key << "Yaw" << YAML::Value << scene->m_EditorCameraYaw;
			out << YAML::Key << "Pitch" << YAML::Value << scene->m_EditorCameraPitch;
			out << YAML::EndMap;
		}
		out << YAML::Key << "Entities" << YAML::Value << YAML::BeginSeq;
		scene->m_Registry.each([&](auto entityID)
		{
			Entity entity = { entityID, scene.get() };
			if (!entity)
			{
				return;
			}

			SerializeEntity(out, entity);
		});
		out << YAML::EndSeq;
		out << YAML::EndMap;

		std::error_code directoryError;
		if (filepath.has_parent_path())
		{
			std::filesystem::create_directories(filepath.parent_path(), directoryError);
		}
		if (directoryError)
		{
			NV_CORE_ERROR("Cannot create scene directory '{0}': {1}",
				filepath.parent_path().string(), directoryError.message());
			return;
		}

		const SceneDependencyReport dependencies = CollectSceneDependencies(*scene, scene->m_Registry);

		// Write beside the target and rename, so a failed save never destroys the previous file.
		const std::filesystem::path temporaryPath = filepath.string() + ".tmp";
		{
			std::ofstream fout(temporaryPath, std::ios::out | std::ios::trunc);
			if (!fout.is_open())
			{
				AssetImporter::RecordSerializeFailure("scene '" + scene->m_Name + "' cannot be opened for writing: " + temporaryPath.string());
				return;
			}

			fout << out.c_str();
			fout.flush();
			if (!fout.good())
			{
				AssetImporter::RecordSerializeFailure("scene '" + scene->m_Name + "' could not be written completely: " + temporaryPath.string());
				return;
			}
		}

		std::error_code renameError;
		std::filesystem::rename(temporaryPath, filepath, renameError);
		if (renameError)
		{
			std::filesystem::remove(filepath, renameError);
			std::filesystem::rename(temporaryPath, filepath, renameError);
		}
		if (renameError)
		{
			AssetImporter::RecordSerializeFailure("scene '" + scene->m_Name + "' could not replace '" + filepath.string() + "': " + renameError.message());
			return;
		}

		NV_CORE_INFO("Serialized scene '{0}' to '{1}': {2} mesh components, {3} instanced components ({4} instances)",
			scene->m_Name, filepath.string(), dependencies.MeshComponents, dependencies.InstancedComponents, dependencies.Instances);
		if (dependencies.UnresolvedCount() > 0)
		{
			std::string examples;
			for (const std::string& example : dependencies.Examples)
			{
				examples += (examples.empty() ? " e.g. " : ", ") + example;
			}
			AssetImporter::RecordSerializeFailure("scene '" + scene->m_Name + "' was saved with " + std::to_string(dependencies.UnresolvedMeshes) +
				" mesh and " + std::to_string(dependencies.UnresolvedBatches) + " instance batch reference(s) that will not reload" + examples);
		}
	}

	namespace
	{
		// One summary per scene load instead of a line per entity: a scene can hold tens of thousands of them.
		struct SceneLoadReport
		{
			uint32_t Entities = 0;
			uint32_t MeshComponents = 0;
			uint32_t InstancedComponents = 0;
			uint32_t MaterialSlotReferences = 0;
			std::unordered_set<uint64_t> MissingMeshHandles;
			std::unordered_set<uint64_t> MissingBatchHandles;
			std::unordered_set<uint64_t> MissingMaterialHandles;

			static void AppendExamples(std::string& text, const std::unordered_set<uint64_t>& handles)
			{
				uint32_t listed = 0;
				for (uint64_t handle : handles)
				{
					text += (listed == 0 ? " e.g. " : ", ") + std::to_string(handle);
					if (++listed == 3)
					{
						break;
					}
				}
			}

			void Log(const std::string& sceneName) const
			{
				NV_CORE_INFO("[Scene] '{0}' deserialized: {1} entities, {2} mesh components, {3} instanced components, {4} material slot references",
					sceneName, Entities, MeshComponents, InstancedComponents, MaterialSlotReferences);
				if (MissingMeshHandles.empty() && MissingBatchHandles.empty() && MissingMaterialHandles.empty())
				{
					return;
				}

				std::string meshExamples, batchExamples, materialExamples;
				AppendExamples(meshExamples, MissingMeshHandles);
				AppendExamples(batchExamples, MissingBatchHandles);
				AppendExamples(materialExamples, MissingMaterialHandles);
				NV_CORE_ERROR("[Scene] '{0}' references handles missing from the asset registry: {1} mesh{2}; {3} instance batch{4}; {5} material{6}",
					sceneName, MissingMeshHandles.size(), meshExamples, MissingBatchHandles.size(), batchExamples,
					MissingMaterialHandles.size(), materialExamples);
			}
		};
	}

	bool SceneSerializer::TryToLoadData(const AssetMetadata& metadata, Ref<Asset>& asset)
	{
		const std::filesystem::path filepath = FileSystem::ResolveProjectPath(metadata.FilePath);
		YAML::Node data = YAML::LoadFile(filepath.string());
		if (!data["Scene"])
		{
			return false;
		}

		std::string sceneName = data["Scene"].as<std::string>();
		Ref<Scene> scene = CreateRef<Scene>(sceneName);
		if (data["Renderer"])
		{
			scene->m_RendererType = SceneRendererTypeFromString(data["Renderer"].as<std::string>());
		}

		if (auto editorCamera = data["EditorCamera"])
		{
			scene->m_EditorCameraPosition = editorCamera["Position"].as<glm::vec3>(scene->m_EditorCameraPosition);
			scene->m_EditorCameraYaw = editorCamera["Yaw"].as<float>(scene->m_EditorCameraYaw);
			scene->m_EditorCameraPitch = editorCamera["Pitch"].as<float>(scene->m_EditorCameraPitch);
			scene->m_HasEditorCameraPose = true;
		}

		NV_CORE_TRACE("Deserializing scene '{0}'", sceneName);

		SceneLoadReport loadReport;
		auto entities = data["Entities"];
		if (entities)
		{
			for (auto entity : entities)
			{
				++loadReport.Entities;
				uint64_t uuid = entity["Entity"].as<uint64_t>();

				std::string name;
				auto tagComponent = entity["TagComponent"];
				if (tagComponent)
				{
					name = tagComponent["Tag"].as<std::string>();
				}

				NV_CORE_TRACE("Deserialized entity with ID = {0}, name = {1}", uuid, name);

				// CreateEntityWithUUID (not CreateEntity + overwriting the ID
				// afterward) so Scene::m_EntityMap is keyed by the real UUID from
				// the moment the entity exists -- RelationshipComponent below
				// references other entities by this same UUID.
				Entity deserializedEntity = scene->CreateEntityWithUUID(UUID(uuid), name);

				auto relationshipComponent = entity["RelationshipComponent"];
				if (relationshipComponent)
				{
					auto& rc = deserializedEntity.GetComponent<RelationshipComponent>();
					if (relationshipComponent["Parent"])
					{
						rc.Parent = UUID(relationshipComponent["Parent"].as<uint64_t>());
					}
					if (relationshipComponent["Children"])
					{
						for (auto childNode : relationshipComponent["Children"])
						{
							rc.Children.push_back(UUID(childNode.as<uint64_t>()));
						}
					}
				}

				auto transformComponent = entity["TransformComponent"];
				if (transformComponent)
				{
					// Entities always have transforms
					auto& tc = deserializedEntity.GetComponent<TransformComponent>();
					tc.SetTranslation(transformComponent["Translation"].as<glm::vec3>());
					tc.SetRotation(transformComponent["Rotation"].as<glm::vec3>());
					tc.SetScale(transformComponent["Scale"].as<glm::vec3>());
				}

				auto meshComponent = entity["MeshComponent"];
				if (meshComponent)
				{
					auto& mc = deserializedEntity.AddComponent<MeshComponent>();
					mc.MeshHandle = meshComponent["AssetHandle"].as<uint64_t>();
					++loadReport.MeshComponents;
					if (!AssetManager::IsAssetHandleValid(mc.MeshHandle))
					{
						loadReport.MissingMeshHandles.insert(static_cast<uint64_t>(mc.MeshHandle));
					}
					mc.SubmeshIndex = meshComponent["SubmeshIndex"] ? meshComponent["SubmeshIndex"].as<int32_t>() : -1;
					mc.MaterialTable = CreateRef<MaterialTable>();
					if (meshComponent["MaterialTable"])
					{
						YAML::Node materialTableNode = meshComponent["MaterialTable"];
						for (auto materialEntry : materialTableNode)
						{
							uint32_t index = materialEntry.first.as<uint32_t>();
							AssetHandle materialAssetHandle = materialEntry.second.as<AssetHandle>();
							++loadReport.MaterialSlotReferences;
							if (materialAssetHandle && !AssetManager::IsAssetHandleValid(materialAssetHandle))
							{
								loadReport.MissingMaterialHandles.insert(static_cast<uint64_t>(materialAssetHandle));
							}
							if (materialAssetHandle && AssetManager::IsAssetHandleValid(materialAssetHandle))
							{
								mc.MaterialTable->SetMaterial(index, materialAssetHandle);
							}
							else
							{
								mc.MaterialTable->SetMaterial(index, 0);
							}
						}
					}

				}

				auto instancedMeshComponent = entity["InstancedMeshComponent"];
				if (instancedMeshComponent)
				{
					auto& imc = deserializedEntity.AddComponent<InstancedMeshComponent>();
					const AssetHandle instanceBatchHandle = instancedMeshComponent["InstanceBatchHandle"].as<uint64_t>();
					++loadReport.InstancedComponents;
					if (!AssetManager::IsAssetHandleValid(instanceBatchHandle))
					{
						loadReport.MissingBatchHandles.insert(static_cast<uint64_t>(instanceBatchHandle));
					}
					imc.InstanceBatchHandle = AssetManager::IsAssetHandleValid(instanceBatchHandle) ? instanceBatchHandle : AssetHandle(0);
					if (instancedMeshComponent["MaterialTable"])
					{
						imc.MaterialTable = CreateRef<MaterialTable>();
						YAML::Node materialTableNode = instancedMeshComponent["MaterialTable"];
						for (auto materialEntry : materialTableNode)
						{
							uint32_t index = materialEntry.first.as<uint32_t>();
							AssetHandle materialAssetHandle = materialEntry.second.as<AssetHandle>();
							++loadReport.MaterialSlotReferences;
							if (materialAssetHandle && !AssetManager::IsAssetHandleValid(materialAssetHandle))
							{
								loadReport.MissingMaterialHandles.insert(static_cast<uint64_t>(materialAssetHandle));
							}
							if (materialAssetHandle && AssetManager::IsAssetHandleValid(materialAssetHandle))
							{
								imc.MaterialTable->SetMaterial(index, materialAssetHandle);
							}
							else
							{
								imc.MaterialTable->SetMaterial(index, 0);
							}
						}
					}
				}

				auto skyLightComponent = entity["SkyLightComponent"];
				if (skyLightComponent)
				{
					auto& slc = deserializedEntity.AddComponent<SkyLightComponent>();

					const AssetHandle assetHandle = skyLightComponent["AssetHandle"]
						? skyLightComponent["AssetHandle"].as<AssetHandle>()
						: AssetHandle(0);
					slc.EnvironmentHandle = AssetManager::IsAssetHandleValid(assetHandle)
						? assetHandle
						: AssetHandle(0);
					if (skyLightComponent["Intensity"])
					{
						slc.Intensity = skyLightComponent["Intensity"].as<float>();
					}

					if (skyLightComponent["SampleLOD"])
					{
						slc.SampleLOD = skyLightComponent["SampleLOD"].as<uint32_t>();
					}
				}

				auto directionalLightComponent = entity["DirectionalLightComponent"];
				if (directionalLightComponent)
				{
					auto& dlc = deserializedEntity.AddComponent<DirectionalLightComponent>();
					if (directionalLightComponent["Intensity"])
					{
						dlc.Intensity = directionalLightComponent["Intensity"].as<float>();
					}

					if (directionalLightComponent["Radiance"])
					{
						dlc.Radiance = directionalLightComponent["Radiance"].as<glm::vec3>();
					}
				}
			}
		}

		loadReport.Log(metadata.FilePath.stem().string());
		scene->SetName(metadata.FilePath.stem().string());
		scene->Handle = metadata.Handle;
		asset = scene;
		return true;
	}


	bool EnvironmentMapSerializer::TryToLoadData(const AssetMetadata& metadata, Ref<Asset>& asset)
	{
		const std::filesystem::path filepath = FileSystem::ResolveAssetPath(metadata.FilePath);

		Ref<EnvironmentMap> environment = Renderer::CreateEnvironmentMap(filepath.string());
		if (!environment)
		{
			return false;
		}

		environment->Handle = metadata.Handle;
		asset = environment;

		return true;
	}
	void MaterialSerializer::Serialize(const AssetMetadata& metadata, const Ref<Asset>& asset)
	{
		Ref<MaterialAsset> material = std::dynamic_pointer_cast<MaterialAsset>(asset);

		YAML::Emitter out;
		out << YAML::BeginMap; // Material
		out << YAML::Key << "Material";
		{
			out << YAML::BeginMap;

			out << YAML::Key << "AlbedoColor" << YAML::Value << material->GetAlbedoColor();
			out << YAML::Key << "UseNormalMap" << YAML::Value << material->IsUsingNormalMap();
			out << YAML::Key << "Metalness" << YAML::Value << material->GetMetalness();
			out << YAML::Key << "Roughness" << YAML::Value << material->GetRoughness();
			out << YAML::Key << "Emission" << YAML::Value << material->GetEmission();
			out << YAML::Key << "EmissiveColor" << YAML::Value << material->GetEmissiveColor();
			out << YAML::Key << "AlphaMode" << YAML::Value << (material->GetAlphaMode() == AlphaMode::Masked ? "Masked" : "Opaque");
			out << YAML::Key << "AlphaCutoff" << YAML::Value << material->GetAlphaCutoff();
			out << YAML::Key << "TwoSided" << YAML::Value << material->IsTwoSided();
			out << YAML::Key << "AlphaPropertiesImported" << YAML::Value << material->HasImportedAlphaProperties();
			out << YAML::Key << "OpacityMapHandle" << YAML::Value << (uint64_t)material->GetOpacityMapHandle();
			out << YAML::Key << "PackedSpecularGB" << YAML::Value << material->IsPackedSpecularGB();
			out << YAML::Key << "ReconstructNormalZ" << YAML::Value << material->ShouldReconstructNormalZ();

			// Texture asset handles. Runtime GPU texture handles / bindless indices are created later by RenderScene/MaterialProxy.
			out << YAML::Key << "AlbedoMapHandle" << YAML::Value << (uint64_t)material->GetAlbedoMapHandle();
			out << YAML::Key << "NormalMapHandle" << YAML::Value << (uint64_t)material->GetNormalMapHandle();
			out << YAML::Key << "MetalnessMapHandle" << YAML::Value << (uint64_t)material->GetMetalnessMapHandle();
			out << YAML::Key << "RoughnessMapHandle" << YAML::Value << (uint64_t)material->GetRoughnessMapHandle();
			out << YAML::Key << "EmissiveMapHandle" << YAML::Value << (uint64_t)material->GetEmissiveMapHandle();

			out << YAML::EndMap;
		}
		out << YAML::EndMap; // Material

		const std::filesystem::path materialPath = FileSystem::ResolveAssetPath(metadata.FilePath);
		std::ofstream fout(materialPath);
		if (!fout.good())
		{
			NV_CORE_ERROR("[Material] Cannot write '{0}'", materialPath.string());
			return;
		}
		fout << out.c_str();
	}

	bool MaterialSerializer::TryToLoadData(const AssetMetadata& metadata, Ref<Asset>& asset)
	{
		const std::string filepath = FileSystem::ResolveAssetPath(metadata.FilePath).string();
		YAML::Node data = YAML::LoadFile(filepath);
		if (!data["Material"])
		{
			return false;
		}

		Ref<MaterialAsset> material = CreateRef<MaterialAsset>(metadata.FilePath.stem().string());
		YAML::Node rootNode = data["Material"];
		if (rootNode["AlphaMode"])
		{
			material->SetAlphaMode(rootNode["AlphaMode"].as<std::string>() == "Masked" ? AlphaMode::Masked : AlphaMode::Opaque);
		}
		if (rootNode["AlphaCutoff"])
		{
			material->SetAlphaCutoff(rootNode["AlphaCutoff"].as<float>());
		}
		if (rootNode["TwoSided"])
		{
			material->SetTwoSided(rootNode["TwoSided"].as<bool>());
		}
		material->SetAlphaPropertiesImported(rootNode["AlphaPropertiesImported"]
			? rootNode["AlphaPropertiesImported"].as<bool>() : bool(rootNode["AlphaMode"]));
		if (rootNode["OpacityMapHandle"])
		{
			material->SetOpacityMap(rootNode["OpacityMapHandle"].as<uint64_t>());
		}

		if (rootNode["AlbedoColor"])
		{
			material->SetAlbedoColor(rootNode["AlbedoColor"].as<glm::vec3>());
		}

		if (rootNode["Metalness"])
		{
			material->SetMetalness(rootNode["Metalness"].as<float>());
		}

		if (rootNode["Roughness"])
		{
			material->SetRoughness(rootNode["Roughness"].as<float>());
		}

		if (rootNode["Emission"])
		{
			material->SetEmission(rootNode["Emission"].as<float>());
		}

		if (rootNode["EmissiveColor"])
		{
			material->SetEmissiveColor(rootNode["EmissiveColor"].as<glm::vec3>());
		}

		// Absent on every material serialized before these existed -- default
		// false there, matching the unpacked/stored-Z behavior they already render with.
		if (rootNode["PackedSpecularGB"])
		{
			material->SetPackedSpecularGB(rootNode["PackedSpecularGB"].as<bool>());
		}

		if (rootNode["ReconstructNormalZ"])
		{
			material->SetReconstructNormalZ(rootNode["ReconstructNormalZ"].as<bool>());
		}

		if (rootNode["AlbedoMapHandle"])
		{
			material->SetAlbedoMap((AssetHandle)rootNode["AlbedoMapHandle"].as<uint64_t>());
		}

		if (rootNode["NormalMapHandle"])
		{
			material->SetNormalMap((AssetHandle)rootNode["NormalMapHandle"].as<uint64_t>());
		}

		if (rootNode["MetalnessMapHandle"])
		{
			material->SetMetalnessMap((AssetHandle)rootNode["MetalnessMapHandle"].as<uint64_t>());
		}

		if (rootNode["RoughnessMapHandle"])
		{
			material->SetRoughnessMap((AssetHandle)rootNode["RoughnessMapHandle"].as<uint64_t>());
		}

		if (rootNode["EmissiveMapHandle"])
		{
			material->SetEmissiveMap((AssetHandle)rootNode["EmissiveMapHandle"].as<uint64_t>());
		}

		// SetNormalMap enables normal sampling for newly assigned textures. Restore
		// the serialized user toggle afterwards so a present-but-disabled normal map
		// remains disabled across save/load.
		if (rootNode["UseNormalMap"])
		{
			material->SetUseNormalMap(rootNode["UseNormalMap"].as<bool>());
		}

		material->Handle = metadata.Handle;
		asset = material;
		return true;
	}

	void TextureSerializer::Serialize(const AssetMetadata& metadata, const Ref<Asset>& asset)
	{
		Ref<TextureAsset> texture = std::dynamic_pointer_cast<TextureAsset>(asset);
		CORE_ASSERT(texture, "TextureSerializer received a non-TextureAsset resource");
		const TextureMetadata& textureMetadata = texture->GetTextureMetadata();
		const std::filesystem::path filepath = FileSystem::ResolveAssetPath(metadata.FilePath).string() + ".meta";
		YAML::Emitter out;
		out << YAML::BeginMap; // Texture2D
		out << YAML::Key << "TextureImporter";
		{
			out << YAML::BeginMap;
			out << YAML::Key << "Name" << YAML::Value << textureMetadata.DebugName;
			out << YAML::Key << "GeneratesMips" << YAML::Value << textureMetadata.GenerateMips;
			out << YAML::Key << "SRGB" << YAML::Value << textureMetadata.SRGB;
			out << YAML::Key << "SamplerWrap" << YAML::Value << utils::SamplerWrapToString(textureMetadata.SamplerWrap);
			out << YAML::Key << "SamplerFilter" << YAML::Value << utils::SamplerFilterToString(textureMetadata.SamplerFilter);
			out << YAML::Key << "Anisotropy" << YAML::Value << textureMetadata.Anisotropy;
			out << YAML::EndMap;
		}
		out << YAML::EndMap; // Texture2D

		std::ofstream fout(filepath);
		fout << out.c_str();
	}

	static TextureProperties LoadTextureImportSettings(const std::filesystem::path filepath)
	{
		std::filesystem::path metafilepath = FileSystem::ResolveAssetPath(filepath).string() + ".meta";
		// Verify if it is a valid filepath
		std::ifstream stream(metafilepath);
		if (!stream)
		{
			return TextureProperties();
		}

		std::stringstream strStream;
		strStream << stream.rdbuf();

		YAML::Node data = YAML::Load(strStream.str());
		if (!data["TextureImporter"])
		{
			return TextureProperties();
		}

		YAML::Node rootNode = data["TextureImporter"];
		TextureProperties properties;
		properties.DebugName = rootNode["Name"].as<std::string>();
		properties.GenerateMips = rootNode["GeneratesMips"].as<bool>();
		properties.SRGB = rootNode["SRGB"].as<bool>();
		properties.SamplerWrap = utils::SamplerWrapFromString(rootNode["SamplerWrap"].as<std::string>());
		properties.SamplerFilter = utils::SamplerFilterFromString(rootNode["SamplerFilter"].as<std::string>());
		properties.Anisotropy = rootNode["Anisotropy"].as<bool>();

		return properties;
	}

	bool TextureSerializer::TryToLoadData(const AssetMetadata& metadata, Ref<Asset>& asset)
	{
		TextureProperties textureProp = LoadTextureImportSettings(metadata.FilePath);

		TextureMetadata textureMetadata;
		textureMetadata.DebugName = textureProp.DebugName == "None"
			? metadata.FilePath.stem().string()
			: textureProp.DebugName;
		textureMetadata.FilePath = FileSystem::ResolveAssetPath(metadata.FilePath);
		textureMetadata.TextureType = TextureType::Texture2D;
		textureMetadata.SamplerWrap = textureProp.SamplerWrap;
		textureMetadata.SamplerFilter = textureProp.SamplerFilter;
		textureMetadata.GenerateMips = textureProp.GenerateMips;
		textureMetadata.SRGB = textureProp.SRGB;
		textureMetadata.Storage = textureProp.Storage;
		textureMetadata.Anisotropy = textureProp.Anisotropy;

		Ref<TextureAsset> texture = CreateRef<TextureAsset>(textureMetadata);

		texture->Handle = metadata.Handle;
		asset = texture;

		return texture->Loaded();
	}

	namespace
	{
		// Bumped if InstanceTransform's layout or this header ever changes.
		constexpr uint32_t InstanceBatchFormatVersion = 1;
		constexpr uint32_t InstanceBatchMagic = 0x42414943; // "CIAB" little-endian, read as bytes below.

		struct InstanceBatchFileHeader
		{
			uint32_t Magic = InstanceBatchMagic;
			uint32_t Version = InstanceBatchFormatVersion;
			uint64_t MeshHandle = 0;
			uint64_t InstanceCount = 0;
		};
	}

	void InstanceBatchAssetSerializer::Serialize(const AssetMetadata& metadata, const Ref<Asset>& asset)
	{
		Ref<InstanceBatchAsset> batch = std::dynamic_pointer_cast<InstanceBatchAsset>(asset);

		InstanceBatchFileHeader header;
		header.MeshHandle = static_cast<uint64_t>(batch->GetMeshHandle());
		header.InstanceCount = batch->GetTransforms().size();

		std::ofstream fout(FileSystem::ResolveAssetPath(metadata.FilePath), std::ios::binary);
		if (!fout.good())
		{
			NV_CORE_ERROR("[InstanceBatch] Cannot write '{0}'", metadata.FilePath.string());
			return;
		}

		fout.write(reinterpret_cast<const char*>(&header), sizeof(header));
		if (header.InstanceCount > 0)
		{
			fout.write(reinterpret_cast<const char*>(batch->GetTransforms().data()),
				static_cast<std::streamsize>(header.InstanceCount * sizeof(InstanceTransform)));
		}
	}

	bool InstanceBatchAssetSerializer::TryToLoadData(const AssetMetadata& metadata, Ref<Asset>& asset)
	{
		std::ifstream fin(FileSystem::ResolveAssetPath(metadata.FilePath), std::ios::binary);
		if (!fin.good())
		{
			return false;
		}

		InstanceBatchFileHeader header;
		fin.read(reinterpret_cast<char*>(&header), sizeof(header));
		if (!fin.good() || header.Magic != InstanceBatchMagic || header.Version != InstanceBatchFormatVersion)
		{
			NV_CORE_ERROR("'{0}' is not a valid InstanceBatch file (bad header)", metadata.FilePath.string());
			return false;
		}

		std::vector<InstanceTransform> transforms(header.InstanceCount);
		if (header.InstanceCount > 0)
		{
			fin.read(reinterpret_cast<char*>(transforms.data()),
				static_cast<std::streamsize>(header.InstanceCount * sizeof(InstanceTransform)));
			if (!fin.good())
			{
				NV_CORE_ERROR("'{0}' is truncated (expected {1} instances)", metadata.FilePath.string(), header.InstanceCount);
				return false;
			}
		}

		Ref<InstanceBatchAsset> batch = CreateRef<InstanceBatchAsset>(static_cast<AssetHandle>(header.MeshHandle), std::move(transforms));
		batch->Handle = metadata.Handle;
		asset = batch;
		return true;
	}
}
