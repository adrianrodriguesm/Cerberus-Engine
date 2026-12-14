#include "pch.h"
#include "Profiler.h"
#include "Core/Log.h"

#include <chrono>
#include <iomanip>
#include <sstream>

#include "Renderer/RHI/Command/CommandBuffer.h"
#include "Renderer/SceneRenderer/SceneRenderer.h"

#include <imgui/imgui.h>

namespace cerberus
{
	namespace
	{
		bool s_Enabled = true;
		// Root-level scopes for the frame currently being recorded.
		std::vector<CPUProfileEntry> s_RootEntries;
		// Root-level scopes from the last fully completed frame -- what
		// OnImGuiRender actually reads. Profiler::OnImGuiRender is drawn from
		// ImGuiRenderer::Render(), which runs before LayerUpdate/FrameSubmit/
		// Present in the same frame, so reading s_RootEntries directly would
		// only ever show whatever happened to run earlier in that same,
		// still-in-progress frame. Swapped in at the next BeginFrame(): one
		// frame of lag, but always the complete tree, the same tradeoff GPU
		// timestamp results already have.
		std::vector<CPUProfileEntry> s_DisplayEntries;
		// One entry per currently-active ProfileScope, each holding the
		// children collected for it so far. The scope that's about to close
		// is always s_ChildStack.back(); its parent (if any) is whichever
		// vector is now on top after popping it off.
		std::vector<std::vector<CPUProfileEntry>> s_ChildStack;
	}

	bool Profiler::IsEnabled()
	{
		return s_Enabled;
	}

	void Profiler::SetEnabled(bool enabled)
	{
		s_Enabled = enabled;
	}

	void Profiler::BeginFrame()
	{
		s_DisplayEntries.swap(s_RootEntries);
		s_RootEntries.clear();
		// Scopes always destruct before the frame that constructed them ends,
		// so this should already be empty; cleared defensively in case
		// profiling was toggled off mid-scope last frame (see ProfileScope).
		s_ChildStack.clear();
	}

	std::span<const CPUProfileEntry> Profiler::GetCPUEntries()
	{
		return s_DisplayEntries;
	}

	float Profiler::GetCPUTotalMilliseconds()
	{
		float total = 0.0f;
		for (const CPUProfileEntry& entry : s_DisplayEntries)
		{
			total += entry.Milliseconds;
		}
		return total;
	}

	void Profiler::PushScope()
	{
		s_ChildStack.emplace_back();
	}

	void Profiler::PopScope(const char* name, float milliseconds)
	{
		CPUProfileEntry entry{ name, milliseconds, std::move(s_ChildStack.back()) };
		s_ChildStack.pop_back();

		std::vector<CPUProfileEntry>& target = s_ChildStack.empty() ? s_RootEntries : s_ChildStack.back();
		target.push_back(std::move(entry));
	}

	namespace
	{
		void DrawCPUEntries(std::span<const CPUProfileEntry> entries, float indent)
		{
			for (const CPUProfileEntry& entry : entries)
			{
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				if (indent > 0.0f)
				{
					ImGui::Indent(indent);
				}
				ImGui::TextUnformatted(entry.Name.c_str());
				if (indent > 0.0f)
				{
					ImGui::Unindent(indent);
				}
				ImGui::TableNextColumn();
				ImGui::Text("%.3f ms", entry.Milliseconds);

				if (!entry.Children.empty())
				{
					DrawCPUEntries(entry.Children, indent + 12.0f);
				}
			}
		}
	}

	void Profiler::LogSlowFrame(CommandBuffer* mainCommandBuffer, const SceneRenderer* sceneRenderer, float frameIntervalMs)
	{
		if (!s_Enabled || frameIntervalMs < 250.0f || s_DisplayEntries.empty())
		{
			return;
		}

		using Clock = std::chrono::steady_clock;
		static auto lastLogTime = Clock::time_point::min();
		const auto now = Clock::now();
		if (lastLogTime != Clock::time_point::min() && now - lastLogTime < std::chrono::seconds(2))
		{
			return;
		}
		lastLogTime = now;

		std::ostringstream report;
		report << std::fixed << std::setprecision(3)
			<< "Slow frame: " << frameIntervalMs << " ms (wall)"
			<< " | CPU total (scopes): " << GetCPUTotalMilliseconds() << " ms";
		if (mainCommandBuffer)
		{
			report << " | GPU total (scene, delayed): " << mainCommandBuffer->GetExecutionGPUTime(0) << " ms";
		}

		report << "\nCPU timings (inclusive, including waits):";
		const auto appendCPUEntries = [&](const auto& self, std::span<const CPUProfileEntry> entries, size_t depth) -> void
		{
			for (const CPUProfileEntry& entry : entries)
			{
				report << '\n' << std::string(depth * 2, ' ') << entry.Name << ": " << entry.Milliseconds << " ms";
				self(self, entry.Children, depth + 1);
			}
		};
		appendCPUEntries(appendCPUEntries, s_DisplayEntries, 1);

		if (sceneRenderer)
		{
			const InstanceCullWorkload workload = sceneRenderer->GetMainViewCullWorkload();
			if (workload.HasReadback)
			{
				report << "\nMain view instance cull (delayed, before meshlet/HZB; 32-bit GPU counters):"
					<< "\n  Frustum instances: " << workload.VisibleInstances << " / " << workload.RegisteredInstances
					<< "\n  Frustum triangles: " << workload.VisibleTriangles;
			}
			report << "\nGPU pass timings (delayed):";
			for (const RGPassTiming& timing : sceneRenderer->GetLastFramePassTimings())
			{
				report << "\n  " << timing.Name << ": " << timing.GPUTimeMs << " ms";
			}
		}
		NV_CORE_WARN("{}", report.str());
		Log::GetCoreLogger()->flush();
	}

	void Profiler::OnImGuiRender(CommandBuffer* mainCommandBuffer, const SceneRenderer* sceneRenderer, float frameIntervalMs)
	{
		ImGui::Begin("Profiler");

		ImGui::Checkbox("Enable Profiling", &s_Enabled);

		if (!s_Enabled)
		{
			ImGui::TextDisabled("Off -- no CPU scopes are recorded and RenderGraph's GPU timestamps are skipped entirely.");
			ImGui::End();
			return;
		}

		ImGui::Spacing();
		ImGui::Text("Frame interval (wall): %.3f ms", frameIntervalMs);
		ImGui::Text("CPU total (scopes): %.3f ms", GetCPUTotalMilliseconds());
		if (mainCommandBuffer)
		{
			ImGui::Text("GPU total (scene): %.3f ms", mainCommandBuffer->GetExecutionGPUTime(0));
		}

		if (ImGui::CollapsingHeader("CPU Timings", ImGuiTreeNodeFlags_DefaultOpen))
		{
			ImGui::TextDisabled("Inclusive CPU wall time, including Vulkan waits.");
			if (ImGui::BeginTable("ProfilerCPUEntries", 2, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg))
			{
				ImGui::TableSetupColumn("CPU Scope");
				ImGui::TableSetupColumn("Time");
				ImGui::TableHeadersRow();
				DrawCPUEntries(s_DisplayEntries, 0.0f);
				ImGui::EndTable();
			}
		}

		if (ImGui::CollapsingHeader("GPU Pass Times", ImGuiTreeNodeFlags_DefaultOpen))
		{
			ImGui::TextDisabled("Delayed GPU timestamp results; not CPU scope times.");
			const auto timings = sceneRenderer ? sceneRenderer->GetLastFramePassTimings() : std::span<const RGPassTiming>{};
			if (timings.empty())
			{
				ImGui::TextDisabled("No pass timing data");
			}
			else if (ImGui::BeginTable("ProfilerGPUEntries", 2, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg))
			{
				ImGui::TableSetupColumn("GPU Pass");
				ImGui::TableSetupColumn("Time");
				ImGui::TableHeadersRow();
				for (const RGPassTiming& timing : timings)
				{
					ImGui::TableNextRow();
					ImGui::TableNextColumn();
					ImGui::TextUnformatted(timing.Name.data(), timing.Name.data() + timing.Name.size());
					ImGui::TableNextColumn();
					ImGui::Text("%.3f ms", timing.GPUTimeMs);
				}
				ImGui::EndTable();
			}
		}

		ImGui::End();
	}

	ProfileScope::ProfileScope(const char* name)
		: m_Name(name), m_Active(Profiler::IsEnabled())
	{
		if (m_Active)
		{
			Profiler::PushScope();
		}
	}

	ProfileScope::~ProfileScope()
	{
		if (!m_Active)
		{
			return;
		}

		Profiler::PopScope(m_Name, m_Timer.ElapsedMilliseconds());
	}
}
