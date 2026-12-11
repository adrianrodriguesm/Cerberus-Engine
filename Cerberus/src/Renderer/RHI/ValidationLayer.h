#pragma once
namespace cerberus
{
    class ValidationLayer
    {
    public:
        // List of validation layers to use
        static std::vector<const char*> s_ValidationLayers;
#ifdef _DEBUG
        static const bool s_EnableValidationLayers = true;
        static const bool s_FullInfo = false;
#else
        // Disable validation in Release to avoid CPU overhead in performance measurements.
        static const bool s_EnableValidationLayers = false;
#endif

    public:
        ValidationLayer() = default;
        ~ValidationLayer() = default;

        void Init();
        void Shutdown();

        // Check if all of the requested layers are available
        static bool CheckValidationLayerSupport();

        static VkResult CreateDebugUtilsMessengerEXT(VkInstance instance, const VkDebugUtilsMessengerCreateInfoEXT* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkDebugUtilsMessengerEXT* pDebugMessenger);
        
        static void DestroyDebugUtilsMessengerEXT(VkInstance instance, VkDebugUtilsMessengerEXT debugMessenger, const VkAllocationCallbacks* pAllocator);

        // Tags a Vulkan object with a human-readable name so validation-layer messages identify it directly.
        // No-op if VK_EXT_debug_utils is unavailable or name is empty.
        static void SetObjectDebugName(VkDevice device, VkObjectType objectType, uint64_t objectHandle, const std::string& name);
    private:
        VkDebugUtilsMessengerEXT m_Callback;
    };
}