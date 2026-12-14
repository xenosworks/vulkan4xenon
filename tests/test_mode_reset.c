#include <stdbool.h>
#include <stdint.h>

#include "harness.h"
#include "tests.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"
#include "xsdk/present.h"
#include "xsdk/thread.h"

// The output's mode changed under a swapchain with xsdk_present_reset, as a title's display settings do: to 720p from
// between an acquire and its present, then back to the settings' mode. The swapchain stays: its images are still
// xsdk_present's front buffers at the same addresses, and acquires and presents run on across both changes
// (xsdk:docs/HARDWARE.md, "Changing the mode while a title runs"). An output the kernel won't set to 720p (composite)
// keeps its mode, and the reset says so: the swapchain is still checked across it.

enum {
	IMAGES = 3,
	FRAMES_PER_STEP = 60,
	// Frames shown of each step's 60, past the black moment of the change.
	MIN_STEP_FLIPS = 40,
	LAST_FLIP_TIMEOUT_MS = 1000,
	// Within a 1 s wait.
	ACQUIRE_TIMEOUT_NS = 1000000000,
};

typedef struct {
	const char *name;
	uint32_t width;
	uint32_t height;
	float refresh;
	bool interlaced;
} Step;

// 0 by 0: the settings' mode.
static const Step steps[] = {
	{ "720p", 1280, 720, 59.94f, false },
	{ "the settings' mode", 0, 0, 0.0f, false },
};

static bool present_image(const Harness *harness, uint32_t index)
{
	const VkPresentInfoKHR present = {
		.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
		.swapchainCount = 1,
		.pSwapchains = &harness->swapchain,
		.pImageIndices = &index,
	};
	return harness_ok("vkQueuePresentKHR", vkQueuePresentKHR(harness->queue, &present));
}

static bool same_images(const Harness *harness, const uint32_t *addresses)
{
	uint32_t count = IMAGES;
	VkImage images[IMAGES];
	if (!harness_ok(
			"vkGetSwapchainImagesKHR", vkGetSwapchainImagesKHR(harness->device, harness->swapchain, &count, images)) ||
		count != harness->image_count)
		return false;
	bool same = true;
	for (uint32_t i = 0; i < count; i++)
		same = same && images[i] == harness->images[i] && harness_image_address(i) == addresses[i];
	return same;
}

void test_mode_reset(void)
{
	Harness harness = { .instance = VK_NULL_HANDLE };
	const bool made =
		harness_create_device(&harness) == VK_SUCCESS && harness_create_swapchain(&harness, IMAGES) == VK_SUCCESS;
	check("mode reset: a swapchain of three images", made && harness.image_count == IMAGES);
	if (!made) {
		harness_destroy(&harness);
		return;
	}
	uint32_t addresses[IMAGES];
	for (uint32_t i = 0; i < IMAGES; i++)
		addresses[i] = harness_image_address(i);
	bool ran = true;
	bool reset_ok = true;
	bool kept = true;
	bool flipped = true;
	uint32_t step_start_flips = 0;
	for (uint32_t step = 0; step <= sizeof steps / sizeof steps[0] && ran; step++) {
		for (uint32_t frame = 0; frame < FRAMES_PER_STEP && ran; frame++) {
			uint32_t index = 0;
			ran = harness_ok("vkAcquireNextImageKHR",
				vkAcquireNextImageKHR(
					harness.device, harness.swapchain, ACQUIRE_TIMEOUT_NS, VK_NULL_HANDLE, VK_NULL_HANDLE, &index));
			if (!ran)
				break;
			// The change between this step's last acquire and its present.
			if (frame == FRAMES_PER_STEP - 1 && step < sizeof steps / sizeof steps[0]) {
				XsdkPresentStats stats;
				xsdk_present_stats(&stats);
				flipped = flipped && stats.flips - step_start_flips >= MIN_STEP_FLIPS;
				uint32_t width = 0;
				uint32_t height = 0;
				const NTSTATUS status = xsdk_present_reset(steps[step].width, steps[step].height, steps[step].refresh,
					steps[step].interlaced, &width, &height);
				xsdk_log_write("mode reset: to %s after %u flips: 0x%08X, %ux%u", steps[step].name,
					(unsigned)(stats.flips - step_start_flips), (unsigned)status, (unsigned)width, (unsigned)height);
				const bool taken = NT_SUCCESS(status) || status == STATUS_NOT_SUPPORTED;
				reset_ok = reset_ok && taken && width == HARNESS_WIDTH && height == HARNESS_HEIGHT;
				kept = kept && same_images(&harness, addresses);
				xsdk_present_stats(&stats);
				step_start_flips = stats.flips;
			}
			ran = present_image(&harness, index);
		}
	}
	XsdkPresentStats stats = { .flips = 0 };
	const uint32_t frames = FRAMES_PER_STEP * (sizeof steps / sizeof steps[0] + 1);
	for (uint32_t waited_ms = 0; ran && stats.flips < frames && waited_ms < LAST_FLIP_TIMEOUT_MS; waited_ms++) {
		(void)xsdk_thread_sleep(1);
		xsdk_present_stats(&stats);
	}
	xsdk_log_write("mode reset: %u flips of %u frames, %u missed", (unsigned)stats.flips, (unsigned)frames,
		(unsigned)stats.missed);
	check("mode reset: each change succeeded at the swapchain's size", reset_ok);
	check("mode reset: the swapchain's images stayed xsdk_present's buffers at the same addresses", kept);
	check("mode reset: acquires and presents ran on across the changes, every frame shown",
		ran && flipped && stats.flips == frames && stats.flips - step_start_flips >= MIN_STEP_FLIPS);
	harness_destroy(&harness);
}
