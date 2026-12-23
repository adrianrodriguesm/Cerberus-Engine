#include "pch.h"
#include "ImGui/ImGuiRenderer.h"
#include <algorithm>

#include "backends/imgui_impl_vulkan_textures.cpp"
#include "backends/imgui_impl_glfw.cpp"

namespace cerberus
{
	namespace
	{
		// Keep access to the backend's private viewport data in its implementation translation unit.
		constexpr uint32_t NoPendingPresent = UINT32_MAX;

		bool CheckViewportResult(ImGuiViewport* viewport, VkResult result)
		{
			if (result == VK_SUCCESS)
			{
				return true;
			}

			if (result != VK_ERROR_OUT_OF_DATE_KHR && result != VK_SUBOPTIMAL_KHR)
			{
				VulkanCheckResult(result);
			}
			if (result == VK_ERROR_DEVICE_LOST || result == VK_ERROR_SURFACE_LOST_KHR)
			{
				viewport->PlatformRequestClose = true;
				return false;
			}

			// A failed submission can leave a reset fence with no work to signal it.
			ImGui_ImplVulkan_SetWindowSize(viewport, viewport->Size);
			return false;
		}

		void RenderPlatformWindow(ImGuiViewport* viewport, void*)
		{
			const auto& backend = ImGui_ImplVulkan_GetBackendData()->VulkanInitInfo;
			auto& data = *static_cast<ImGui_ImplVulkan_ViewportData*>(viewport->RendererUserData);
			auto& window = data.Window;
			window.FrameIndex = NoPendingPresent;
			const ImDrawData* drawData = viewport->DrawData;
			if (window.ImageCount == 0 || !drawData || viewport->Size.x <= 0.0f || viewport->Size.y <= 0.0f ||
				drawData->DisplaySize.x * drawData->FramebufferScale.x < 1.0f ||
				drawData->DisplaySize.y * drawData->FramebufferScale.y < 1.0f)
			{
				return;
			}

			// The backend sizes its draw buffers from the main window. A secondary swapchain can have a different size.
			const uint32_t slotCount = std::min(window.ImageCount, backend.ImageCount);
			const uint32_t slot = window.SemaphoreIndex % slotCount;
			auto& frame = window.Frames[slot];
			const VkSemaphore acquired = window.FrameSemaphores[slot].ImageAcquiredSemaphore;
			// The frame fence protects both the command pool and the previous wait on the acquire semaphore.
			if (!CheckViewportResult(viewport, vkWaitForFences(backend.Device, 1, &frame.Fence, VK_TRUE, UINT64_MAX)))
			{
				return;
			}

			uint32_t imageIndex = 0;
			const VkResult acquireResult = vkAcquireNextImageKHR(backend.Device, window.Swapchain, UINT64_MAX,
				acquired, VK_NULL_HANDLE, &imageIndex);
			// A suboptimal acquisition still signals the semaphore and hands us an image to present.
			if (acquireResult != VK_SUBOPTIMAL_KHR && !CheckViewportResult(viewport, acquireResult))
			{
				return;
			}

			VkCommandBufferBeginInfo beginInfo{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
			beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
			if (!CheckViewportResult(viewport, vkResetCommandPool(backend.Device, frame.CommandPool, 0)) ||
				!CheckViewportResult(viewport, vkBeginCommandBuffer(frame.CommandBuffer, &beginInfo)))
			{
				return;
			}

			VkClearValue clear{};
			clear.color.float32[3] = 1.0f;
			VkRenderPassBeginInfo pass{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
			pass.renderPass = window.RenderPass;
			pass.framebuffer = window.Frames[imageIndex].Framebuffer;
			pass.renderArea.extent = { static_cast<uint32_t>(window.Width), static_cast<uint32_t>(window.Height) };
			pass.clearValueCount = window.ClearEnable ? 1u : 0u;
			pass.pClearValues = &clear;
			vkCmdBeginRenderPass(frame.CommandBuffer, &pass, VK_SUBPASS_CONTENTS_INLINE);
			// RenderDrawData advances this cursor before selecting its vertex and index buffers.
			data.RenderBuffers.Index = slot;
			ImGui_ImplVulkan_RenderDrawData(viewport->DrawData, frame.CommandBuffer, window.Pipeline);
			vkCmdEndRenderPass(frame.CommandBuffer);

			// Reacquiring this image guarantees its previous presentation wait has consumed this semaphore.
			const VkSemaphore renderComplete = window.FrameSemaphores[imageIndex].RenderCompleteSemaphore;
			const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
			VkSubmitInfo submit{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
			submit.waitSemaphoreCount = 1;
			submit.pWaitSemaphores = &acquired;
			submit.pWaitDstStageMask = &waitStage;
			submit.commandBufferCount = 1;
			submit.pCommandBuffers = &frame.CommandBuffer;
			submit.signalSemaphoreCount = 1;
			submit.pSignalSemaphores = &renderComplete;
			if (!CheckViewportResult(viewport, vkEndCommandBuffer(frame.CommandBuffer)) ||
				!CheckViewportResult(viewport, vkResetFences(backend.Device, 1, &frame.Fence)) ||
				!CheckViewportResult(viewport, vkQueueSubmit(backend.Queue, 1, &submit, frame.Fence)))
			{
				return;
			}

			window.FrameIndex = imageIndex;
			window.SemaphoreIndex = (slot + 1) % slotCount;
		}

		void PresentPlatformWindow(ImGuiViewport* viewport, void*)
		{
			auto& window = static_cast<ImGui_ImplVulkan_ViewportData*>(viewport->RendererUserData)->Window;
			if (window.FrameIndex == NoPendingPresent)
			{
				return;
			}

			const uint32_t imageIndex = window.FrameIndex;
			window.FrameIndex = NoPendingPresent;
			VkPresentInfoKHR present{ VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
			present.waitSemaphoreCount = 1;
			present.pWaitSemaphores = &window.FrameSemaphores[imageIndex].RenderCompleteSemaphore;
			present.swapchainCount = 1;
			present.pSwapchains = &window.Swapchain;
			present.pImageIndices = &imageIndex;
			const VkQueue queue = ImGui_ImplVulkan_GetBackendData()->VulkanInitInfo.Queue;
			CheckViewportResult(viewport, vkQueuePresentKHR(queue, &present));
		}
	}

	void ImGuiRenderer::InstallPlatformWindowCallbacks()
	{
		ImGuiPlatformIO& platform = ImGui::GetPlatformIO();
		platform.Renderer_RenderWindow = RenderPlatformWindow;
		platform.Renderer_SwapBuffers = PresentPlatformWindow;
	}
}
