#pragma once
#include "Events/Event.h"

#include "Renderer/Core/RendererContext.h"
#include "Renderer/RHI/Swapchain.h"

namespace cerberus 
{
	struct WindowSpecification
	{
		std::string Title = "cerberus";
		uint32_t Width = 1600;
		uint32_t Height = 900;
		bool Fullscreen = false;
	};

	class Window
	{
	public:
		using EventCallbackFn = std::function<void(Event&)>;
		Window(const WindowSpecification& spec);
		~Window();

		void Init();
		void Shutdown();

		void ProcessEvents();
		void Maximize();
		bool SetFullscreen(bool fullscreen);
		bool IsFullscreen() const;
		void SetEventCallback(const EventCallbackFn& callback) { m_Data.EventCallback = callback; }

		void SetCursor(bool enable);

		inline uint32_t GetWidth() const { return m_Data.Width; }
		inline uint32_t GetHeight() const { return m_Data.Height; }
		std::pair<uint32_t, uint32_t> GetSize() const  { return { m_Data.Width, m_Data.Height }; }

		Ref<Swapchain> GetSwapchain() const { return m_Swapchain; }
		static Ref<Swapchain> GetCurrentSwapchain();
		inline GLFWwindow* GetNativeWindow() { return m_Window; }
		Ref<RendererContext> GetRendererContext() { return m_RendererContext; }
	private:
		GLFWwindow* m_Window;
		int m_WindowedX = 0, m_WindowedY = 0;
		int m_WindowedWidth = 1600, m_WindowedHeight = 900;
		bool m_WasMaximized = false;
		bool m_HasWindowedPlacement = false;
		WindowSpecification m_Specification;
		Ref<Swapchain> m_Swapchain;
		Ref<RendererContext> m_RendererContext;

		struct WindowData
		{
			std::string Title;
			uint32_t Width, Height;
			EventCallbackFn EventCallback;
		} m_Data;
	};
}


