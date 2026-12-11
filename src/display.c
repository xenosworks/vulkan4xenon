#include <stdbool.h>

#include <vulkan/vulkan.h>

#include "host.h"
#include "objects.h"
#include "xsdk/display.h"
#include "xsdk/kernel.h"

// One display with one plane and xsdk_present's modes: 1280x720, which the console scales to its output, and where the
// output is 1920x1080, progressive and widescreen and not letterboxed, 1920x1080 shown 1:1 (XSDK_DISPLAY_1080P), listed
// second. On an output xsdk doesn't scale to (480i, 576i), the first mode is the kernel's front buffer's size instead,
// as xsdk_present gives it there.

static const char display_object;
static const char mode_object;
static const char mode_1080p_object;

static VkDisplayKHR display_handle(void)
{
	return v4x_handle(&display_object);
}

static VkDisplayModeKHR mode_handle(void)
{
	return v4x_handle(&mode_object);
}

static VkDisplayModeKHR mode_1080p_handle(void)
{
	return v4x_handle(&mode_1080p_object);
}

// The first mode's size: what xsdk_present_open gives for its 720p mode now; 1280x720 where there is no display.
static VkExtent2D display_extent(void)
{
	uint32_t width = 0;
	uint32_t height = 0;
	xsdk_display_planned_size(XSDK_DISPLAY_720P, &width, &height);
	if (!width || !height)
		return (VkExtent2D){ V4X_DISPLAY_WIDTH, V4X_DISPLAY_HEIGHT };
	return (VkExtent2D){ width, height };
}
static const VkExtent2D display_1080p_extent = { V4X_DISPLAY_1080P_WIDTH, V4X_DISPLAY_1080P_HEIGHT };

// Whether xsdk_present's 1080p mode gives 1920x1080 on the output, as xsdk plans it: a progressive 1920x1080 output,
// not letterboxed, by the screen's shape or by the title (xsdk:src/display.c, size_on).
static bool has_1080p(void)
{
	uint32_t width = 0;
	uint32_t height = 0;
	xsdk_display_planned_size(XSDK_DISPLAY_1080P, &width, &height);
	return width == V4X_DISPLAY_1080P_WIDTH && height == V4X_DISPLAY_1080P_HEIGHT;
}

// A mode's size; false for a handle that isn't one of the modes listed now.
static bool mode_extent(VkDisplayModeKHR mode, VkExtent2D *extent)
{
	if (mode == mode_handle()) {
		*extent = display_extent();
		return true;
	}
	if (mode == mode_1080p_handle() && has_1080p()) {
		*extent = display_1080p_extent;
		return true;
	}
	return false;
}

VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceDisplayPropertiesKHR(
	VkPhysicalDevice physicalDevice, uint32_t *pPropertyCount, VkDisplayPropertiesKHR *pProperties)
{
	(void)physicalDevice;
	const VkDisplayPropertiesKHR display = {
		.display = display_handle(),
		.displayName = "Xbox 360 video output",
		.physicalResolution = has_1080p() ? display_1080p_extent : display_extent(),
		.supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
	};
	return v4x_host_enumerate(pPropertyCount, pProperties, &display, 1, sizeof display);
}

VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceDisplayPlanePropertiesKHR(
	VkPhysicalDevice physicalDevice, uint32_t *pPropertyCount, VkDisplayPlanePropertiesKHR *pProperties)
{
	(void)physicalDevice;
	const VkDisplayPlanePropertiesKHR plane = { .currentDisplay = display_handle() };
	return v4x_host_enumerate(pPropertyCount, pProperties, &plane, 1, sizeof plane);
}

VKAPI_ATTR VkResult VKAPI_CALL vkGetDisplayPlaneSupportedDisplaysKHR(
	VkPhysicalDevice physicalDevice, uint32_t planeIndex, uint32_t *pDisplayCount, VkDisplayKHR *pDisplays)
{
	(void)physicalDevice;
	const VkDisplayKHR display = display_handle();
	return v4x_host_enumerate(pDisplayCount, pDisplays, &display, planeIndex == 0, sizeof display);
}

VKAPI_ATTR VkResult VKAPI_CALL vkGetDisplayModePropertiesKHR(VkPhysicalDevice physicalDevice, VkDisplayKHR display,
	uint32_t *pPropertyCount, VkDisplayModePropertiesKHR *pProperties)
{
	(void)physicalDevice;
	(void)display;
	VIDEO_MODE video;
	VdQueryVideoMode(&video);
	const uint32_t refresh = (uint32_t)(video.refresh_rate * 1000.0f);
	const VkDisplayModePropertiesKHR modes[] = {
		{ .displayMode = mode_handle(), .parameters = { .visibleRegion = display_extent(), .refreshRate = refresh } },
		{ .displayMode = mode_1080p_handle(),
			.parameters = { .visibleRegion = display_1080p_extent, .refreshRate = refresh } },
	};
	return v4x_host_enumerate(pPropertyCount, pProperties, modes, has_1080p() ? 2 : 1, sizeof modes[0]);
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateDisplayModeKHR(VkPhysicalDevice physicalDevice, VkDisplayKHR display,
	const VkDisplayModeCreateInfoKHR *pCreateInfo, const VkAllocationCallbacks *pAllocator, VkDisplayModeKHR *pMode)
{
	(void)physicalDevice;
	(void)display;
	(void)pCreateInfo;
	(void)pAllocator;
	(void)pMode;
	return VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR VkResult VKAPI_CALL vkGetDisplayPlaneCapabilitiesKHR(VkPhysicalDevice physicalDevice, VkDisplayModeKHR mode,
	uint32_t planeIndex, VkDisplayPlaneCapabilitiesKHR *pCapabilities)
{
	(void)physicalDevice;
	(void)planeIndex;
	VkExtent2D extent = display_extent();
	(void)mode_extent(mode, &extent);
	*pCapabilities = (VkDisplayPlaneCapabilitiesKHR){
		.supportedAlpha = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR,
		.minSrcExtent = extent,
		.maxSrcExtent = extent,
		.maxDstPosition = { 0, 0 },
		.minDstExtent = extent,
		.maxDstExtent = extent,
	};
	return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateDisplayPlaneSurfaceKHR(VkInstance instance,
	const VkDisplaySurfaceCreateInfoKHR *pCreateInfo, const VkAllocationCallbacks *pAllocator, VkSurfaceKHR *pSurface)
{
	VkExtent2D extent;
	if (!mode_extent(pCreateInfo->displayMode, &extent) || pCreateInfo->planeIndex != 0)
		return VK_ERROR_INITIALIZATION_FAILED;
	if (pCreateInfo->transform != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR ||
		pCreateInfo->alphaMode != VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR ||
		pCreateInfo->imageExtent.width != extent.width || pCreateInfo->imageExtent.height != extent.height)
		return v4x_host_unsupported("display surfaces other than full-screen, opaque and untransformed");
	const VkAllocationCallbacks *const allocator =
		pAllocator ? pAllocator : (instance->has_allocator ? &instance->allocator : NULL);
	Surface *const surface = v4x_host_alloc(allocator, sizeof *surface, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
	if (!surface)
		return VK_ERROR_OUT_OF_HOST_MEMORY;
	*surface = (Surface){ .width = extent.width, .height = extent.height };
	*pSurface = v4x_handle(surface);
	return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkDestroySurfaceKHR(
	VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks *pAllocator)
{
	const VkAllocationCallbacks *const allocator =
		pAllocator ? pAllocator : (instance->has_allocator ? &instance->allocator : NULL);
	v4x_host_free(allocator, v4x_object(surface));
}

VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfaceSupportKHR(
	VkPhysicalDevice physicalDevice, uint32_t queueFamilyIndex, VkSurfaceKHR surface, VkBool32 *pSupported)
{
	(void)physicalDevice;
	(void)surface;
	*pSupported = queueFamilyIndex == 0;
	return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
	VkPhysicalDevice physicalDevice, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR *pSurfaceCapabilities)
{
	(void)physicalDevice;
	const Surface *const object = v4x_object(surface);
	const VkExtent2D extent = { object->width, object->height };
	*pSurfaceCapabilities = (VkSurfaceCapabilitiesKHR){
		.minImageCount = V4X_MIN_SWAPCHAIN_IMAGES,
		.maxImageCount = V4X_MAX_SWAPCHAIN_IMAGES,
		.currentExtent = extent,
		.minImageExtent = extent,
		.maxImageExtent = extent,
		.maxImageArrayLayers = 1,
		.supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
		.currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
		.supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
		.supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
	};
	return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice physicalDevice,
	VkSurfaceKHR surface, uint32_t *pSurfaceFormatCount, VkSurfaceFormatKHR *pSurfaceFormats)
{
	(void)physicalDevice;
	(void)surface;
	// Resolves store B, G, R, A in byte order, as the display reads them (xsdk:docs/HARDWARE.md).
	const VkSurfaceFormatKHR format = { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
	return v4x_host_enumerate(pSurfaceFormatCount, pSurfaceFormats, &format, 1, sizeof format);
}

VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfacePresentModesKHR(
	VkPhysicalDevice physicalDevice, VkSurfaceKHR surface, uint32_t *pPresentModeCount, VkPresentModeKHR *pPresentModes)
{
	(void)physicalDevice;
	(void)surface;
	const VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
	return v4x_host_enumerate(pPresentModeCount, pPresentModes, &mode, 1, sizeof mode);
}
