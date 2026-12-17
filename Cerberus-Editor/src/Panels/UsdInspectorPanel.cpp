#include "pch.h"
#include "UsdInspectorPanel.h"

#include "Asset/AssetManager.h"
#include "Utils/FileDialogs.h"

#include <imgui/imgui.h>

#include <algorithm>
#include <cctype>

namespace cerberus
{
	static bool HasUsdExtension(const std::filesystem::path& path)
	{
		std::string extension = path.extension().string();
		std::transform(extension.begin(), extension.end(), extension.begin(),
			[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return extension == ".usd" || extension == ".usda" || extension == ".usdc" || extension == ".usdz";
	}

	void UsdInspectorPanel::OnImGuiRender(bool& isOpen)
	{
		if (!ImGui::Begin("USD Stage Inspector", &isOpen))
		{
			ImGui::End();
			return;
		}

		ImGui::TextWrapped("Read-only: opens a stage and reports prim/geometry/instancing/material "
			"statistics. Does not import geometry or allocate GPU resources.");
		ImGui::Separator();

		ImGui::InputText("##UsdFilePath", m_FilePathBuffer, sizeof(m_FilePathBuffer));

		// Reuses the Content Browser's own drag-drop payload ("asset_payload",
		// an AssetHandle) -- no USD-specific drag-drop mechanism.
		if (ImGui::BeginDragDropTarget())
		{
			if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("asset_payload"))
			{
				const AssetHandle droppedHandle = *static_cast<const AssetHandle*>(payload->Data);
				const std::filesystem::path& droppedPath = AssetManager::GetMetadata(droppedHandle).FilePath;
				if (HasUsdExtension(droppedPath))
				{
					const std::string pathString = FileSystem::ResolveAssetPath(droppedPath).string();
					strncpy_s(m_FilePathBuffer, pathString.c_str(), sizeof(m_FilePathBuffer) - 1);
				}
			}
			ImGui::EndDragDropTarget();
		}

		ImGui::SameLine();
		// Reuses the engine's existing native file dialog, filtered to USD's
		// own extensions -- no USD-specific file-picking mechanism.
		if (ImGui::Button("Browse..."))
		{
			const std::string selectedPath = FileDialogs::OpenFile("USD Files (*.usd;*.usda;*.usdc;*.usdz)\0*.usd;*.usda;*.usdc;*.usdz\0");
			if (!selectedPath.empty())
			{
				strncpy_s(m_FilePathBuffer, selectedPath.c_str(), sizeof(m_FilePathBuffer) - 1);
			}
		}
		ImGui::SameLine();
		const bool inspectRequested = ImGui::Button("Inspect");

		if (inspectRequested && m_FilePathBuffer[0] != '\0')
		{
			m_LastReport = UsdStageInspector::Inspect(m_FilePathBuffer);
			m_HasRunOnce = true;
		}

		ImGui::Separator();

		if (m_HasRunOnce)
		{
			const std::string reportText = m_LastReport.ToReportString();
			ImGui::InputTextMultiline("##UsdInspectionReport", const_cast<char*>(reportText.c_str()),
				reportText.size() + 1, ImVec2(-1.0f, -1.0f), ImGuiInputTextFlags_ReadOnly);
		}
		else
		{
			ImGui::TextDisabled("No inspection run yet.");
		}

		ImGui::End();
	}
}
