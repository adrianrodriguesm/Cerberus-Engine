#pragma once
#include "EditorPanel.h"
#include "Asset/USD/UsdStageInspector.h"

namespace cerberus
{
	// Read-only USD stage inspection without scene import or GPU allocation.
	class UsdInspectorPanel final : public EditorPanel
	{
	public:
		void Shutdown() override {}
		void OnImGuiRender(bool& isOpen) override;

	private:
		char m_FilePathBuffer[512] = {};
		UsdInspectionReport m_LastReport;
		bool m_HasRunOnce = false;
	};
}
