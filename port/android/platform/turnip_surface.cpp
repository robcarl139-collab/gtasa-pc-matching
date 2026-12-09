#include <volk.h>
#include <android/native_window.h>
bool PortTurnipCreateSurface(void *instance, void *surface, void *nativeWindow)
{
    if (!vkCreateAndroidSurfaceKHR || !nativeWindow) return false;
    VkAndroidSurfaceCreateInfoKHR info = {VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
    info.window = static_cast<ANativeWindow *>(nativeWindow);
    return vkCreateAndroidSurfaceKHR(static_cast<VkInstance>(instance), &info, NULL,
        static_cast<VkSurfaceKHR *>(surface)) == VK_SUCCESS;
}
