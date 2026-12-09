#include <stdlib.h>
#include <string.h>

#include <vulkan/vulkan.h>

#include "format.h"
#include "host.h"
#include "image.h"
#include "objects.h"
#include "xsdk/gpu.h"
#include "xsdk/log.h"

// Commands go into a list that grows as a command buffer records; vkQueueSubmit replays them (queue.c).

enum {
	// A texture fetch constant holds its address in 4 KB units (xsdk:src/texture.c, FETCH_ADDRESS_ALIGNMENT).
	FETCH_ALIGNMENT = 4096,
};

VKAPI_ATTR VkResult VKAPI_CALL vkCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo *pCreateInfo,
	const VkAllocationCallbacks *pAllocator, VkCommandPool *pCommandPool)
{
	if (pCreateInfo->queueFamilyIndex != 0)
		return VK_ERROR_INITIALIZATION_FAILED;
	CommandPool *const pool =
		v4x_host_alloc(v4x_host_device_allocator(device, pAllocator), sizeof *pool, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
	if (!pool)
		return VK_ERROR_OUT_OF_HOST_MEMORY;
	*pCommandPool = v4x_handle(pool);
	return VK_SUCCESS;
}

static void free_buffer(struct VkCommandBuffer_T *buffer)
{
	const VkAllocationCallbacks *const allocator = v4x_host_device_allocator(buffer->device, NULL);
	v4x_host_free(allocator, buffer->data);
	v4x_host_free(allocator, buffer->commands);
	v4x_host_free(allocator, buffer);
}

VKAPI_ATTR void VKAPI_CALL vkDestroyCommandPool(
	VkDevice device, VkCommandPool commandPool, const VkAllocationCallbacks *pAllocator)
{
	CommandPool *const pool = v4x_object(commandPool);
	if (!pool)
		return;
	while (pool->buffers) {
		struct VkCommandBuffer_T *const next = pool->buffers->next;
		free_buffer(pool->buffers);
		pool->buffers = next;
	}
	v4x_host_free(v4x_host_device_allocator(device, pAllocator), pool);
}

static void reset_buffer(struct VkCommandBuffer_T *buffer)
{
	buffer->state = COMMAND_BUFFER_INITIAL;
	buffer->result = VK_SUCCESS;
	buffer->count = 0;
	buffer->data_bytes = 0;
	buffer->render_pass = NULL;
	buffer->framebuffer = NULL;
	buffer->subpass = 0;
	buffer->pipeline = NULL;
}

VKAPI_ATTR VkResult VKAPI_CALL vkResetCommandPool(
	VkDevice device, VkCommandPool commandPool, VkCommandPoolResetFlags flags)
{
	(void)device;
	(void)flags;
	const CommandPool *const pool = v4x_object(commandPool);
	for (struct VkCommandBuffer_T *buffer = pool->buffers; buffer; buffer = buffer->next)
		reset_buffer(buffer);
	return VK_SUCCESS;
}

static struct VkCommandBuffer_T *allocate_buffer(VkDevice device, CommandPool *pool)
{
	const VkAllocationCallbacks *const allocator = v4x_host_device_allocator(device, NULL);
	struct VkCommandBuffer_T *const buffer =
		v4x_host_alloc(allocator, sizeof *buffer, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
	if (!buffer)
		return NULL;
	buffer->commands =
		v4x_host_alloc(allocator, V4X_FIRST_COMMANDS * sizeof(Command), VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
	buffer->data = v4x_host_alloc(allocator, V4X_FIRST_COMMAND_DATA_BYTES, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
	if (!buffer->commands || !buffer->data) {
		v4x_host_free(allocator, buffer->data);
		v4x_host_free(allocator, buffer->commands);
		v4x_host_free(allocator, buffer);
		return NULL;
	}
	buffer->capacity = V4X_FIRST_COMMANDS;
	buffer->data_capacity_bytes = V4X_FIRST_COMMAND_DATA_BYTES;
	buffer->device = device;
	buffer->pool = pool;
	buffer->next = pool->buffers;
	pool->buffers = buffer;
	return buffer;
}

static void unlink_buffer(struct VkCommandBuffer_T *buffer)
{
	struct VkCommandBuffer_T **link = &buffer->pool->buffers;
	while (*link != buffer)
		link = &(*link)->next;
	*link = buffer->next;
}

VKAPI_ATTR void VKAPI_CALL vkFreeCommandBuffers(
	VkDevice device, VkCommandPool commandPool, uint32_t commandBufferCount, const VkCommandBuffer *pCommandBuffers)
{
	(void)device;
	(void)commandPool;
	for (uint32_t i = 0; i < commandBufferCount; i++) {
		if (!pCommandBuffers[i])
			continue;
		unlink_buffer(pCommandBuffers[i]);
		free_buffer(pCommandBuffers[i]);
	}
}

VKAPI_ATTR VkResult VKAPI_CALL vkAllocateCommandBuffers(
	VkDevice device, const VkCommandBufferAllocateInfo *pAllocateInfo, VkCommandBuffer *pCommandBuffers)
{
	CommandPool *const pool = v4x_object(pAllocateInfo->commandPool);
	for (uint32_t i = 0; i < pAllocateInfo->commandBufferCount; i++) {
		pCommandBuffers[i] = allocate_buffer(device, pool);
		if (!pCommandBuffers[i]) {
			vkFreeCommandBuffers(device, pAllocateInfo->commandPool, i, pCommandBuffers);
			for (uint32_t j = 0; j < pAllocateInfo->commandBufferCount; j++)
				pCommandBuffers[j] = VK_NULL_HANDLE;
			return VK_ERROR_OUT_OF_HOST_MEMORY;
		}
		pCommandBuffers[i]->secondary = pAllocateInfo->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY;
	}
	return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkBeginCommandBuffer(
	VkCommandBuffer commandBuffer, const VkCommandBufferBeginInfo *pBeginInfo)
{
	reset_buffer(commandBuffer);
	commandBuffer->state = COMMAND_BUFFER_RECORDING;
	commandBuffer->continues_pass =
		commandBuffer->secondary && pBeginInfo->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
	return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkEndCommandBuffer(VkCommandBuffer commandBuffer)
{
	commandBuffer->state = COMMAND_BUFFER_EXECUTABLE;
	return commandBuffer->result;
}

VKAPI_ATTR VkResult VKAPI_CALL vkResetCommandBuffer(VkCommandBuffer commandBuffer, VkCommandBufferResetFlags flags)
{
	(void)flags;
	reset_buffer(commandBuffer);
	return VK_SUCCESS;
}

// Doubles the commands' room, or saves the error for vkEndCommandBuffer when there's no memory for it.
static __attribute__((noinline)) bool grow_commands(VkCommandBuffer buffer)
{
	const VkAllocationCallbacks *const allocator = v4x_host_device_allocator(buffer->device, NULL);
	Command *const grown = v4x_host_realloc(
		allocator, buffer->commands, 2 * buffer->capacity * sizeof(Command), VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
	if (!grown) {
		buffer->result = VK_ERROR_OUT_OF_HOST_MEMORY;
		return false;
	}
	buffer->commands = grown;
	buffer->capacity *= 2;
	return true;
}

// The same for the data, till it has room for needed_bytes.
static __attribute__((noinline)) bool grow_data(VkCommandBuffer buffer, uint32_t needed_bytes)
{
	const VkAllocationCallbacks *const allocator = v4x_host_device_allocator(buffer->device, NULL);
	while (buffer->data_capacity_bytes < needed_bytes) {
		uint8_t *const grown = v4x_host_realloc(
			allocator, buffer->data, 2 * buffer->data_capacity_bytes, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
		if (!grown) {
			buffer->result = VK_ERROR_OUT_OF_HOST_MEMORY;
			return false;
		}
		buffer->data = grown;
		buffer->data_capacity_bytes *= 2;
	}
	return true;
}

// The next free command, or NULL with the error saved for vkEndCommandBuffer. Inlined with record_aligned, so a vkCmd's
// arguments stay in registers: storing them around a call and loading them straight back stalls the console's core
// (xsdk:docs/HARDWARE.md, "The cost of a draw").
static inline Command *record(VkCommandBuffer buffer, CommandType type)
{
	if (buffer->count == buffer->capacity && !grow_commands(buffer))
		return NULL;
	Command *const command = &buffer->commands[buffer->count++];
	command->type = type;
	return command;
}

// Copies bytes into the command buffer's data, at an address a multiple of alignment_bytes, and returns where, or
// saves the error. The data's words are 4-byte aligned, so the padding is at most alignment_bytes - 4.
static inline bool record_aligned(
	VkCommandBuffer buffer, const void *bytes, uint32_t size_bytes, uint32_t alignment_bytes, uint32_t *at)
{
	const uint32_t aligned = (size_bytes + 3) & ~3u;
	const uint32_t needed_bytes = buffer->data_bytes + alignment_bytes - 4 + aligned;
	if (needed_bytes > buffer->data_capacity_bytes && !grow_data(buffer, needed_bytes))
		return false;
	const uint32_t padding = -(uint32_t)(uintptr_t)(buffer->data + buffer->data_bytes) & (alignment_bytes - 1);
	const uint32_t start = buffer->data_bytes + padding;
	memcpy(buffer->data + start, bytes, size_bytes);
	buffer->data_bytes = start + aligned;
	*at = start;
	return true;
}

static bool record_data(VkCommandBuffer buffer, const void *bytes, uint32_t size_bytes, uint32_t *at)
{
	return record_aligned(buffer, bytes, size_bytes, 4, at);
}

// Each subpass begins as a render pass of its own, its clears from the values the render pass began with.
static void record_subpass(VkCommandBuffer commandBuffer)
{
	const RenderPassSubpasses *const subpasses = commandBuffer->render_pass;
	const RenderPass *const render_pass = commandBuffer->off_grid ? &subpasses->loading[commandBuffer->subpass]
																  : &subpasses->subpasses[commandBuffer->subpass];
	PassClears clears = { .depth = 1.0f };
	for (uint32_t i = 0; i < render_pass->color_count; i++) {
		if (render_pass->load_ops[i] == VK_ATTACHMENT_LOAD_OP_CLEAR)
			memcpy(clears.colors[i], commandBuffer->clears[render_pass->color_indices[i]].color.float32,
				sizeof clears.colors[i]);
	}
	if (render_pass->clears_depth || render_pass->clears_depth_alone || render_pass->clears_stencil_alone) {
		const VkClearDepthStencilValue *const value = &commandBuffer->clears[render_pass->depth_index].depthStencil;
		clears.depth = value->depth;
		clears.stencil = value->stencil;
	}
	uint32_t at = 0;
	if (!record_data(commandBuffer, &clears, sizeof clears, &at))
		return;
	Command *const command = record(commandBuffer, COMMAND_BEGIN_RENDER_PASS);
	if (!command)
		return;
	command->begin.render_pass = render_pass;
	command->begin.framebuffer = &commandBuffer->framebuffer->subpasses[commandBuffer->subpass];
	command->begin.clears_at = at;
	command->begin.area_at = commandBuffer->area_at;
}

// On the grid a resolve copies by, or reaching the framebuffer's edge, as vkGetRenderAreaGranularity says.
static bool on_grid(int32_t first, uint32_t size, uint32_t edge)
{
	const uint32_t end = (uint32_t)first + size;
	return first >= 0 && size && end <= edge && first % XSDK_RESOLVE_ALIGNMENT == 0 &&
		(end % XSDK_RESOLVE_ALIGNMENT == 0 || end == edge);
}

static bool whole_framebuffer(const FramebufferSubpasses *framebuffer, const VkRect2D *area)
{
	return !area->offset.x && !area->offset.y && area->extent.width == framebuffer->width &&
		area->extent.height == framebuffer->height;
}

// A tiled pass's bands resolve every row of the framebuffer (xsdk:include/xsdk/gpu.h, tiled passes).
static bool tiles(const RenderPassSubpasses *render_pass, const FramebufferSubpasses *framebuffer)
{
	for (uint32_t i = 0; i < render_pass->subpass_count; i++) {
		if (framebuffer->subpasses[i].tiled)
			return true;
	}
	return false;
}

// Whether the subpass being recorded is a tiled pass.
static bool in_tiled_pass(VkCommandBuffer commandBuffer)
{
	return commandBuffer->render_pass && commandBuffer->framebuffer->subpasses[commandBuffer->subpass].tiled;
}

// xsdk resolves a rectangle of target 0 alone, in 8_8_8_8 (xsdk:include/xsdk/gpu.h, xsdk_gpu_resolve_texture_rect), so
// an area smaller than the framebuffer needs each subpass to draw one colour attachment of 8 bits a channel, at one
// sample, as the console has resolved rectangles of no multisampled target.
static bool area_resolvable(
	const RenderPassSubpasses *render_pass, const FramebufferSubpasses *framebuffer, const VkRect2D *area)
{
	if (whole_framebuffer(framebuffer, area))
		return true;
	for (uint32_t i = 0; i < render_pass->subpass_count; i++) {
		const RenderPass *const subpass = &render_pass->subpasses[i];
		if (subpass->color_count != 1 || subpass->targets[0] != XSDK_TARGET_8_8_8_8 || subpass->samples != 1)
			return false;
	}
	return true;
}

// An area's sides out to the 8-pixel grid, or the framebuffer's edges.
static VkRect2D grid_around(const VkRect2D *area, const FramebufferSubpasses *framebuffer)
{
	const uint32_t align = XSDK_RESOLVE_ALIGNMENT;
	const uint32_t left = area->offset.x > 0 ? (uint32_t)area->offset.x & ~(align - 1) : 0;
	const uint32_t top = area->offset.y > 0 ? (uint32_t)area->offset.y & ~(align - 1) : 0;
	uint32_t right = ((uint32_t)area->offset.x + area->extent.width + align - 1) & ~(align - 1);
	uint32_t bottom = ((uint32_t)area->offset.y + area->extent.height + align - 1) & ~(align - 1);
	right = right < framebuffer->width ? right : framebuffer->width;
	bottom = bottom < framebuffer->height ? bottom : framebuffer->height;
	return (VkRect2D){ { (int32_t)left, (int32_t)top }, { right - left, bottom - top } };
}

// A subpass begun over the grid around an area off it clears what it clears over the area itself, after its loading
// pass, as vkCmdClearAttachments does; depth and stencil both where a clear of either leaves the other undefined.
static void clear_inner(VkCommandBuffer commandBuffer)
{
	if (!commandBuffer->off_grid)
		return;
	const RenderPass *const pass = &commandBuffer->render_pass->subpasses[commandBuffer->subpass];
	VkClearAttachment clears[V4X_MAX_COLOR_ATTACHMENTS + 1];
	uint32_t count = 0;
	for (uint32_t i = 0; i < pass->color_count; i++) {
		if (pass->load_ops[i] == VK_ATTACHMENT_LOAD_OP_CLEAR)
			clears[count++] =
				(VkClearAttachment){ VK_IMAGE_ASPECT_COLOR_BIT, i, commandBuffer->clears[pass->color_indices[i]] };
	}
	const VkImageAspectFlags aspects = pass->clears_depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT
		: pass->clears_depth_alone                        ? VK_IMAGE_ASPECT_DEPTH_BIT
		: pass->clears_stencil_alone                      ? VK_IMAGE_ASPECT_STENCIL_BIT
														  : 0;
	if (pass->has_depth && aspects)
		clears[count++] = (VkClearAttachment){ aspects, 0, commandBuffer->clears[pass->depth_index] };
	const VkClearRect rect = { commandBuffer->inner_area, 0, 1 };
	if (count)
		vkCmdClearAttachments(commandBuffer, count, clears, 1, &rect);
}

// The subpass's draws are recorded here or in secondary command buffers, which vkCmdExecuteCommands replays in place.
// An area off the 8-pixel grid, where resolves copy, begins over the grid around it, or the whole framebuffer where
// that won't resolve, loading it all, and clear_inner clears the area itself.
VKAPI_ATTR void VKAPI_CALL vkCmdBeginRenderPass(
	VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo *pRenderPassBegin, VkSubpassContents contents)
{
	(void)contents;
	const RenderPassSubpasses *const render_pass = v4x_object(pRenderPassBegin->renderPass);
	const FramebufferSubpasses *const framebuffer = v4x_object(pRenderPassBegin->framebuffer);
	VkRect2D grid = pRenderPassBegin->renderArea;
	const VkRect2D *const area = &grid;
	commandBuffer->inner_area = grid;
	commandBuffer->off_grid = !on_grid(area->offset.x, area->extent.width, framebuffer->width) ||
		!on_grid(area->offset.y, area->extent.height, framebuffer->height);
	if (commandBuffer->off_grid) {
		grid = grid_around(&commandBuffer->inner_area, framebuffer);
		if (!whole_framebuffer(framebuffer, area) &&
			(tiles(render_pass, framebuffer) || !area_resolvable(render_pass, framebuffer, area)))
			grid = (VkRect2D){ { 0, 0 }, { framebuffer->width, framebuffer->height } };
	}
	if (!whole_framebuffer(framebuffer, area) && tiles(render_pass, framebuffer)) {
		commandBuffer->result = v4x_host_unsupported("render areas smaller than the framebuffer past eDRAM");
		return;
	}
	if (!area_resolvable(render_pass, framebuffer, area)) {
		commandBuffer->result = v4x_host_unsupported(
			"render areas smaller than the framebuffer but for one 8-bit RGBA or BGRA colour attachment at one sample");
		return;
	}
	if (!record_data(commandBuffer, area, sizeof *area, &commandBuffer->area_at))
		return;
	const uint32_t clears = pRenderPassBegin->clearValueCount < V4X_MAX_ATTACHMENTS ? pRenderPassBegin->clearValueCount
																					: V4X_MAX_ATTACHMENTS;
	if (clears)
		memcpy(commandBuffer->clears, pRenderPassBegin->pClearValues, clears * sizeof(VkClearValue));
	commandBuffer->render_pass = render_pass;
	commandBuffer->framebuffer = framebuffer;
	commandBuffer->subpass = 0;
	record_subpass(commandBuffer);
	clear_inner(commandBuffer);
}

static void record_end(VkCommandBuffer commandBuffer)
{
	Command *const command = record(commandBuffer, COMMAND_END_RENDER_PASS);
	if (command)
		command->resolved_depth = NULL;
}

VKAPI_ATTR void VKAPI_CALL vkCmdNextSubpass(VkCommandBuffer commandBuffer, VkSubpassContents contents)
{
	(void)contents;
	record_end(commandBuffer);
	commandBuffer->subpass++;
	record_subpass(commandBuffer);
	clear_inner(commandBuffer);
}

VKAPI_ATTR void VKAPI_CALL vkCmdEndRenderPass(VkCommandBuffer commandBuffer)
{
	record_end(commandBuffer);
	commandBuffer->render_pass = NULL;
}

// Replayed in place, at vkQueueSubmit, as recorded by then.
VKAPI_ATTR void VKAPI_CALL vkCmdExecuteCommands(
	VkCommandBuffer commandBuffer, uint32_t commandBufferCount, const VkCommandBuffer *pCommandBuffers)
{
	for (uint32_t i = 0; i < commandBufferCount; i++) {
		Command *const command = record(commandBuffer, COMMAND_EXECUTE_COMMANDS);
		if (!command)
			return;
		command->secondary = pCommandBuffers[i];
	}
}

VKAPI_ATTR void VKAPI_CALL vkCmdBindPipeline(
	VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint, VkPipeline pipeline)
{
	(void)pipelineBindPoint;
	Command *const command = record(commandBuffer, COMMAND_BIND_PIPELINE);
	if (!command)
		return;
	command->pipeline = v4x_object(pipeline);
	commandBuffer->pipeline = command->pipeline;
}

// A draw past the 65535 vertices a draw packet carries goes in pieces, but a fan can't be split (pipeline_state.c).
static bool splittable(VkCommandBuffer buffer, uint32_t count)
{
	if (count <= V4X_MAX_DRAW_VERTICES || !buffer->pipeline || buffer->pipeline->piece_step)
		return true;
	buffer->result = v4x_host_unsupported("triangle fans of more than 65535 vertices");
	return false;
}

VKAPI_ATTR void VKAPI_CALL vkCmdBindVertexBuffers(VkCommandBuffer commandBuffer, uint32_t firstBinding,
	uint32_t bindingCount, const VkBuffer *pBuffers, const VkDeviceSize *pOffsets)
{
	for (uint32_t i = 0; i < bindingCount; i++) {
		Command *const command = record(commandBuffer, COMMAND_BIND_VERTEX_BUFFER);
		if (!command)
			return;
		const Buffer *const buffer = v4x_object(pBuffers[i]);
		command->vertex_buffer.binding = firstBinding + i;
		command->vertex_buffer.address = buffer->memory->address + buffer->offset_bytes + (uint32_t)pOffsets[i];
		command->vertex_buffer.size_bytes = (uint32_t)(buffer->size - pOffsets[i]);
	}
}

// An instanced list's instances are replayed together, others' each as a draw of its own (queue.c).
VKAPI_ATTR void VKAPI_CALL vkCmdDraw(VkCommandBuffer commandBuffer, uint32_t vertexCount, uint32_t instanceCount,
	uint32_t firstVertex, uint32_t firstInstance)
{
	if (!vertexCount || !instanceCount || !splittable(commandBuffer, vertexCount))
		return;
	Command *const command = record(commandBuffer, COMMAND_DRAW);
	if (!command)
		return;
	command->draw.vertex_count = vertexCount;
	command->draw.first_vertex = firstVertex;
	command->draw.instance_count = instanceCount;
	command->draw.first_instance = firstInstance;
}

// Each set's dynamic offsets follow its layout's dynamic bindings, in binding order.
VKAPI_ATTR void VKAPI_CALL vkCmdBindDescriptorSets(VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint,
	VkPipelineLayout layout, uint32_t firstSet, uint32_t descriptorSetCount, const VkDescriptorSet *pDescriptorSets,
	uint32_t dynamicOffsetCount, const uint32_t *pDynamicOffsets)
{
	(void)pipelineBindPoint;
	(void)layout;
	(void)dynamicOffsetCount;
	uint32_t used = 0;
	for (uint32_t i = 0; i < descriptorSetCount; i++) {
		const DescriptorSet *const set = v4x_object(pDescriptorSets[i]);
		const uint32_t count = set->layout->dynamic_count;
		uint32_t at = 0;
		if (count && !record_data(commandBuffer, pDynamicOffsets + used, count * 4, &at))
			return;
		used += count;
		Command *const command = record(commandBuffer, COMMAND_BIND_DESCRIPTOR_SET);
		if (!command)
			return;
		command->descriptor_set.index = firstSet + i;
		command->descriptor_set.set = set;
		command->descriptor_set.offsets_at = at;
	}
}

VKAPI_ATTR void VKAPI_CALL vkCmdPushConstants(VkCommandBuffer commandBuffer, VkPipelineLayout layout,
	VkShaderStageFlags stageFlags, uint32_t offset, uint32_t size, const void *pValues)
{
	(void)layout;
	(void)stageFlags;
	uint32_t at = 0;
	// On 16 bytes, as the replay has xsdk load constants from here (queue.c); data moved as it grows may lose that,
	// which costs time alone.
	if (!record_aligned(commandBuffer, pValues, size, 16, &at))
		return;
	// A push carrying on from the push just recorded, its bytes right after that one's, joins it: one command to
	// replay, and the same push constants after it.
	Command *const last = commandBuffer->count ? &commandBuffer->commands[commandBuffer->count - 1] : NULL;
	if (last && last->type == COMMAND_PUSH_CONSTANTS &&
		last->push_constants.offset_bytes + last->push_constants.size_bytes == offset &&
		last->push_constants.data_at + last->push_constants.size_bytes == at) {
		last->push_constants.size_bytes += size;
		return;
	}
	Command *const command = record(commandBuffer, COMMAND_PUSH_CONSTANTS);
	if (!command)
		return;
	command->push_constants.offset_bytes = offset;
	command->push_constants.size_bytes = size;
	command->push_constants.data_at = at;
}

static uint32_t level_size(uint32_t size, uint32_t level)
{
	return size >> level ? size >> level : 1;
}

// A buffer's bytes at an offset, as the CPU maps them.
static volatile uint8_t *buffer_bytes(const Buffer *buffer, VkDeviceSize offset)
{
	return (volatile uint8_t *)buffer->memory->pointer + buffer->offset_bytes + (uint32_t)offset;
}

// The same as the GPU addresses them; 0 in cached memory, which the GPU never reads.
static uint32_t buffer_address(const Buffer *buffer, VkDeviceSize offset)
{
	return buffer->memory->cached ? 0 : buffer->memory->address + buffer->offset_bytes + (uint32_t)offset;
}

// The layers of a cube, or the slices of a 3D image, a copy region covers.
typedef struct {
	uint32_t first;
	uint32_t count;
} Slices;

// Whether a region lies in a level of a colour image, all of it across and down in a compressed format, in some of its
// Whether a format's texels are compressed blocks; D24S8, which the format table doesn't hold, isn't.
static bool compressed(VkFormat format)
{
	const V4xFormat *const info = v4x_format(format);
	return info && info->compressed;
}

// layers or 3D slices, and which: a cube's faces are its layers, a 3D image's slices its depth.
static bool in_texture_level(
	const Image *image, const VkImageSubresourceLayers *layers, VkOffset3D offset, VkExtent3D extent, Slices *slices)
{
	const uint32_t level = layers->mipLevel;
	if ((!image->is_texture && !image->is_sampled_depth) || level >= image->texture.levels)
		return false;
	const uint32_t width = level_size(image->width, level);
	const uint32_t height = level_size(image->height, level);
	const bool is_3d = image->texture.dimension == XSDK_TEXTURE_3D;
	*slices =
		is_3d ? (Slices){ (uint32_t)offset.z, extent.depth } : (Slices){ layers->baseArrayLayer, layers->layerCount };
	const bool one_layer = is_3d ? !layers->baseArrayLayer && layers->layerCount == 1 : !offset.z && extent.depth == 1;
	const bool whole = !offset.x && !offset.y && extent.width == width && extent.height == height;
	return offset.x >= 0 && offset.y >= 0 && extent.width && extent.height &&
		extent.width <= width - (uint32_t)offset.x && extent.height <= height - (uint32_t)offset.y &&
		(whole || !compressed(image->format)) && one_layer && slices->count && slices->first < image->texture.depth &&
		slices->count <= image->texture.depth - slices->first;
}

// The same in a colour image's level; a sampled depth image's texture holds its depth for image copies alone.
static bool in_level(
	const Image *image, const VkImageSubresourceLayers *layers, VkOffset3D offset, VkExtent3D extent, Slices *slices)
{
	return image->is_texture && in_texture_level(image, layers, offset, extent, slices);
}

// The same in a swapchain image, a front buffer, which has a texture of one level too (swapchain.c, describe_image),
// for a copy out of it alone: a frame read back, as a screenshot is.
static bool in_front_buffer(
	const Image *image, const VkImageSubresourceLayers *layers, VkOffset3D offset, VkExtent3D extent, Slices *slices)
{
	if (image->is_texture || image->is_depth || image->is_sampled_depth || !image->is_attachment || layers->mipLevel ||
		layers->baseArrayLayer || layers->layerCount != 1 || offset.z || extent.depth != 1)
		return false;
	*slices = (Slices){ 0, 1 };
	return offset.x >= 0 && offset.y >= 0 && extent.width && extent.height &&
		extent.width <= image->width - (uint32_t)offset.x && extent.height <= image->height - (uint32_t)offset.y;
}

// Whether a region is the whole of such a level across and down, from its corner.
static bool whole_level(
	const Image *image, const VkImageSubresourceLayers *layers, VkOffset3D offset, VkExtent3D extent, Slices *slices)
{
	return in_level(image, layers, offset, extent, slices) && !offset.x && !offset.y &&
		extent.width == level_size(image->width, layers->mipLevel) &&
		extent.height == level_size(image->height, layers->mipLevel);
}

// Regions of levels between a buffer and an image, in tightly packed rows or rows bufferRowLength texels long, each
// layer's or slice's rows bufferImageHeight rows after the last's.
static void record_level_copies(VkCommandBuffer commandBuffer, CommandType type, const Buffer *buffer, Image *image,
	uint32_t regionCount, const VkBufferImageCopy *pRegions)
{
	for (uint32_t i = 0; i < regionCount; i++) {
		const VkBufferImageCopy *const region = &pRegions[i];
		const uint32_t level = region->imageSubresource.mipLevel;
		Slices slices;
		const bool in_image =
			in_level(image, &region->imageSubresource, region->imageOffset, region->imageExtent, &slices) ||
			(type == COMMAND_COPY_IMAGE_TO_BUFFER &&
				in_front_buffer(image, &region->imageSubresource, region->imageOffset, region->imageExtent, &slices));
		if (!in_image || (region->bufferOffset + buffer->offset_bytes) % 4) {
			commandBuffer->result =
				v4x_host_unsupported("copies past a level, of less than a compressed level, or at unaligned offsets");
			return;
		}
		const uint32_t row_texels = region->bufferRowLength ? region->bufferRowLength : region->imageExtent.width;
		const uint32_t rows = region->bufferImageHeight ? region->bufferImageHeight : region->imageExtent.height;
		const uint32_t row_bytes = v4x_texel_blocks(image->format, row_texels) * v4x_texel_bytes(image->format);
		const LevelCopy copy = { .buffer = buffer_bytes(buffer, region->bufferOffset),
			.address = buffer_address(buffer, region->bufferOffset),
			.image = image,
			.level = level,
			.x = (uint32_t)region->imageOffset.x,
			.y = (uint32_t)region->imageOffset.y,
			.width = region->imageExtent.width,
			.height = region->imageExtent.height,
			.row_bytes = row_bytes,
			.first_slice = slices.first,
			.slice_count = slices.count,
			.slice_bytes = v4x_texel_blocks(image->format, rows) * row_bytes };
		uint32_t at = 0;
		if (!record_data(commandBuffer, &copy, sizeof copy, &at))
			return;
		Command *const command = record(commandBuffer, type);
		if (!command)
			return;
		command->state_at = at;
	}
}

VKAPI_ATTR void VKAPI_CALL vkCmdCopyImageToBuffer(VkCommandBuffer commandBuffer, VkImage srcImage,
	VkImageLayout srcImageLayout, VkBuffer dstBuffer, uint32_t regionCount, const VkBufferImageCopy *pRegions)
{
	(void)srcImageLayout;
	record_level_copies(commandBuffer, COMMAND_COPY_IMAGE_TO_BUFFER, v4x_object(dstBuffer), v4x_object(srcImage),
		regionCount, pRegions);
}

static void record_image_copy(VkCommandBuffer commandBuffer, CommandType type, Image *source, uint32_t source_level,
	Slices source_slices, Image *destination, uint32_t destination_level, Slices destination_slices, bool linear)
{
	Command *const command = record(commandBuffer, type);
	if (!command)
		return;
	command->image_copy.source = source;
	command->image_copy.destination = destination;
	command->image_copy.source_level = (uint8_t)source_level;
	command->image_copy.destination_level = (uint8_t)destination_level;
	command->image_copy.linear = linear;
	command->image_copy.source_slice = (uint16_t)source_slices.first;
	command->image_copy.destination_slice = (uint16_t)destination_slices.first;
	command->image_copy.slice_count = (uint16_t)source_slices.count;
}

// Whether one image's texels are compressed blocks and the other's aren't, which a copy would have to swap
// (src/transfer.c).
static bool compressed_apart(const Image *source, const Image *destination)
{
	return compressed(source->format) != compressed(destination->format);
}

// Whether a blit's corners are a whole level's, unflipped, and its layers or 3D slices.
static bool whole_blit_level(
	const Image *image, const VkImageSubresourceLayers *layers, const VkOffset3D offsets[2], Slices *slices)
{
	const VkExtent3D extent = { (uint32_t)offsets[1].x, (uint32_t)offsets[1].y,
		(uint32_t)(offsets[1].z - offsets[0].z) };
	return whole_level(image, layers, offsets[0], extent, slices);
}

// A command whose state is in the command buffer's data.
static void record_with_state(VkCommandBuffer commandBuffer, CommandType type, const void *state, uint32_t size_bytes)
{
	uint32_t at = 0;
	if (!record_data(commandBuffer, state, size_bytes, &at))
		return;
	Command *const command = record(commandBuffer, type);
	if (command)
		command->state_at = at;
}

// Level 0 of a tiled 2D image of a format a target draws, and one layer, its target fitting eDRAM: what a drawn blit
// takes either side.
static bool drawn_level(const Image *image, const VkImageSubresourceLayers *layers)
{
	return image->is_texture && image->texture.tiled && image->texture.dimension == XSDK_TEXTURE_2D &&
		v4x_attachment_format(image->format) && !layers->mipLevel && !layers->baseArrayLayer &&
		layers->layerCount == 1 && image->width > V4X_PACKED_SIDE && image->height > V4X_PACKED_SIDE &&
		xsdk_gpu_color_target_tiles(image->width, image->height, v4x_target_format(image->format)) <= XSDK_EDRAM_TILES;
}

static int32_t lesser(int32_t a, int32_t b)
{
	return a < b ? a : b;
}

// The GPU draws a blit between two images of one 8-bit format, into a rectangle a resolve writes: xsdk resolves a
// rectangle of an 8_8_8_8 target alone (xsdk:include/xsdk/gpu.h), and the other formats' blits stay on the CPU, which
// the console has run. The source's corner that maps to each of the destination's gives the texture coordinates there,
// so a region mirrored either way mirrors the blit.
static bool drawn_blit(Image *source, Image *destination, const VkImageBlit *region, bool linear, DrawnBlit *blit)
{
	const VkOffset3D *const from = region->srcOffsets;
	const VkOffset3D *const to = region->dstOffsets;
	const VkRect2D rect = { { lesser(to[0].x, to[1].x), lesser(to[0].y, to[1].y) },
		{ (uint32_t)abs(to[1].x - to[0].x), (uint32_t)abs(to[1].y - to[0].y) } };
	if (source == destination || source->format != destination->format || !v4x_blit_format(source->format) ||
		!drawn_level(source, &region->srcSubresource) || !drawn_level(destination, &region->dstSubresource))
		return false;
	// A rectangle off the 8-pixel grid is drawn inside the grid around it (queue.c, draw_blit).
	if (v4x_target_format(destination->format) != XSDK_TARGET_8_8_8_8 || rect.offset.x < 0 || rect.offset.y < 0 ||
		!rect.extent.width || !rect.extent.height || rect.offset.x + rect.extent.width > destination->width ||
		rect.offset.y + rect.extent.height > destination->height)
		return false;
	const bool across = to[0].x <= to[1].x;
	const bool down = to[0].y <= to[1].y;
	const float left = (float)(across ? from[0].x : from[1].x) / (float)source->width;
	const float right = (float)(across ? from[1].x : from[0].x) / (float)source->width;
	const float top = (float)(down ? from[0].y : from[1].y) / (float)source->height;
	const float bottom = (float)(down ? from[1].y : from[0].y) / (float)source->height;
	*blit = (DrawnBlit){ .source = source,
		.destination = destination,
		.rect = rect,
		.uv = { left, top, right - left, bottom - top },
		.linear = linear };
	return true;
}

// An image as the layer keeps it, for the log.
static const char *kept_as(const Image *image)
{
	return image->is_sampled_depth ? "sampled depth" : image->is_attachment ? "colour attachment" : "texture";
}

// The first copy of part of a level, as the app asks for it and the way it goes.
static void log_part_copy(const Image *source, const Image *destination, const VkImageCopy *region, const char *way)
{
	static bool logged;
	if (logged)
		return;
	logged = true;
	xsdk_log_write(
		"vulkan4xenon: a copy of part of a level: %ux%u from (%d, %d) of a %ux%u %s, format %u, to (%d, %d) "
		"of a %ux%u %s, format %u, aspects 0x%X, %s",
		(unsigned)region->extent.width, (unsigned)region->extent.height, (int)region->srcOffset.x,
		(int)region->srcOffset.y, (unsigned)source->width, (unsigned)source->height, kept_as(source),
		(unsigned)source->format, (int)region->dstOffset.x, (int)region->dstOffset.y, (unsigned)destination->width,
		(unsigned)destination->height, kept_as(destination), (unsigned)destination->format,
		(unsigned)region->srcSubresource.aspectMask, way);
}

// A region of colour levels of one 8-bit format on the GPU, as a nearest blit to its own size (drawn_blit).
static bool drawn_copy(Image *source, Image *destination, const VkImageCopy *region, DrawnBlit *blit)
{
	const VkOffset3D *const from = &region->srcOffset;
	const VkOffset3D *const to = &region->dstOffset;
	const int32_t width = (int32_t)region->extent.width;
	const int32_t height = (int32_t)region->extent.height;
	const VkImageBlit as_blit = { .srcSubresource = region->srcSubresource,
		.srcOffsets = { *from, { from->x + width, from->y + height, 1 } },
		.dstSubresource = region->dstSubresource,
		.dstOffsets = { *to, { to->x + width, to->y + height, 1 } } };
	return !from->z && !to->z && region->extent.depth == 1 && drawn_blit(source, destination, &as_blit, false, blit);
}

// A region of one sampled depth image's depth into another's on the GPU (queue.c, draw_depth_copy): depth alone, as
// PPSSPP copies it, Xenos exporting no stencil; level 0 of one layer each, the region inside both, and eDRAM room for
// the destination's depth and a colour target its size.
static bool drawn_depth_copy(Image *source, Image *destination, const VkImageCopy *region, DrawnBlit *blit)
{
	const VkImageSubresourceLayers *const from = &region->srcSubresource;
	const VkImageSubresourceLayers *const to = &region->dstSubresource;
	const VkOffset3D *const at = &region->srcOffset;
	const VkOffset3D *const into = &region->dstOffset;
	const VkExtent3D *const extent = &region->extent;
	if (!source->is_sampled_depth || !destination->is_sampled_depth || source == destination ||
		source->samples != VK_SAMPLE_COUNT_1_BIT || destination->samples != VK_SAMPLE_COUNT_1_BIT ||
		from->aspectMask != VK_IMAGE_ASPECT_DEPTH_BIT || to->aspectMask != VK_IMAGE_ASPECT_DEPTH_BIT ||
		from->mipLevel || to->mipLevel || from->baseArrayLayer || to->baseArrayLayer || from->layerCount != 1 ||
		to->layerCount != 1 || at->z || into->z || extent->depth != 1 || at->x < 0 || at->y < 0 || into->x < 0 ||
		into->y < 0 || !extent->width || !extent->height || at->x + extent->width > source->width ||
		at->y + extent->height > source->height || into->x + extent->width > destination->width ||
		into->y + extent->height > destination->height ||
		2 * xsdk_gpu_target_tiles(destination->width, destination->height) > XSDK_EDRAM_TILES)
		return false;
	*blit = (DrawnBlit){ .source = source,
		.destination = destination,
		.rect = { { into->x, into->y }, { extent->width, extent->height } },
		.uv = { (float)at->x / (float)source->width, (float)at->y / (float)source->height,
			(float)extent->width / (float)source->width, (float)extent->height / (float)source->height } };
	return true;
}

// The bits of a sampled depth image's words an aspect copies, depth above stencil as its 24_8 texture holds them
// (tests/test_small_depth.c reads them so); every bit of a colour image's.
static uint32_t aspect_mask(const Image *image, VkImageAspectFlags aspects)
{
	if (!image->is_sampled_depth)
		return UINT32_MAX;
	return (aspects & VK_IMAGE_ASPECT_DEPTH_BIT ? 0xFFFFFF00u : 0) |
		(aspects & VK_IMAGE_ASPECT_STENCIL_BIT ? 0xFFu : 0);
}

// Whole colour levels of the same size, their bits as they are between formats of one texel size, compressed or not.
// Part of a level, or a sampled depth image's, between images of one texel size, uncompressed: on the GPU where it can
// draw it (drawn_copy), else on the CPU at replay, a row at a time. A depth image's depth reaches its texture at a
// barrier moving it to be copied from (record_image_barriers).
VKAPI_ATTR void VKAPI_CALL vkCmdCopyImage(VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout,
	VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageCopy *pRegions)
{
	(void)srcImageLayout;
	(void)dstImageLayout;
	Image *const source = v4x_object(srcImage);
	Image *const destination = v4x_object(dstImage);
	for (uint32_t i = 0; i < regionCount; i++) {
		const VkImageCopy *const region = &pRegions[i];
		Slices from;
		Slices to;
		const bool apart = v4x_texel_bytes(source->format) != v4x_texel_bytes(destination->format) ||
			compressed_apart(source, destination);
		if (!apart && whole_level(source, &region->srcSubresource, region->srcOffset, region->extent, &from) &&
			whole_level(destination, &region->dstSubresource, region->dstOffset, region->extent, &to) &&
			from.count == to.count) {
			record_image_copy(commandBuffer, COMMAND_COPY_IMAGE, source, region->srcSubresource.mipLevel, from,
				destination, region->dstSubresource.mipLevel, to, false);
			continue;
		}
		DrawnBlit blit;
		if (!apart && drawn_copy(source, destination, region, &blit)) {
			log_part_copy(source, destination, region, "drawn");
			record_with_state(commandBuffer, COMMAND_DRAW_BLIT, &blit, sizeof blit);
			continue;
		}
		if (drawn_depth_copy(source, destination, region, &blit)) {
			log_part_copy(source, destination, region, "depth drawn");
			record_with_state(commandBuffer, COMMAND_DRAW_DEPTH_COPY, &blit, sizeof blit);
			continue;
		}
		const uint32_t mask = aspect_mask(source, region->srcSubresource.aspectMask);
		if (apart || source->is_sampled_depth != destination->is_sampled_depth || !mask ||
			region->srcSubresource.aspectMask != region->dstSubresource.aspectMask ||
			!in_texture_level(source, &region->srcSubresource, region->srcOffset, region->extent, &from) ||
			!in_texture_level(destination, &region->dstSubresource, region->dstOffset, region->extent, &to) ||
			from.count != to.count || compressed(source->format)) {
			commandBuffer->result = v4x_host_unsupported(
				"image copies between compressed and uncompressed formats, of part of a compressed level, or of depth "
				"images not sampled");
			return;
		}
		log_part_copy(source, destination, region, "on the CPU");
		const PartCopy copy = { .source = source,
			.destination = destination,
			.source_level = region->srcSubresource.mipLevel,
			.destination_level = region->dstSubresource.mipLevel,
			.source_slice = from.first,
			.destination_slice = to.first,
			.slice_count = from.count,
			.source_x = (uint32_t)region->srcOffset.x,
			.source_y = (uint32_t)region->srcOffset.y,
			.destination_x = (uint32_t)region->dstOffset.x,
			.destination_y = (uint32_t)region->dstOffset.y,
			.width = region->extent.width,
			.height = region->extent.height,
			.mask = mask };
		record_with_state(commandBuffer, COMMAND_COPY_IMAGE_PART, &copy, sizeof copy);
	}
}

// Level 0 of a tiled 2D R8 image, one layer: no target takes R8, but an 8_8_8_8 target's red resolves into it
// (xsdk_gpu_resolve_texture), so a drawn upload goes through one of those of the image's size.
static bool drawn_r8_level(const Image *image, const VkImageSubresourceLayers *layers)
{
	return image->is_texture && image->texture.tiled && image->texture.dimension == XSDK_TEXTURE_2D &&
		image->texture.format == XSDK_FORMAT_R8 && !layers->mipLevel && !layers->baseArrayLayer &&
		layers->layerCount == 1 && image->width > V4X_PACKED_SIDE && image->height > V4X_PACKED_SIDE &&
		xsdk_gpu_color_target_tiles(image->width, image->height, XSDK_TARGET_8_8_8_8) <= XSDK_EDRAM_TILES;
}

// The GPU draws a copy into an image from its write-combined memory, which the CPU reads back at about 40 MB/s
// (Flycast's movie frames on the console, 2026-10-27): the buffer's rows as a linear texture of the image's format,
// drawn texel for texel as a nearest blit, where a fetch can take them, 4 KB aligned and each row as long as xsdk lays
// a linear texture's out (xsdk:src/texture.c, base_pitch_blocks), into a rectangle of an image a drawn blit takes, or
// of an R8 one, as a video's planes are. Cached memory, which the GPU never reads, stays on the CPU, which reads it at
// the cache's speed.
static bool drawn_upload(const Buffer *buffer, Image *image, const VkBufferImageCopy *region, DrawnUpload *upload)
{
	const VkRect2D rect = { { region->imageOffset.x, region->imageOffset.y },
		{ region->imageExtent.width, region->imageExtent.height } };
	const uint32_t address = buffer_address(buffer, region->bufferOffset);
	const bool drawn_into = drawn_r8_level(image, &region->imageSubresource) ||
		(drawn_level(image, &region->imageSubresource) && v4x_target_format(image->format) == XSDK_TARGET_8_8_8_8);
	if (!address || address % FETCH_ALIGNMENT || region->imageOffset.z || region->imageExtent.depth != 1 || !drawn_into ||
		!on_grid(rect.offset.x, rect.extent.width, image->width) ||
		!on_grid(rect.offset.y, rect.extent.height, image->height))
		return false;
	const uint32_t row_texels = region->bufferRowLength ? region->bufferRowLength : rect.extent.width;
	XsdkTexture *const texture = &upload->texture;
	if (!NT_SUCCESS(xsdk_texture_init(texture, image->texture.format, row_texels, rect.extent.height, 1, false)) ||
		texture->pitch != row_texels)
		return false;
	xsdk_texture_attach(texture, (volatile uint32_t *)buffer_bytes(buffer, region->bufferOffset));
	upload->blit = (DrawnBlit){
		.destination = image, .rect = rect, .uv = { 0.0f, 0.0f, (float)rect.extent.width / (float)row_texels, 1.0f }
	};
	return true;
}

// Each region on the GPU where it can draw it (drawn_upload), else on the CPU at replay.
VKAPI_ATTR void VKAPI_CALL vkCmdCopyBufferToImage(VkCommandBuffer commandBuffer, VkBuffer srcBuffer, VkImage dstImage,
	VkImageLayout dstImageLayout, uint32_t regionCount, const VkBufferImageCopy *pRegions)
{
	(void)dstImageLayout;
	const Buffer *const buffer = v4x_object(srcBuffer);
	Image *const image = v4x_object(dstImage);
	for (uint32_t i = 0; i < regionCount; i++) {
		DrawnUpload upload;
		if (drawn_upload(buffer, image, &pRegions[i], &upload))
			record_with_state(commandBuffer, COMMAND_DRAW_UPLOAD, &upload, sizeof upload);
		else
			record_level_copies(commandBuffer, COMMAND_COPY_BUFFER_TO_IMAGE, buffer, image, 1, &pRegions[i]);
	}
}

// On the GPU where it can draw them (drawn_blit), else on the CPU at replay: whole levels to whole levels of an image
// of the same format, one the CPU unpacks (v4x_blit_format).
VKAPI_ATTR void VKAPI_CALL vkCmdBlitImage(VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout,
	VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageBlit *pRegions, VkFilter filter)
{
	(void)srcImageLayout;
	(void)dstImageLayout;
	Image *const source = v4x_object(srcImage);
	Image *const destination = v4x_object(dstImage);
	for (uint32_t i = 0; i < regionCount; i++) {
		const VkImageBlit *const region = &pRegions[i];
		DrawnBlit blit;
		if (filter <= VK_FILTER_LINEAR && drawn_blit(source, destination, region, filter == VK_FILTER_LINEAR, &blit)) {
			record_with_state(commandBuffer, COMMAND_DRAW_BLIT, &blit, sizeof blit);
			continue;
		}
		Slices from;
		Slices to;
		// Each layer or 3D slice into one of its own: a blit doesn't scale a 3D image's depth.
		if (!whole_blit_level(source, &region->srcSubresource, region->srcOffsets, &from) ||
			!whole_blit_level(destination, &region->dstSubresource, region->dstOffsets, &to) ||
			from.count != to.count || source->format != destination->format || !v4x_blit_format(source->format) ||
			filter > VK_FILTER_LINEAR) {
			commandBuffer->result = v4x_host_unsupported(
				"blits the GPU can't draw: part of a level, flipped, scaled in depth, "
				"between formats or of formats that don't blit");
			return;
		}
		record_image_copy(commandBuffer, COMMAND_BLIT_IMAGE, source, region->srcSubresource.mipLevel, from, destination,
			region->dstSubresource.mipLevel, to, filter == VK_FILTER_LINEAR);
	}
}

VKAPI_ATTR void VKAPI_CALL vkCmdClearColorImage(VkCommandBuffer commandBuffer, VkImage image, VkImageLayout imageLayout,
	const VkClearColorValue *pColor, uint32_t rangeCount, const VkImageSubresourceRange *pRanges)
{
	(void)imageLayout;
	Image *const object = v4x_object(image);
	for (uint32_t i = 0; i < rangeCount; i++) {
		const VkImageSubresourceRange *const range = &pRanges[i];
		const uint32_t levels = range->levelCount == VK_REMAINING_MIP_LEVELS
			? object->texture.levels - range->baseMipLevel
			: range->levelCount;
		const V4xFormat *const format = v4x_format(object->format);
		// A cube's faces are its layers; a 3D image's one layer is all its slices.
		const uint32_t layers = object->texture.dimension == XSDK_TEXTURE_CUBE ? XSDK_CUBE_FACES : 1;
		const uint32_t layer_count =
			range->layerCount == VK_REMAINING_ARRAY_LAYERS ? layers - range->baseArrayLayer : range->layerCount;
		// Vulkan clears no compressed image.
		if (!object->is_texture || !format || format->compressed || range->baseArrayLayer >= layers || !layer_count ||
			layer_count > layers - range->baseArrayLayer) {
			commandBuffer->result =
				v4x_host_unsupported("colour clears of images other than uncompressed colour images");
			return;
		}
		const bool is_3d = object->texture.dimension == XSDK_TEXTURE_3D;
		Command *const command = record(commandBuffer, COMMAND_CLEAR_COLOR_IMAGE);
		if (!command)
			return;
		command->clear.image = object;
		command->clear.first_level = (uint8_t)range->baseMipLevel;
		command->clear.level_count = (uint8_t)levels;
		command->clear.first_slice = (uint16_t)(is_3d ? 0 : range->baseArrayLayer);
		command->clear.slice_count = (uint16_t)(is_3d ? object->texture.depth : layer_count);
		v4x_format_pack(format, pColor->float32, command->clear.texel);
	}
}

// Depth and stencil clear together, as one register holds both (docs/SUPPORT.md, Render passes), so a range of one
// alone is refused.
VKAPI_ATTR void VKAPI_CALL vkCmdClearDepthStencilImage(VkCommandBuffer commandBuffer, VkImage image,
	VkImageLayout imageLayout, const VkClearDepthStencilValue *pDepthStencil, uint32_t rangeCount,
	const VkImageSubresourceRange *pRanges)
{
	(void)imageLayout;
	Image *const object = v4x_object(image);
	const VkImageAspectFlags both = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
	for (uint32_t i = 0; i < rangeCount; i++) {
		if (!object->is_depth || pRanges[i].aspectMask != both) {
			commandBuffer->result = v4x_host_unsupported("depth image clears of depth or stencil alone");
			return;
		}
	}
	Command *const command = rangeCount ? record(commandBuffer, COMMAND_CLEAR_DEPTH_IMAGE) : NULL;
	if (!command)
		return;
	command->depth_clear.image = object;
	command->depth_clear.depth = pDepthStencil->depth;
	command->depth_clear.stencil = (uint8_t)pDepthStencil->stencil;
}

// Each rectangle a draw the scissor cuts to it, of one layer, in the pass's colour attachments and its depth.
VKAPI_ATTR void VKAPI_CALL vkCmdClearAttachments(VkCommandBuffer commandBuffer, uint32_t attachmentCount,
	const VkClearAttachment *pAttachments, uint32_t rectCount, const VkClearRect *pRects)
{
	ClearRect clear = { .colors_cleared = 0 };
	for (uint32_t i = 0; i < attachmentCount; i++) {
		const VkClearAttachment *const attachment = &pAttachments[i];
		const uint32_t color = attachment->colorAttachment;
		if ((attachment->aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) && color < V4X_MAX_COLOR_ATTACHMENTS) {
			clear.colors_cleared |= 1u << color;
			memcpy(clear.colors[color], attachment->clearValue.color.float32, sizeof clear.colors[color]);
		}
		if (attachment->aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) {
			clear.clears_depth = true;
			clear.depth = attachment->clearValue.depthStencil.depth;
		}
		if (attachment->aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) {
			clear.clears_stencil = true;
			clear.stencil = attachment->clearValue.depthStencil.stencil;
		}
	}
	for (uint32_t i = 0; i < rectCount; i++) {
		if (pRects[i].baseArrayLayer || pRects[i].layerCount != 1) {
			commandBuffer->result = v4x_host_unsupported("attachment clears of layers past the first");
			return;
		}
		clear.rect = pRects[i].rect;
		uint32_t at = 0;
		if (!record_data(commandBuffer, &clear, sizeof clear, &at))
			return;
		Command *const command = record(commandBuffer, COMMAND_CLEAR_ATTACHMENTS);
		if (!command)
			return;
		command->state_at = at;
	}
}

static void record_buffer_copy(VkCommandBuffer commandBuffer, CommandType type, volatile const uint8_t *source,
	const Buffer *destination, VkDeviceSize offset, uint32_t size_bytes, uint32_t data)
{
	Command *const command = record(commandBuffer, type);
	if (!command)
		return;
	command->buffer_copy.source = source;
	command->buffer_copy.destination = buffer_bytes(destination, offset);
	command->buffer_copy.address = buffer_address(destination, offset);
	command->buffer_copy.size_bytes = size_bytes;
	command->buffer_copy.data = data;
}

VKAPI_ATTR void VKAPI_CALL vkCmdCopyBuffer(VkCommandBuffer commandBuffer, VkBuffer srcBuffer, VkBuffer dstBuffer,
	uint32_t regionCount, const VkBufferCopy *pRegions)
{
	for (uint32_t i = 0; i < regionCount; i++)
		record_buffer_copy(commandBuffer, COMMAND_COPY_BUFFER,
			buffer_bytes(v4x_object(srcBuffer), pRegions[i].srcOffset), v4x_object(dstBuffer), pRegions[i].dstOffset,
			(uint32_t)pRegions[i].size, 0);
}

// The bytes go into the command buffer's data as it's recorded, as the spec has it.
VKAPI_ATTR void VKAPI_CALL vkCmdUpdateBuffer(
	VkCommandBuffer commandBuffer, VkBuffer dstBuffer, VkDeviceSize dstOffset, VkDeviceSize dataSize, const void *pData)
{
	uint32_t at = 0;
	if (record_data(commandBuffer, pData, (uint32_t)dataSize, &at))
		record_buffer_copy(
			commandBuffer, COMMAND_UPDATE_BUFFER, NULL, v4x_object(dstBuffer), dstOffset, (uint32_t)dataSize, at);
}

// The word goes in the CPU's byte order, as the spec has it: the host's.
VKAPI_ATTR void VKAPI_CALL vkCmdFillBuffer(
	VkCommandBuffer commandBuffer, VkBuffer dstBuffer, VkDeviceSize dstOffset, VkDeviceSize size, uint32_t data)
{
	const Buffer *const buffer = v4x_object(dstBuffer);
	const VkDeviceSize bytes = size == VK_WHOLE_SIZE ? (buffer->size - dstOffset) & ~(VkDeviceSize)3 : size;
	record_buffer_copy(commandBuffer, COMMAND_FILL_BUFFER, NULL, buffer, dstOffset, (uint32_t)bytes, data);
}

// Replay is in order and copies wait for the GPU, so barriers need nothing. But a sampled depth image's depth reaches
// its texture only from a render pass that leaves it to be read (render_pass.c), so a barrier that moves it from an
// attachment to be read is refused rather than sampling what it held before; a multisampled one is never sampled.
// A barrier moving a sampled depth image from an attachment to be read or copied from, outside a pass, resolves its
// depth then, as a pass that leaves it to be read does at its end (queue.c, resolve_depth_to_read); the way back needs
// nothing, as eDRAM still holds it. Inside a pass, where Vulkan has no layout change, it's refused.
static void record_image_barriers(
	VkCommandBuffer commandBuffer, uint32_t imageMemoryBarrierCount, const VkImageMemoryBarrier *pImageMemoryBarriers)
{
	for (uint32_t i = 0; i < imageMemoryBarrierCount; i++) {
		const VkImageMemoryBarrier *const barrier = &pImageMemoryBarriers[i];
		Image *const image = v4x_object(barrier->image);
		if (!image->is_sampled_depth || image->samples != 1 ||
			barrier->oldLayout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL ||
			!v4x_read_layout(barrier->newLayout))
			continue;
		if (commandBuffer->render_pass) {
			commandBuffer->result =
				v4x_host_unsupported("barriers inside a render pass moving a sampled depth image to be read");
			return;
		}
		Command *const command = record(commandBuffer, COMMAND_RESOLVE_DEPTH);
		if (!command)
			return;
		command->depth_to_read = image;
	}
}

VKAPI_ATTR void VKAPI_CALL vkCmdPipelineBarrier(VkCommandBuffer commandBuffer, VkPipelineStageFlags srcStageMask,
	VkPipelineStageFlags dstStageMask, VkDependencyFlags dependencyFlags, uint32_t memoryBarrierCount,
	const VkMemoryBarrier *pMemoryBarriers, uint32_t bufferMemoryBarrierCount,
	const VkBufferMemoryBarrier *pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount,
	const VkImageMemoryBarrier *pImageMemoryBarriers)
{
	(void)srcStageMask;
	(void)dstStageMask;
	(void)dependencyFlags;
	(void)memoryBarrierCount;
	(void)pMemoryBarriers;
	(void)bufferMemoryBarrierCount;
	(void)pBufferMemoryBarriers;
	record_image_barriers(commandBuffer, imageMemoryBarrierCount, pImageMemoryBarriers);
}

// The GPU writes the event's word once the work before it is done, whatever the stages.
static void record_event(VkCommandBuffer commandBuffer, VkEvent event, uint32_t value)
{
	Command *const command = record(commandBuffer, COMMAND_WRITE_EVENT);
	if (!command)
		return;
	command->event.address = ((const Event *)v4x_object(event))->address;
	command->event.value = value;
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetEvent(VkCommandBuffer commandBuffer, VkEvent event, VkPipelineStageFlags stageMask)
{
	(void)stageMask;
	record_event(commandBuffer, event, 1);
}

VKAPI_ATTR void VKAPI_CALL vkCmdResetEvent(VkCommandBuffer commandBuffer, VkEvent event, VkPipelineStageFlags stageMask)
{
	(void)stageMask;
	record_event(commandBuffer, event, 0);
}

// The GPU waits on each event's word; the barriers are a pipeline barrier's.
VKAPI_ATTR void VKAPI_CALL vkCmdWaitEvents(VkCommandBuffer commandBuffer, uint32_t eventCount, const VkEvent *pEvents,
	VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask, uint32_t memoryBarrierCount,
	const VkMemoryBarrier *pMemoryBarriers, uint32_t bufferMemoryBarrierCount,
	const VkBufferMemoryBarrier *pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount,
	const VkImageMemoryBarrier *pImageMemoryBarriers)
{
	(void)srcStageMask;
	(void)dstStageMask;
	(void)memoryBarrierCount;
	(void)pMemoryBarriers;
	(void)bufferMemoryBarrierCount;
	(void)pBufferMemoryBarriers;
	uint32_t at = 0;
	if (!record_data(commandBuffer, pEvents, eventCount * sizeof *pEvents, &at))
		return;
	Command *const command = record(commandBuffer, COMMAND_WAIT_EVENTS);
	if (!command)
		return;
	command->wait_events.events_at = at;
	command->wait_events.count = eventCount;
	// After the wait, as Vulkan orders a barrier's work.
	record_image_barriers(commandBuffer, imageMemoryBarrierCount, pImageMemoryBarriers);
}

static void record_queries(
	VkCommandBuffer commandBuffer, CommandType type, VkQueryPool queryPool, uint32_t first, uint32_t count)
{
	Command *const command = record(commandBuffer, type);
	if (!command)
		return;
	command->queries.pool = v4x_object(queryPool);
	command->queries.first = first;
	command->queries.count = count;
}

VKAPI_ATTR void VKAPI_CALL vkCmdResetQueryPool(
	VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t firstQuery, uint32_t queryCount)
{
	record_queries(commandBuffer, COMMAND_RESET_QUERIES, queryPool, firstQuery, queryCount);
}

// Only occlusion queries are begun, D3D's visibility query, which tells whether draws rasterized anything, so
// occlusionQueryPrecise isn't reported (docs/SUPPORT.md, Queries). Inside a render pass the replay draws nothing of its
// own but clears, which it keeps out of them (queue.c); outside one, its resolves and blits would count.
VKAPI_ATTR void VKAPI_CALL vkCmdBeginQuery(
	VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query, VkQueryControlFlags flags)
{
	if (flags & VK_QUERY_CONTROL_PRECISE_BIT) {
		commandBuffer->result = v4x_host_unsupported("precise occlusion queries");
		return;
	}
	if (!commandBuffer->render_pass && !commandBuffer->continues_pass) {
		commandBuffer->result = v4x_host_unsupported("occlusion queries begun outside a render pass");
		return;
	}
	// A tiled pass's recording runs once a band, and its last band would decide (xsdk:include/xsdk/gpu.h).
	if (in_tiled_pass(commandBuffer)) {
		commandBuffer->result = v4x_host_unsupported("queries in a render pass past eDRAM");
		return;
	}
	record_queries(commandBuffer, COMMAND_BEGIN_QUERY, queryPool, query, 1);
}

VKAPI_ATTR void VKAPI_CALL vkCmdEndQuery(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query)
{
	record_queries(commandBuffer, COMMAND_END_QUERY, queryPool, query, 1);
}

// At the top of the pipe the clock is copied as the command processor reaches it; at any later stage once the GPU is
// idle, the latest any stage finishes.
VKAPI_ATTR void VKAPI_CALL vkCmdWriteTimestamp(
	VkCommandBuffer commandBuffer, VkPipelineStageFlagBits pipelineStage, VkQueryPool queryPool, uint32_t query)
{
	if (in_tiled_pass(commandBuffer)) {
		commandBuffer->result = v4x_host_unsupported("time stamps in a render pass past eDRAM");
		return;
	}
	Command *const command = record(commandBuffer, COMMAND_WRITE_TIMESTAMP);
	if (!command)
		return;
	command->timestamp.pool = v4x_object(queryPool);
	command->timestamp.query = query;
	command->timestamp.after_work = pipelineStage != VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
}

VKAPI_ATTR void VKAPI_CALL vkCmdCopyQueryPoolResults(VkCommandBuffer commandBuffer, VkQueryPool queryPool,
	uint32_t firstQuery, uint32_t queryCount, VkBuffer dstBuffer, VkDeviceSize dstOffset, VkDeviceSize stride,
	VkQueryResultFlags flags)
{
	const Buffer *const buffer = v4x_object(dstBuffer);
	const QueryCopy copy = {
		.pool = v4x_object(queryPool),
		.first = firstQuery,
		.count = queryCount,
		.destination = buffer_bytes(buffer, dstOffset),
		.address = buffer_address(buffer, dstOffset),
		.stride_bytes = (uint32_t)stride,
		.flags = flags,
	};
	uint32_t at = 0;
	if (!record_data(commandBuffer, &copy, sizeof copy, &at))
		return;
	Command *const command = record(commandBuffer, COMMAND_COPY_QUERY_RESULTS);
	if (command)
		command->state_at = at;
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetViewport(
	VkCommandBuffer commandBuffer, uint32_t firstViewport, uint32_t viewportCount, const VkViewport *pViewports)
{
	uint32_t at = 0;
	if (firstViewport || viewportCount != 1) {
		commandBuffer->result = v4x_host_unsupported("viewports other than the first");
		return;
	}
	if (!record_data(commandBuffer, pViewports, sizeof *pViewports, &at))
		return;
	Command *const command = record(commandBuffer, COMMAND_SET_VIEWPORT);
	if (command)
		command->state_at = at;
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetScissor(
	VkCommandBuffer commandBuffer, uint32_t firstScissor, uint32_t scissorCount, const VkRect2D *pScissors)
{
	uint32_t at = 0;
	if (firstScissor || scissorCount != 1) {
		commandBuffer->result = v4x_host_unsupported("scissors other than the first");
		return;
	}
	if (!record_data(commandBuffer, pScissors, sizeof *pScissors, &at))
		return;
	Command *const command = record(commandBuffer, COMMAND_SET_SCISSOR);
	if (command)
		command->state_at = at;
}

// Without wideLines, 1 is the only width, and lines are drawn 1 pixel wide (docs/SUPPORT.md, Pipelines).
VKAPI_ATTR void VKAPI_CALL vkCmdSetLineWidth(VkCommandBuffer commandBuffer, float lineWidth)
{
	if (lineWidth != 1.0f)
		commandBuffer->result = v4x_host_unsupported("line widths other than 1");
}

// Each face has a setting of its own (docs/SUPPORT.md, Pipelines).
static void record_stencil(
	VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask, VkDynamicState state, uint32_t value)
{
	Command *const command = record(commandBuffer, COMMAND_SET_STENCIL);
	if (!command)
		return;
	command->stencil.state = (uint32_t)state;
	command->stencil.faces = faceMask;
	command->stencil.value = (uint8_t)value;
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetStencilCompareMask(
	VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask, uint32_t compareMask)
{
	record_stencil(commandBuffer, faceMask, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, compareMask);
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetStencilWriteMask(
	VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask, uint32_t writeMask)
{
	record_stencil(commandBuffer, faceMask, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, writeMask);
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetStencilReference(
	VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask, uint32_t reference)
{
	record_stencil(commandBuffer, faceMask, VK_DYNAMIC_STATE_STENCIL_REFERENCE, reference);
}

// Without depthBiasClamp, the clamp is 0 (docs/SUPPORT.md, Pipelines).
VKAPI_ATTR void VKAPI_CALL vkCmdSetDepthBias(
	VkCommandBuffer commandBuffer, float depthBiasConstantFactor, float depthBiasClamp, float depthBiasSlopeFactor)
{
	if (depthBiasClamp != 0.0f) {
		commandBuffer->result = v4x_host_unsupported("depth bias clamps");
		return;
	}
	Command *const command = record(commandBuffer, COMMAND_SET_DEPTH_BIAS);
	if (!command)
		return;
	command->depth_bias.constant = depthBiasConstantFactor;
	command->depth_bias.slope = depthBiasSlopeFactor;
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetBlendConstants(VkCommandBuffer commandBuffer, const float blendConstants[4])
{
	Command *const command = record(commandBuffer, COMMAND_SET_BLEND_CONSTANTS);
	if (command)
		memcpy(command->blend_constants, blendConstants, sizeof command->blend_constants);
}

VKAPI_ATTR void VKAPI_CALL vkCmdSetDepthBounds(
	VkCommandBuffer commandBuffer, float minDepthBounds, float maxDepthBounds)
{
	(void)minDepthBounds;
	(void)maxDepthBounds;
	commandBuffer->result = v4x_host_unsupported("depth bounds");
}

VKAPI_ATTR void VKAPI_CALL vkCmdDispatch(
	VkCommandBuffer commandBuffer, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ)
{
	(void)groupCountX;
	(void)groupCountY;
	(void)groupCountZ;
	commandBuffer->result = v4x_host_unsupported("compute dispatches");
}

VKAPI_ATTR void VKAPI_CALL vkCmdDispatchIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset)
{
	(void)buffer;
	(void)offset;
	commandBuffer->result = v4x_host_unsupported("compute dispatches");
}

// A multisampled depth image's sample 0, the whole of it, into a depth image of its size with a texture, taken out of
// eDRAM at the end of the render pass just before, which drew it, as xsdk's depth resolve copies sample 0
// (xsdk:docs/HARDWARE.md, "Multisampled formats and targets, milestone 44 step 3").
static void record_depth_resolve(
	VkCommandBuffer commandBuffer, const Image *source, Image *destination, const VkImageResolve *region)
{
	Command *const end = commandBuffer->count ? &commandBuffer->commands[commandBuffer->count - 1] : NULL;
	const bool after_pass = end && end->type == COMMAND_END_RENDER_PASS && !end->resolved_depth &&
		commandBuffer->framebuffer && commandBuffer->framebuffer->subpasses[commandBuffer->subpass].depth == source;
	const bool whole = !region->srcOffset.x && !region->srcOffset.y && !region->dstOffset.x && !region->dstOffset.y &&
		region->extent.width == source->width && region->extent.height == source->height;
	if (!after_pass || !whole || source->samples == VK_SAMPLE_COUNT_1_BIT || !destination->is_sampled_depth ||
		destination->samples != VK_SAMPLE_COUNT_1_BIT || destination->width != source->width ||
		destination->height != source->height) {
		commandBuffer->result =
			v4x_host_unsupported("depth resolves but a multisampled one's, whole, into a sampled one, after its pass");
		return;
	}
	end->resolved_depth = destination;
}

// A multisampled image's memory holds its samples' average, as the pass that stored it resolved them (docs/SUPPORT.md,
// Render passes), so a resolve copies that, whole, as vkCmdCopyImage copies a level.
VKAPI_ATTR void VKAPI_CALL vkCmdResolveImage(VkCommandBuffer commandBuffer, VkImage srcImage,
	VkImageLayout srcImageLayout, VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount,
	const VkImageResolve *pRegions)
{
	(void)srcImageLayout;
	(void)dstImageLayout;
	Image *const source = v4x_object(srcImage);
	Image *const destination = v4x_object(dstImage);
	for (uint32_t i = 0; i < regionCount; i++) {
		const VkImageResolve *const region = &pRegions[i];
		if (source->is_depth) {
			record_depth_resolve(commandBuffer, source, destination, region);
			continue;
		}
		Slices from;
		Slices to;
		if (!whole_level(source, &region->srcSubresource, region->srcOffset, region->extent, &from) ||
			!whole_level(destination, &region->dstSubresource, region->dstOffset, region->extent, &to) ||
			source->format != destination->format) {
			commandBuffer->result = v4x_host_unsupported("resolves of less than a whole image, or between formats");
			return;
		}
		record_image_copy(commandBuffer, COMMAND_COPY_IMAGE, source, 0, from, destination, 0, to, false);
	}
}

VKAPI_ATTR void VKAPI_CALL vkCmdBindIndexBuffer(
	VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, VkIndexType indexType)
{
	Command *const command = record(commandBuffer, COMMAND_BIND_INDEX_BUFFER);
	if (!command)
		return;
	const Buffer *const object = v4x_object(buffer);
	command->index_buffer.bytes = buffer_bytes(object, offset);
	command->index_buffer.address = object->memory->address + object->offset_bytes + (uint32_t)offset;
	command->index_buffer.is_32_bit = indexType == VK_INDEX_TYPE_UINT32;
}

VKAPI_ATTR void VKAPI_CALL vkCmdDrawIndexed(VkCommandBuffer commandBuffer, uint32_t indexCount, uint32_t instanceCount,
	uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance)
{
	if (!indexCount || !instanceCount || !splittable(commandBuffer, indexCount))
		return;
	Command *const command = record(commandBuffer, COMMAND_DRAW_INDEXED);
	if (!command)
		return;
	command->draw_indexed.index_count = indexCount;
	command->draw_indexed.first_index = firstIndex;
	command->draw_indexed.vertex_offset = vertexOffset;
	command->draw_indexed.instance_count = instanceCount;
	command->draw_indexed.first_instance = firstInstance;
}

// One draw at most, without multiDrawIndirect; its parameters are read at replay (queue.c).
static void record_indirect(
	VkCommandBuffer commandBuffer, CommandType type, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount)
{
	if (drawCount > 1) {
		commandBuffer->result = v4x_host_unsupported("indirect draws of more than one draw");
		return;
	}
	Command *const command = drawCount ? record(commandBuffer, type) : NULL;
	if (command)
		command->parameters = (volatile const uint32_t *)buffer_bytes(v4x_object(buffer), offset);
}

VKAPI_ATTR void VKAPI_CALL vkCmdDrawIndirect(
	VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride)
{
	(void)stride;
	record_indirect(commandBuffer, COMMAND_DRAW_INDIRECT, buffer, offset, drawCount);
}

VKAPI_ATTR void VKAPI_CALL vkCmdDrawIndexedIndirect(
	VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride)
{
	(void)stride;
	record_indirect(commandBuffer, COMMAND_DRAW_INDEXED_INDIRECT, buffer, offset, drawCount);
}
