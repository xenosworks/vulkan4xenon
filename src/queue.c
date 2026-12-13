#include <altivec.h>
#include <assert.h>
#include <math.h>
#include <string.h>

#include <vulkan/vulkan.h>

#include "blit.h"
#include "host.h"
#include "objects.h"
#include "pipeline_state.h"
#include "profile.h"
#include "sync.h"
#include "transfer.h"
#include "xsdk/gpu.h"
#include "xsdk/log.h"
#include "xsdk/texture.h"
#include "xsdk/xsc.h"

enum {
	IDLE_TIMEOUT_MS = 10000,
	// All of physical memory, as libxenon invalidates it (libxenon:drivers/xenos/xe.c:992).
	ALL_MEMORY_BYTES = 0x20000000,
	// The GPU loads constants from 64-byte aligned memory (xsdk:include/xsdk/gpu.h), in groups (V4X_CONSTANT_GROUP).
	LOAD_ALIGNMENT_BYTES = 64,
	// The visibility ids one status word holds (xsdk:include/xsdk/gpu.h).
	VISIBILITY_WORD_IDS = XSDK_VISIBILITY_IDS / 2,
	// The push constants in quads of 16 bytes, a float constant register each.
	PUSH_QUADS = V4X_MAX_PUSH_CONSTANT_BYTES / 16,
	// The commands after a pass's end looked through for what reads its image before its next pass (resolve_can_wait).
	RESOLVE_SCAN_COMMANDS = 256,
};

typedef struct {
	uint32_t address;
	uint32_t size_bytes;
} VertexBinding;

typedef struct {
	const XsdkTexture *texture;
	const Sampler *sampler;
} PointedTexture;

// The pipeline state the replay last gave xsdk, so a draw sets only what differs: whose shaders, whose literals, and
// the values the rest were worked out from or are.
typedef struct {
	const Pipeline *pipeline;
	const V4xShader *vertex_literals;
	const V4xShader *pixel_literals;
	VkViewport viewport;
	VkRect2D scissor;
	XsdkBlendState blends[V4X_MAX_COLOR_ATTACHMENTS];
	uint32_t blend_count;
	XsdkRasterState raster;
	XsdkDepthStencilState depth_stencil;
} AppliedState;

// What a replay has written into each stage's float constants, stage 0 the vertex shader's and 1 the pixel shader's, so
// a write of what registers already hold, or a load of memory a group already holds, is left out. A group loaded from
// memory holds its address, bit 0 set, in loaded, and 0 stands for none, as a load's address is 64-byte aligned. A
// register in a group holding no load holds its value in held_values while known is set: setting any register of a
// group rewrites the rest from xsdk's own copy of what was set (xsdk:include/xsdk/gpu.h), which holds the same.
typedef struct {
	uint8_t known[2][V4X_FLOAT_CONSTANTS];
	uint32_t loaded[2][V4X_FLOAT_CONSTANTS / V4X_CONSTANT_GROUP];
} HeldConstants;

// What one replay has bound so far.
typedef struct {
	VkQueue queue;
	// The submission it belongs to (VkQueue_T's serial).
	uint32_t serial;
	const Pipeline *pipeline;
	// The pipeline's registers must be set again, whatever applied holds: a resolve replaces the vertex shader, the
	// viewport and the state, and the layer's own draws set theirs.
	bool pipeline_dirty;
	AppliedState applied;
	// Only the viewport and scissor may have changed, after vkCmdSetViewport or vkCmdSetScissor.
	bool viewport_dirty;
	VkViewport viewport;
	VkRect2D scissor;
	// And the raster, depth and stencil, and blend constants, after a command set the state they may take.
	bool dynamic_dirty;
	DynamicState dynamic;
	// User clip planes are on, as the last draw's pipeline set them; a target set turns them off.
	bool clip_planes_on;
	const RenderPass *render_pass;
	const Framebuffer *framebuffer;
	// The render area, which the pass clears, loads and stores alone.
	VkRect2D area;
	// Where the pass's colour targets went (place_colors): the framebuffer's, moved up from tile 0 to color_tile.
	uint32_t color_tile;
	XsdkColorTarget targets[V4X_MAX_COLOR_ATTACHMENTS];
	// The depth image's own clear covers all of it, past a smaller area, so it's drawn (clear_image_depth).
	bool draws_image_clear;
	// Where the pass's depth is, in queue->depths and in eDRAM (place_depth).
	uint32_t depth_part;
	uint32_t depth_tile;
	// What the pass's attachments clear to, in the command buffer's data.
	const PassClears *clears;
	// The pass clears its depth: its load op says so, or its image's vkCmdClearDepthStencilImage waits (Image).
	bool clears_depth;
	float clear_depth;
	uint32_t clear_stencil;
	VertexBinding bindings[V4X_MAX_VERTEX_BINDINGS];
	volatile const uint8_t *index_bytes;
	uint32_t index_address;
	bool index_32_bit;
	const DescriptorSet *sets[V4X_MAX_DESCRIPTOR_SETS];
	const uint32_t *dynamic_offsets[V4X_MAX_DESCRIPTOR_SETS];
	// Where each quad of the push constants is now: in a command buffer's data, where a push recorded it, or in push,
	// which takes pushes of part of a quad and a stage's quads from several pushes.
	const float *push_quads[PUSH_QUADS];
	float push[V4X_MAX_PUSH_CONSTANT_BYTES / 4];
	// What each stream and texture slot points at, so a draw points only what changed; zero where it isn't known.
	VertexBinding pointed_streams[XSDK_VERTEX_STREAMS];
	PointedTexture pointed_textures[V4X_TEXTURE_SLOTS];
	// The occlusion query open, Vulkan's one at a time: its slot's GPU address, 0 for none, and the visibility id its
	// draws go to now, from 0 (begin_query).
	uint32_t query_address;
	uint32_t visibility_id;
	// In a tiled pass, whose commands go into its recording (begin_tiled_pass).
	bool tiling;
	HeldConstants held;
} Replay;

// What render passes' begins did to eDRAM, for the tests; the queue's external synchronization guards it.
static V4xEdramCounts edram_counts;

// A block's registers on their way into the constants; the queue is externally synchronized, so one copy will do.
static float block[V4X_FLOAT_CONSTANTS * 4] __attribute__((aligned(16)));
// The values HeldConstants knows, by the same synchronization.
static float held_values[2][V4X_FLOAT_CONSTANTS * 4] __attribute__((aligned(16)));

// A register's four floats from anywhere 4-byte aligned, as bits, so values compare equal only when they're the same.
static inline vector unsigned int register_bits(const float *values)
{
	return (vector unsigned int)vec_perm(vec_ld(0, values), vec_ld(15, values), vec_lvsl(0, values));
}

// Whether count registers from first each hold their value already.
static inline bool holds(const Replay *replay, uint32_t stage, uint32_t first, const float *values, uint32_t count)
{
	for (uint32_t g = first / V4X_CONSTANT_GROUP; g <= (first + count - 1) / V4X_CONSTANT_GROUP; g++) {
		if (replay->held.loaded[stage][g])
			return false;
	}
	const uint8_t *const known = &replay->held.known[stage][first];
	const float *const held = &held_values[stage][4 * first];
	for (uint32_t r = 0; r < count; r++) {
		if (!known[r] || !vec_all_eq(register_bits(&values[4 * r]), (vector unsigned int)vec_ld(0, &held[4 * r])))
			return false;
	}
	return true;
}

// No group it touches holds what it loaded any more.
static __attribute__((noinline)) void set_constants(
	Replay *replay, uint32_t stage, uint32_t first, const float *values, uint32_t count)
{
	v4x_profile_lap(V4X_PROFILE_RESOURCES);
	if (stage == 0)
		xsdk_gpu_set_vertex_constants(first, values, count);
	else
		xsdk_gpu_set_pixel_constants(first, values, count);
	v4x_profile_lap(V4X_PROFILE_CONSTANTS);
	float *const held = &held_values[stage][4 * first];
	for (uint32_t r = 0; r < count; r++) {
		vec_st((vector float)register_bits(&values[4 * r]), 0, &held[4 * r]);
		replay->held.known[stage][first + r] = 1;
	}
	uint32_t *const loaded = replay->held.loaded[stage];
	for (uint32_t g = first / V4X_CONSTANT_GROUP; g <= (first + count - 1) / V4X_CONSTANT_GROUP; g++) {
		if (loaded[g])
			loaded[g] = 0;
	}
}

// Sets count registers from first unless each holds its value already.
static inline void write_constants(Replay *replay, bool vertex, uint32_t first, const float *values, uint32_t count)
{
	assert(count);
	const uint32_t stage = vertex ? 0 : 1;
	if (!holds(replay, stage, first, values, count))
		set_constants(replay, stage, first, values, count);
}

// Has the GPU load count registers from first, whole groups, from memory at address, unless each group holds that
// memory already: nothing the GPU runs writes memory, and what changes it between passes, the passes' begins forget.
static void load_constants(Replay *replay, bool vertex, uint32_t first, uint32_t address, uint32_t count)
{
	const uint32_t stage = vertex ? 0 : 1;
	uint32_t *const loaded = &replay->held.loaded[stage][first / V4X_CONSTANT_GROUP];
	const uint32_t groups = count / V4X_CONSTANT_GROUP;
	uint32_t same = 0;
	while (same < groups && loaded[same] == ((address + same * LOAD_ALIGNMENT_BYTES) | 1))
		same++;
	if (same == groups)
		return;
	v4x_profile_count(V4X_PROFILE_BLOCKS_LOADED, 1);
	v4x_profile_lap(V4X_PROFILE_RESOURCES);
	if (vertex)
		xsdk_gpu_load_vertex_constants(first, address, count);
	else
		xsdk_gpu_load_pixel_constants(first, address, count);
	v4x_profile_lap(V4X_PROFILE_CONSTANTS);
	for (uint32_t g = 0; g < groups; g++)
		loaded[g] = (address + g * LOAD_ALIGNMENT_BYTES) | 1;
}

// A register xsdk set itself, an instanced draw's group, holds what the replay doesn't know.
static void lose_constant(Replay *replay, uint32_t reg)
{
	replay->held.known[0][reg] = 0;
	replay->held.loaded[0][reg / V4X_CONSTANT_GROUP] = 0;
}

// The layer's own draws set constants of their own, and memory may change between passes.
static void forget_constants(Replay *replay)
{
	memset(&replay->held, 0, sizeof replay->held);
}

// A shader's literals, each run of them in registers one after another set as one, as xsdk writes whole groups.
static void write_literals(Replay *replay, const V4xShader *shader, bool vertex)
{
	v4x_profile_count(V4X_PROFILE_LITERALS, shader->literal_count);
	uint32_t i = 0;
	while (i < shader->literal_count) {
		const uint32_t first = shader->literals[i].reg;
		uint32_t count = 0;
		do {
			memcpy(&block[4 * count], shader->literals[i].values, sizeof shader->literals[i].values);
			count++;
			i++;
		} while (i < shader->literal_count && shader->literals[i].reg == first + count);
		write_constants(replay, vertex, first, block, count);
	}
}

// The first pixel whose centre a viewport edge at coordinate covers, or the one past the last.
static int32_t first_pixel(float coordinate)
{
	return (int32_t)ceilf(coordinate - 0.5f);
}

static int32_t larger(int32_t a, int32_t b)
{
	return a > b ? a : b;
}

static int32_t smaller(int32_t a, int32_t b)
{
	return a < b ? a : b;
}

// Whether a draw sets a state: xsdk's is unknown, or the value differs from what the replay last set, which then takes
// it. Values the same bit for bit set the same registers.
static bool changed(Replay *replay, void *applied, const void *value, size_t size_bytes)
{
	if (!replay->pipeline_dirty && !memcmp(applied, value, size_bytes))
		return false;
	memcpy(applied, value, size_bytes);
	return true;
}

// Vulkan's y points down and its pixel centres sit on halves; xsdk's viewport is y-up with centres on whole numbers.
// Vulkan clips to the viewport, and Xenos draws past it as far as the scissor (docs/SUPPORT.md, Pipelines), so the
// scissor stops at the viewport's pixels too.
static void apply_viewport(const Pipeline *pipeline, Replay *replay)
{
	const VkViewport *const v = pipeline->dynamic_viewport ? &replay->viewport : &pipeline->viewport;
	const VkRect2D *const s = pipeline->dynamic_scissor ? &replay->scissor : &pipeline->scissor;
	const bool viewport_changed = changed(replay, &replay->applied.viewport, v, sizeof *v);
	if (viewport_changed)
		xsdk_gpu_set_viewport(v->x - 0.5f, v->y + v->height - 0.5f, v->width, -v->height, v->minDepth, v->maxDepth);
	if (!changed(replay, &replay->applied.scissor, s, sizeof *s) && !viewport_changed)
		return;
	const int32_t left = larger(s->offset.x, first_pixel(v->x));
	const int32_t top = larger(s->offset.y, first_pixel(v->y));
	const int32_t right = smaller(s->offset.x + (int32_t)s->extent.width, first_pixel(v->x + v->width));
	const int32_t bottom = smaller(s->offset.y + (int32_t)s->extent.height, first_pixel(v->y + v->height));
	xsdk_gpu_set_scissor((uint32_t)left, (uint32_t)top, right > left ? (uint32_t)(right - left) : 0,
		bottom > top ? (uint32_t)(bottom - top) : 0);
}

// The state blocks dynamic state may change: the pipeline's own, or worked out with what the commands set. The blend
// constants aren't compared, as few pipelines take them.
static void apply_dynamic(const Pipeline *pipeline, Replay *replay)
{
	XsdkRasterState raster_scratch;
	XsdkDepthStencilState depth_stencil_scratch;
	const XsdkRasterState *const raster = v4x_pipeline_raster(pipeline, &replay->dynamic, &raster_scratch);
	if (changed(replay, &replay->applied.raster, raster, sizeof *raster))
		xsdk_gpu_set_raster(raster);
	const XsdkDepthStencilState *const depth_stencil =
		v4x_pipeline_depth_stencil(pipeline, &replay->dynamic, &depth_stencil_scratch);
	if (changed(replay, &replay->applied.depth_stencil, depth_stencil, sizeof *depth_stencil))
		xsdk_gpu_set_depth_stencil(depth_stencil);
	const float *const constants = v4x_pipeline_blend_constants(pipeline, &replay->dynamic);
	if (constants)
		xsdk_gpu_set_blend_constants(constants);
}

// Each pipeline has shaders of its own. A shader's literals stay in their registers while the pipelines drawing share
// that shader, as its blocks never reach them; another shader's may.
static __attribute__((noinline)) void apply_pipeline(const Pipeline *pipeline, Replay *replay)
{
	AppliedState *const applied = &replay->applied;
	v4x_profile_count(V4X_PROFILE_PIPELINES, 1);
	v4x_profile_count(V4X_PROFILE_PIPELINES_AGAIN, applied->pipeline == pipeline);
	applied->pipeline = pipeline;
	xsdk_gpu_set_shaders(&pipeline->vertex, &pipeline->pixel);
	if (changed(replay, &applied->vertex_literals, &pipeline->vertex_source, sizeof pipeline->vertex_source))
		write_literals(replay, pipeline->vertex_source, true);
	if (changed(replay, &applied->pixel_literals, &pipeline->pixel_source, sizeof pipeline->pixel_source))
		write_literals(replay, pipeline->pixel_source, false);
	apply_viewport(pipeline, replay);
	const uint32_t count = pipeline->blend_count;
	const bool count_changed = changed(replay, &applied->blend_count, &count, sizeof count);
	if (changed(replay, applied->blends, pipeline->blends, count * sizeof *pipeline->blends) || count_changed)
		xsdk_gpu_set_blends(pipeline->blends, count);
	apply_dynamic(pipeline, replay);
}

// Brings a quad of the push constants into the replay's copy, from where a push recorded it.
static void copy_push_quad(Replay *replay, uint32_t quad)
{
	float *const copy = &replay->push[4 * quad];
	if (replay->push_quads[quad] == copy)
		return;
	memcpy(copy, replay->push_quads[quad], 4 * sizeof(float));
	replay->push_quads[quad] = copy;
}

// A push of whole quads is read where it was recorded, so xsdk's loads don't wait on stores just made; any other is
// copied in over the quads it touches.
static void push_constants(Replay *replay, const uint8_t *bytes, uint32_t offset_bytes, uint32_t size_bytes)
{
	const uint32_t first = offset_bytes / 16;
	const uint32_t end = (offset_bytes + size_bytes + 15) / 16;
	if (offset_bytes % 16 == 0 && size_bytes % 16 == 0) {
		for (uint32_t q = first; q < end; q++)
			replay->push_quads[q] = (const float *)(bytes + (q - first) * 16);
		return;
	}
	for (uint32_t q = first; q < end; q++)
		copy_push_quad(replay, q);
	memcpy((uint8_t *)replay->push + offset_bytes, bytes, size_bytes);
}

// count quads of the push constants from first as one run: where they lie one after another, as one push recorded
// them, or else copied together.
static const float *push_run(Replay *replay, uint32_t first, uint32_t count)
{
	const uintptr_t run = (uintptr_t)replay->push_quads[first];
	uint32_t q = 1;
	while (q < count && (uintptr_t)replay->push_quads[first + q] == run + 16 * q)
		q++;
	if (q == count)
		return replay->push_quads[first];
	for (q = first; q < first + count; q++)
		copy_push_quad(replay, q);
	return &replay->push[4 * first];
}

// A uniform buffer's bytes as the block's registers, zero past the descriptor's range.
static void read_uniform_buffer(const Replay *replay, const V4xShaderResource *resource)
{
	const DescriptorSet *const set = replay->sets[resource->set];
	const Descriptor *const descriptor = &set->descriptors[resource->binding];
	const LayoutBinding *const binding = &set->layout->bindings[resource->binding];
	volatile const uint32_t *words = descriptor->buffer;
	if (binding->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)
		words += replay->dynamic_offsets[resource->set][binding->dynamic_index] / 4;
	const uint32_t wanted = resource->count * 4;
	const uint32_t present = descriptor->range_bytes / 4 < wanted ? descriptor->range_bytes / 4 : wanted;
	uint32_t i = 0;
	// Mapped memory is write-combined, so each read goes to memory: a quad at a time is a quarter of the reads.
	if (((uintptr_t)words & 15) == 0) {
		for (; i + 4 <= present; i += 4)
			vec_st(vec_ld(0, (const vector unsigned int *)(uintptr_t)(words + i)), 0, (vector unsigned int *)&block[i]);
	}
	for (; i < wanted; i++) {
		const uint32_t word = i < present ? words[i] : 0;
		memcpy(&block[i], &word, sizeof word);
	}
}

// The CPU's copy of a uniform block, read and written into its registers.
static void read_block(Replay *replay, const StageResource *stage_resource)
{
	v4x_profile_count(V4X_PROFILE_BLOCKS_READ, 1);
	v4x_profile_count(V4X_PROFILE_QUADS_READ, stage_resource->resource.count);
	read_uniform_buffer(replay, &stage_resource->resource);
	write_constants(
		replay, stage_resource->vertex, stage_resource->resource.first, block, stage_resource->resource.count);
}

// Each draw writes every block its shaders read into constants, and points their samplers' fetch constants.
// Has the GPU load a block that starts a group (pipeline.c, plan_group) straight from the buffer, when the buffer is
// aligned and covers it; the padding past the block takes whatever follows it, which nothing reads.
static bool load_uniform_buffer(Replay *replay, const V4xShaderResource *resource, bool vertex)
{
	assert(resource->first % V4X_CONSTANT_GROUP == 0);
	const DescriptorSet *const set = replay->sets[resource->set];
	const Descriptor *const descriptor = &set->descriptors[resource->binding];
	const LayoutBinding *const binding = &set->layout->bindings[resource->binding];
	uint32_t address = descriptor->buffer_address;
	if (binding->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)
		address += replay->dynamic_offsets[resource->set][binding->dynamic_index];
	if (address % LOAD_ALIGNMENT_BYTES || descriptor->range_bytes < resource->count * 16)
		return false;
	const uint32_t count = (resource->count + V4X_CONSTANT_GROUP - 1) / V4X_CONSTANT_GROUP * V4X_CONSTANT_GROUP;
	load_constants(replay, vertex, resource->first, address, count);
	return true;
}

// A clip plane's four floats from the push constants or uniform buffer the vertex shader reads it from, as bound now;
// past the descriptor's range they read 0, as the block's registers do.
static void read_plane(const Replay *replay, const V4xShaderResource *resource, uint32_t offset_bytes, float plane[4])
{
	if (resource->kind == V4X_RESOURCE_PUSH_CONSTANTS) {
		memcpy(plane, replay->push_quads[offset_bytes / 16], 4 * sizeof(float));
		return;
	}
	const DescriptorSet *const set = replay->sets[resource->set];
	const Descriptor *const descriptor = set ? &set->descriptors[resource->binding] : NULL;
	volatile const uint32_t *words = descriptor ? descriptor->buffer : NULL;
	const uint32_t present = descriptor ? descriptor->range_bytes / 4 : 0;
	if (descriptor && set->layout->bindings[resource->binding].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)
		words += replay->dynamic_offsets[resource->set][set->layout->bindings[resource->binding].dynamic_index] / 4;
	for (uint32_t c = 0; c < 4; c++) {
		const uint32_t at = offset_bytes / 4 + c;
		const uint32_t word = at < present ? words[at] : 0;
		memcpy(&plane[c], &word, sizeof word);
	}
}

// Xenos clips against the planes itself, so each draw of a pipeline with clip distances sets them from the values
// bound, which may have changed since; one without turns off what the last left on.
static void apply_clip_planes(const Pipeline *pipeline, Replay *replay)
{
	if (!pipeline->clip_plane_count && !replay->clip_planes_on)
		return;
	float planes[XSDK_CLIP_PLANES][4];
	for (uint32_t i = 0; i < pipeline->clip_plane_count; i++) {
		const ClipPlane *const clip = &pipeline->clip_planes[i];
		read_plane(replay, &pipeline->resources[clip->resource].resource, clip->offset_bytes, planes[clip->plane]);
	}
	xsdk_gpu_set_clip_planes(pipeline->clip_plane_mask, planes);
	replay->clip_planes_on = pipeline->clip_plane_count != 0;
}

// Points a slot at the texture and sampler unless it already is. A replay points every slot afresh, so each submission
// that samples an image marks it.
static void point_texture(Replay *replay, uint32_t slot, const Descriptor *descriptor)
{
	assert(slot < V4X_TEXTURE_SLOTS);
	PointedTexture *const pointed = &replay->pointed_textures[slot];
	if (pointed->texture == descriptor->texture && pointed->sampler == descriptor->sampler)
		return;
	v4x_profile_count(V4X_PROFILE_TEXTURES, 1);
	v4x_profile_pass_texture(descriptor->texture->address);
	xsdk_gpu_set_texture(slot, descriptor->texture, &descriptor->sampler->state);
	descriptor->image->used_serial = replay->serial;
	*pointed = (PointedTexture){ .texture = descriptor->texture, .sampler = descriptor->sampler };
}

// A loop's passes as the draw has its block: from the loop's start to the int at the resource's byte offset by its
// step, as xsdk works them out, 0 to 255; none where the block isn't bound or its range doesn't reach it.
static uint32_t loop_count(const Replay *replay, const V4xShaderResource *resource)
{
	int32_t count = 0;
	if (resource->kind == V4X_RESOURCE_PUSH_LOOP) {
		// An int's offset is a multiple of 4, so it lies in one quad.
		const uint8_t *const quad = (const uint8_t *)replay->push_quads[resource->first / 16];
		memcpy(&count, quad + resource->first % 16, sizeof count);
	} else {
		const DescriptorSet *const set = replay->sets[resource->set];
		const Descriptor *const descriptor = set ? &set->descriptors[resource->binding] : NULL;
		if (!descriptor || resource->first + sizeof count > descriptor->range_bytes)
			return 0;
		const LayoutBinding *const binding = &set->layout->bindings[resource->binding];
		uint32_t offset = resource->first;
		if (binding->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)
			offset += replay->dynamic_offsets[resource->set][binding->dynamic_index];
		count = (int32_t)descriptor->buffer[offset / 4];
	}
	return xsdk_xsc_loop_passes(resource->start, resource->step, count);
}

// xsdk rewrites every boolean and loop word together (xsdk:include/xsdk/gpu.h), so they're written only when one of
// the loop constants changes.
static void write_loops(VkQueue queue, const uint32_t *values)
{
	if (queue->loops_written && !memcmp(values, queue->loop_constants, sizeof queue->loop_constants))
		return;
	xsdk_gpu_set_loop_constants(0, values, XSDK_LOOP_CONSTANTS);
	memcpy(queue->loop_constants, values, sizeof queue->loop_constants);
	queue->loops_written = true;
}

// The loop constants a pipeline's hardware loops read, each from its count, or its fixed passes for loops whose count
// is data.
static __attribute__((noinline)) void apply_loops(const Pipeline *pipeline, const Replay *replay)
{
	uint32_t values[XSDK_LOOP_CONSTANTS];
	memcpy(values, replay->queue->loop_constants, sizeof values);
	for (uint32_t i = pipeline->plan[PLAN_LOOP]; i < pipeline->plan[PLAN_LOOP + 1]; i++) {
		const V4xShaderResource *const resource = &pipeline->resources[i].resource;
		const uint32_t passes =
			resource->kind == V4X_RESOURCE_FIXED_LOOP ? resource->first : loop_count(replay, resource);
		values[resource->count] = xsdk_gpu_loop_constant(passes, 0, 1);
	}
	write_loops(replay->queue, values);
}

// The draw plan's groups in turn (Pipeline, plan); what a set that isn't bound holds is left as it was.
static void apply_resources(const Pipeline *pipeline, Replay *replay)
{
	const StageResource *const resources = pipeline->resources;
	const uint16_t *const plan = pipeline->plan;
	if (plan[PLAN_LOOP] < plan[PLAN_LOOP + 1])
		apply_loops(pipeline, replay);
	for (uint32_t i = plan[PLAN_PUSH]; i < plan[PLAN_PUSH + 1]; i++) {
		const StageResource *const r = &resources[i];
		v4x_profile_count(V4X_PROFILE_QUADS_PUSHED, r->push_count);
		write_constants(replay, r->vertex, r->resource.first + r->push_first,
			push_run(replay, r->push_first, r->push_count), r->push_count);
	}
	for (uint32_t i = plan[PLAN_LOAD]; i < plan[PLAN_LOAD + 1]; i++) {
		const StageResource *const r = &resources[i];
		if (replay->sets[r->resource.set] && !load_uniform_buffer(replay, &r->resource, r->vertex))
			read_block(replay, r);
	}
	for (uint32_t i = plan[PLAN_READ]; i < plan[PLAN_READ + 1]; i++) {
		if (replay->sets[resources[i].resource.set])
			read_block(replay, &resources[i]);
	}
	for (uint32_t i = plan[PLAN_COMPARISON]; i < plan[PLAN_COMPARISON + 1]; i++) {
		const V4xShaderResource *const resource = &resources[i].resource;
		const DescriptorSet *const set = replay->sets[resource->set];
		if (set)
			write_constants(replay, resources[i].vertex, resource->first,
				set->descriptors[resource->binding].sampler->compare_weights, 1);
	}
	for (uint32_t i = plan[PLAN_TEXTURE]; i < plan[PLAN_TEXTURE + 1]; i++) {
		const V4xShaderResource *const resource = &resources[i].resource;
		const DescriptorSet *const set = replay->sets[resource->set];
		if (set)
			point_texture(replay, resource->first, &set->descriptors[resource->binding]);
	}
}

// Resolves clear eDRAM's depth and stencil to what xsdk_gpu_set_depth_clear last took.
static void set_depth_clear(VkQueue queue, float depth, uint32_t stencil)
{
	if (queue->depth_clear == depth && queue->stencil_clear == stencil)
		return;
	xsdk_gpu_set_depth_clear(depth, (uint8_t)stencil);
	queue->depth_clear = depth;
	queue->stencil_clear = stencil;
}

// The colour targets where place_colors put them, and depth where place_depth put it (docs/ROADMAP.md, milestones 4,
// 14 and 25), at the pass's samples.
static void set_target(const Replay *replay)
{
	const Framebuffer *const framebuffer = replay->framebuffer;
	xsdk_gpu_set_targets_samples(framebuffer->width, framebuffer->height, framebuffer->samples, replay->targets,
		replay->render_pass->color_count, replay->depth_tile);
}

// Colour target i alone where it sits, to draw an image back into.
static void set_one_target(const Replay *replay, uint32_t i)
{
	const Framebuffer *const framebuffer = replay->framebuffer;
	xsdk_gpu_set_targets_samples(
		framebuffer->width, framebuffer->height, framebuffer->samples, &replay->targets[i], 1, replay->depth_tile);
}

static VkRect2D whole(const Framebuffer *framebuffer)
{
	return (VkRect2D){ { 0, 0 }, { framebuffer->width, framebuffer->height } };
}

static bool contains(const VkRect2D *outer, const VkRect2D *inner)
{
	return inner->offset.x >= outer->offset.x && inner->offset.y >= outer->offset.y &&
		inner->offset.x + inner->extent.width <= outer->offset.x + outer->extent.width &&
		inner->offset.y + inner->extent.height <= outer->offset.y + outer->extent.height;
}

static bool whole_area(const Replay *replay)
{
	const VkRect2D all = whole(replay->framebuffer);
	return contains(&replay->area, &all);
}

// A channel of the clear as a rectangle's resolve takes it, rounded as a whole one rounds (xsdk:src/gpu_resolve.c).
static uint32_t unorm8(float value)
{
	const float clamped = value < 0.0f ? 0.0f : value > 1.0f ? 1.0f : value;
	return (uint32_t)(clamped * 255.0f + 0.5f);
}

// Copies eDRAM's colour target i in the area into its attachment, then clears what's asked there; the targets must be
// set again after. xsdk resolves a smaller area of target 0 alone, in 8_8_8_8, as vkCmdBeginRenderPass makes sure.
static void resolve(
	Image *attachment, uint32_t target, const Replay *replay, bool clear_color, bool clear_depth, const float rgba[4])
{
	const VkRect2D *const area = &replay->area;
	xsdk_gpu_set_resolve_clears(clear_color, clear_depth);
	if (whole_area(replay)) {
		xsdk_gpu_resolve_target(target, &attachment->texture, rgba);
	} else {
		assert(target == 0);
		const uint32_t argb = unorm8(rgba[3]) << 24 | unorm8(rgba[0]) << 16 | unorm8(rgba[1]) << 8 | unorm8(rgba[2]);
		xsdk_gpu_resolve_texture_rect(&attachment->texture, (uint32_t)area->offset.x, (uint32_t)area->offset.y,
			area->extent.width, area->extent.height, argb);
	}
	attachment->used_serial = replay->serial;
}

// Laid out alike: the same size and samples.
static bool same_size(const EdramPart *part, const Framebuffer *framebuffer)
{
	return part->width == framebuffer->width && part->height == framebuffer->height &&
		part->samples == framebuffer->samples;
}

static EdramPart cleared_color(const Replay *replay, uint32_t target, const float rgba[4], VkRect2D area)
{
	const Framebuffer *const framebuffer = replay->framebuffer;
	EdramPart part = { .contents = EDRAM_CLEARED,
		.width = framebuffer->width,
		.height = framebuffer->height,
		.samples = framebuffer->samples,
		.tile = replay->targets[target].tile,
		.format = replay->targets[target].format,
		.area = area };
	memcpy(part.rgba, rgba, sizeof part.rgba);
	return part;
}

static EdramPart cleared_depth(
	const Framebuffer *framebuffer, uint32_t tile, float depth, uint32_t stencil, VkRect2D area)
{
	return (EdramPart){ .contents = EDRAM_CLEARED,
		.width = framebuffer->width,
		.height = framebuffer->height,
		.samples = framebuffer->samples,
		.depth = depth,
		.stencil = stencil,
		.tile = tile,
		.area = area };
}

static EdramPart holding(Image *image, uint32_t tile, VkRect2D area)
{
	return (EdramPart){ .contents = EDRAM_IMAGE,
		.width = image->width,
		.height = image->height,
		.samples = image->samples,
		.image = image,
		.tile = tile,
		.area = area };
}

static EdramPart holding_color(const Replay *replay, uint32_t target, VkRect2D area)
{
	EdramPart part = holding(replay->framebuffer->attachments[target], replay->targets[target].tile, area);
	part.format = replay->targets[target].format;
	return part;
}

// What eDRAM holds where a colour target goes: what a pass left at that tile in that format, or nothing known, as
// anything else there may be part of another target.
static EdramPart held_part(VkQueue queue, const XsdkColorTarget *wanted)
{
	for (uint32_t i = 0; i < V4X_EDRAM_COLORS; i++) {
		const EdramPart *const part = &queue->colors[i];
		if (part->contents != EDRAM_UNKNOWN && part->tile == wanted->tile && part->format == wanted->format)
			return *part;
	}
	return (EdramPart){ .contents = EDRAM_UNKNOWN };
}

static EdramPart held_color(VkQueue queue, const Replay *replay, uint32_t target)
{
	return held_part(queue, &replay->targets[target]);
}

// Whether eDRAM's colour target i is what its load op wants over the area.
static bool color_ready(const EdramPart *color, const Replay *replay, uint32_t target)
{
	const Framebuffer *const framebuffer = replay->framebuffer;
	switch (replay->render_pass->load_ops[target]) {
	case VK_ATTACHMENT_LOAD_OP_CLEAR:
		return color->contents == EDRAM_CLEARED && same_size(color, framebuffer) &&
			!memcmp(color->rgba, replay->clears->colors[target], sizeof color->rgba) &&
			contains(&color->area, &replay->area);
	case VK_ATTACHMENT_LOAD_OP_LOAD:
		return color->contents == EDRAM_IMAGE && color->image == framebuffer->attachments[target] &&
			contains(&color->area, &replay->area);
	default:
		return true;
	}
}

static bool depth_ready(const EdramPart *depth, const Replay *replay)
{
	return depth->contents == EDRAM_CLEARED && same_size(depth, replay->framebuffer) &&
		depth->depth == replay->clear_depth && depth->stencil == replay->clear_stencil &&
		contains(&depth->area, &replay->area);
}

// Whether a depth eDRAM holds reaches into tiles first to first + tiles.
static bool part_overlaps(const EdramPart *part, uint32_t first, uint32_t tiles)
{
	return part->contents != EDRAM_UNKNOWN && part->tile < first + tiles &&
		first < part->tile + xsdk_gpu_target_sample_tiles(part->width, part->height, part->samples);
}

static bool ranges_overlap(uint32_t first, uint32_t tiles, uint32_t other_first, uint32_t other_tiles)
{
	return first < other_first + other_tiles && other_first < first + tiles;
}

// Whether tiles first to first + tiles miss the pass's colour and every depth image eDRAM holds.
static bool depth_tiles_free(VkQueue queue, uint32_t first, uint32_t tiles, uint32_t color_first, uint32_t color_tiles)
{
	if (ranges_overlap(first, tiles, color_first, color_tiles))
		return false;
	for (uint32_t i = 0; i < V4X_EDRAM_DEPTHS; i++) {
		if (queue->depths[i].contents == EDRAM_IMAGE && part_overlaps(&queue->depths[i], first, tiles))
			return false;
	}
	return true;
}

// Where a depth eDRAM doesn't hold goes: ending at the top, as milestone 4 placed every depth, or else just under a
// depth image eDRAM holds, so that image keeps its depth for a later pass to load; at the top all the same when
// neither fits.
static uint32_t new_depth_tile(VkQueue queue, uint32_t tiles, uint32_t color_first, uint32_t color_tiles)
{
	const uint32_t top = XSDK_EDRAM_TILES - tiles;
	if (depth_tiles_free(queue, top, tiles, color_first, color_tiles))
		return top;
	for (uint32_t i = 0; i < V4X_EDRAM_DEPTHS; i++) {
		const EdramPart *const part = &queue->depths[i];
		if (part->contents == EDRAM_IMAGE && part->tile >= tiles &&
			depth_tiles_free(queue, part->tile - tiles, tiles, color_first, color_tiles))
			return part->tile - tiles;
	}
	return top;
}

// The tiles a depth at the framebuffer's size takes.
static uint32_t depth_tiles(const Framebuffer *framebuffer)
{
	return xsdk_gpu_target_sample_tiles(framebuffer->width, framebuffer->height, framebuffer->samples);
}

// Where the pass's depth goes with its colour from color_first: where eDRAM holds its image's, or the clear the pass
// wants at its size, in part; else new tiles, part V4X_EDRAM_DEPTHS.
static uint32_t choose_depth(VkQueue queue, const Replay *replay, uint32_t color_first, uint32_t *part)
{
	const RenderPass *const render_pass = replay->render_pass;
	const Framebuffer *const framebuffer = replay->framebuffer;
	const uint32_t color_tiles = framebuffer->color_tiles;
	*part = V4X_EDRAM_DEPTHS;
	for (uint32_t i = 0; i < V4X_EDRAM_DEPTHS && render_pass->has_depth; i++) {
		const EdramPart *const depth = &queue->depths[i];
		// The pass's colour targets would draw over it.
		if (part_overlaps(depth, color_first, color_tiles))
			continue;
		// Another size's depth lies at another pitch, and may not fit where it is.
		if ((depth->contents == EDRAM_IMAGE && depth->image == framebuffer->depth && same_size(depth, framebuffer)) ||
			(*part == V4X_EDRAM_DEPTHS && replay->clears_depth && depth_ready(depth, replay)))
			*part = i;
	}
	if (*part < V4X_EDRAM_DEPTHS)
		return queue->depths[*part].tile;
	return new_depth_tile(queue, depth_tiles(framebuffer), color_first, render_pass->has_depth ? color_tiles : 0);
}

// Places the pass's depth as choose_depth says, its colour placed. Whatever depth the pass's colour or depth then
// reaches is lost, as colour drawn over it overwrites it.
static void place_depth(VkQueue queue, Replay *replay)
{
	const RenderPass *const render_pass = replay->render_pass;
	const Framebuffer *const framebuffer = replay->framebuffer;
	const uint32_t tiles = depth_tiles(framebuffer);
	uint32_t part;
	const uint32_t tile = choose_depth(queue, replay, replay->color_tile, &part);
	for (uint32_t i = 0; i < V4X_EDRAM_DEPTHS; i++) {
		if (i != part &&
			(part_overlaps(&queue->depths[i], replay->color_tile, framebuffer->color_tiles) ||
				(render_pass->has_depth && part_overlaps(&queue->depths[i], tile, tiles))))
			queue->depths[i] = (EdramPart){ .contents = EDRAM_UNKNOWN };
	}
	// A new depth takes a part eDRAM no longer holds, or else the last.
	for (uint32_t i = 0; i < V4X_EDRAM_DEPTHS && part == V4X_EDRAM_DEPTHS; i++) {
		if (queue->depths[i].contents == EDRAM_UNKNOWN)
			part = i;
	}
	if (part == V4X_EDRAM_DEPTHS)
		part = V4X_EDRAM_DEPTHS - 1;
	replay->depth_part = part;
	replay->depth_tile = render_pass->has_depth ? tile : XSDK_EDRAM_TILES - tiles;
}

// The tiles a colour part takes, at its format's size.
static uint32_t color_part_tiles(const EdramPart *part)
{
	return xsdk_gpu_color_target_sample_tiles(part->width, part->height, part->format, part->samples);
}

static bool color_overlaps(const EdramPart *part, uint32_t first, uint32_t tiles)
{
	return part->contents != EDRAM_UNKNOWN && ranges_overlap(part->tile, color_part_tiles(part), first, tiles);
}

// Whether a part kept for target i saves its begin's work: the clear it clears to, the image it loads, or its own
// image, whose tiles another framebuffer's parts then keep.
static bool part_serves(const EdramPart *part, const Replay *replay, uint32_t i)
{
	if (replay->render_pass->load_ops[i] == VK_ATTACHMENT_LOAD_OP_CLEAR)
		return part->contents == EDRAM_CLEARED && !memcmp(part->rgba, replay->clears->colors[i], sizeof part->rgba);
	return part->contents == EDRAM_IMAGE && part->image == replay->framebuffer->attachments[i];
}

// Whether tiles first to first + tiles hold no colour or depth eDRAM keeps.
static bool tiles_unkept(VkQueue queue, uint32_t first, uint32_t tiles)
{
	for (uint32_t i = 0; i < V4X_EDRAM_COLORS; i++) {
		if (color_overlaps(&queue->colors[i], first, tiles))
			return false;
	}
	for (uint32_t i = 0; i < V4X_EDRAM_DEPTHS; i++) {
		if (part_overlaps(&queue->depths[i], first, tiles))
			return false;
	}
	return true;
}

// The lower of best and first, if the colour fits from first below room without reaching anything eDRAM keeps.
static uint32_t lower_unkept(VkQueue queue, uint32_t best, uint32_t first, uint32_t tiles, uint32_t room)
{
	return first < best && first + tiles <= room && tiles_unkept(queue, first, tiles) ? first : best;
}

// Where the pass's colour starts: where eDRAM keeps a part that serves one of its targets; else the lowest tiles,
// from 0 or the end of a part kept, that reach nothing kept and leave a new depth room at the top; else tile 0.
static uint32_t color_tile(VkQueue queue, const Replay *replay)
{
	const Framebuffer *const framebuffer = replay->framebuffer;
	const uint32_t tiles = framebuffer->color_tiles;
	for (uint32_t t = 0; t < replay->render_pass->color_count; t++) {
		const XsdkColorTarget *const target = &framebuffer->targets[t];
		for (uint32_t i = 0; i < V4X_EDRAM_COLORS; i++) {
			const EdramPart *const part = &queue->colors[i];
			if (part->format == target->format && same_size(part, framebuffer) && part->tile >= target->tile &&
				part->tile - target->tile + tiles <= XSDK_EDRAM_TILES && part_serves(part, replay, t))
				return part->tile - target->tile;
		}
	}
	const uint32_t room = XSDK_EDRAM_TILES - (replay->render_pass->has_depth ? depth_tiles(framebuffer) : 0);
	uint32_t best = lower_unkept(queue, UINT32_MAX, 0, tiles, room);
	for (uint32_t i = 0; i < V4X_EDRAM_COLORS; i++) {
		const EdramPart *const part = &queue->colors[i];
		if (part->contents != EDRAM_UNKNOWN)
			best = lower_unkept(queue, best, part->tile + color_part_tiles(part), tiles, room);
	}
	for (uint32_t i = 0; i < V4X_EDRAM_DEPTHS; i++) {
		const EdramPart *const part = &queue->depths[i];
		if (part->contents != EDRAM_UNKNOWN)
			best = lower_unkept(queue, best,
				part->tile + xsdk_gpu_target_sample_tiles(part->width, part->height, part->samples), tiles, room);
	}
	return best == UINT32_MAX ? 0 : best;
}

// Places the pass's colour targets as one, the framebuffer's layout moved up to color_tile, so a pass going back to a
// framebuffer finds eDRAM still holding it (xenia:src/xenia/gpu/registers.h:742, a target's base is any tile); where
// its depth would land on them, from tile 0, where it never does.
static void place_colors(VkQueue queue, Replay *replay)
{
	const Framebuffer *const framebuffer = replay->framebuffer;
	uint32_t first = color_tile(queue, replay);
	uint32_t part;
	const uint32_t depth = choose_depth(queue, replay, first, &part);
	if (replay->render_pass->has_depth &&
		ranges_overlap(depth, depth_tiles(framebuffer), first, framebuffer->color_tiles))
		first = 0;
	replay->color_tile = first;
	for (uint32_t i = 0; i < replay->render_pass->color_count; i++)
		replay->targets[i] =
			(XsdkColorTarget){ .format = framebuffer->targets[i].format, .tile = first + framebuffer->targets[i].tile };
}

// A colour part's contents eDRAM holds newer than its image, a pass's resolve put off, resolved into the image; the
// targets must be set again after.
static void resolve_part(EdramPart *part, uint32_t serial)
{
	static const float none[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	const XsdkColorTarget target = { .format = part->format, .tile = part->tile };
	const uint32_t depth_tile =
		XSDK_EDRAM_TILES - xsdk_gpu_target_sample_tiles(part->width, part->height, part->samples);
	xsdk_gpu_set_targets_samples(part->width, part->height, part->samples, &target, 1, depth_tile);
	xsdk_gpu_set_resolve_clears(false, false);
	xsdk_gpu_resolve_target(0, &part->image->texture, none);
	part->image->used_serial = serial;
	part->unresolved = false;
	edram_counts.late_resolves++;
}

// A colour part eDRAM is about to lose, resolved first if its resolve was put off; the targets must be set again after.
static void lose_part(EdramPart *part, uint32_t serial)
{
	if (part->unresolved)
		resolve_part(part, serial);
	*part = (EdramPart){ .contents = EDRAM_UNKNOWN };
}

static void lose_parts(VkQueue queue, uint32_t serial)
{
	for (uint32_t i = 0; i < V4X_EDRAM_COLORS; i++)
		lose_part(&queue->colors[i], serial);
}

// Whether the pass draws or resolves into an image: one of its colour attachments or their resolve attachments.
static bool pass_writes(const Replay *replay, const Image *image)
{
	for (uint32_t i = 0; i < replay->render_pass->color_count; i++) {
		if (replay->framebuffer->attachments[i] == image || replay->framebuffer->resolves[i] == image)
			return true;
	}
	return false;
}

// Whether a part is one the pass keeps as its own: its target i's image where it placed target i.
static bool own_part(const EdramPart *part, const Replay *replay)
{
	for (uint32_t i = 0; i < replay->render_pass->color_count; i++) {
		if (part->contents == EDRAM_IMAGE && part->image == replay->framebuffer->attachments[i] &&
			part->tile == replay->targets[i].tile && part->format == replay->targets[i].format)
			return true;
	}
	return false;
}

// The colour parts the pass's colour targets or depth reach are lost, as it draws over them, and so are those of the
// images it writes, which it holds afresh where it placed them; each resolved first if its resolve was put off, but
// for the pass's own, which begin_render_pass keeps.
static void forget_colors(VkQueue queue, const Replay *replay)
{
	const Framebuffer *const framebuffer = replay->framebuffer;
	const bool has_depth = replay->render_pass->has_depth;
	for (uint32_t i = 0; i < V4X_EDRAM_COLORS; i++) {
		EdramPart *const part = &queue->colors[i];
		if (!color_overlaps(part, replay->color_tile, framebuffer->color_tiles) &&
			!(has_depth && color_overlaps(part, replay->depth_tile, depth_tiles(framebuffer))) &&
			!(part->contents == EDRAM_IMAGE && pass_writes(replay, part->image)))
			continue;
		if (own_part(part, replay))
			*part = (EdramPart){ .contents = EDRAM_UNKNOWN };
		else
			lose_part(part, replay->serial);
	}
}

// The pass's parts first, target i's at i for its end; then the others kept, newest first, as many as fit, those that
// don't resolved if their resolves were put off. Returns whether one was, so the targets must be set again.
static bool keep_colors(VkQueue queue, const EdramPart *parts, uint32_t count, uint32_t serial)
{
	EdramPart kept[V4X_EDRAM_COLORS];
	uint32_t n = 0;
	bool resolved = false;
	for (; n < count; n++)
		kept[n] = parts[n];
	for (uint32_t i = 0; i < V4X_EDRAM_COLORS; i++) {
		EdramPart *const part = &queue->colors[i];
		if (part->contents == EDRAM_UNKNOWN)
			continue;
		if (n < V4X_EDRAM_COLORS) {
			kept[n++] = *part;
		} else {
			resolved = resolved || part->unresolved;
			lose_part(part, serial);
		}
	}
	for (; n < V4X_EDRAM_COLORS; n++)
		kept[n] = (EdramPart){ .contents = EDRAM_UNKNOWN };
	memcpy(queue->colors, kept, sizeof kept);
	return resolved;
}

// Depth eDRAM lost, which its image's texture doesn't hold either: its contents are undefined.
static void depth_undefined(void)
{
	static bool logged;
	if (!logged)
		xsdk_log_write("vulkan4xenon: a depth attachment was loaded after eDRAM lost it; its contents are undefined");
	logged = true;
}

// Whether eDRAM holds the pass's depth image's depth where the pass's depth goes.
static bool depth_kept(VkQueue queue, const Replay *replay)
{
	const EdramPart *const part = &queue->depths[replay->depth_part];
	return part->contents == EDRAM_IMAGE && part->image == replay->framebuffer->depth;
}

// A pass loading depth eDRAM lost draws it back from its image's texture, where the texture holds it, without its
// stencil, as Xenos exports none from a pixel shader; otherwise its contents are undefined.
static void load_depth(VkQueue queue, Replay *replay)
{
	static bool stencil_logged;
	const Framebuffer *const framebuffer = replay->framebuffer;
	Image *const depth = framebuffer->depth;
	if (depth_kept(queue, replay))
		return;
	if (!depth->is_sampled_depth || !depth->depth_in_texture) {
		depth_undefined();
		return;
	}
	if (!stencil_logged)
		xsdk_log_write("vulkan4xenon: depth drawn back from its texture comes back without its stencil");
	stencil_logged = true;
	v4x_blit_draw_depth(
		&queue->blit, &depth->texture, framebuffer->width, framebuffer->height, replay->render_pass->color_count);
	depth->used_serial = replay->serial;
	queue->depths[replay->depth_part] = holding(depth, replay->depth_tile, whole(framebuffer));
}

// vkCmdClearDepthStencilImage clears all of the image, past the pass's area, which a resolve would copy past too.
static void clear_image_depth(VkQueue queue, const Replay *replay, EdramPart *depth)
{
	const Framebuffer *const framebuffer = replay->framebuffer;
	const Image *const image = framebuffer->depth;
	const ClearRect clear = { .rect = whole(framebuffer),
		.depth = image->pending_depth,
		.stencil = image->pending_stencil,
		.clears_depth = true,
		.clears_stencil = true };
	v4x_blit_clear(&queue->blit, &clear, replay->render_pass->color_count, framebuffer->width, framebuffer->height);
	*depth = cleared_depth(
		framebuffer, replay->depth_tile, image->pending_depth, image->pending_stencil, whole(framebuffer));
}

// A pass that clears depth and loads stencil, or the reverse, clears its part over the area after the load, the other's
// writes off, as vkCmdClearAttachments clears depth or stencil alone (blit.c, v4x_blit_clear).
static void clear_depth_part(VkQueue queue, const Replay *replay)
{
	const RenderPass *const render_pass = replay->render_pass;
	if (!render_pass->clears_depth_alone && !render_pass->clears_stencil_alone)
		return;
	const ClearRect clear = { .rect = replay->area,
		.depth = replay->clears->depth,
		.stencil = replay->clears->stencil,
		.clears_depth = render_pass->clears_depth_alone,
		.clears_stencil = render_pass->clears_stencil_alone };
	v4x_blit_clear(
		&queue->blit, &clear, render_pass->color_count, replay->framebuffer->width, replay->framebuffer->height);
}

// A load draws each image back over the area unless eDRAM holds it there, into its target alone where there are
// several.
static void draw_back(VkQueue queue, const Replay *replay, EdramPart *colors)
{
	const RenderPass *const render_pass = replay->render_pass;
	const Framebuffer *const framebuffer = replay->framebuffer;
	bool drawn = false;
	for (uint32_t i = 0; i < render_pass->color_count; i++) {
		if (render_pass->load_ops[i] != VK_ATTACHMENT_LOAD_OP_LOAD || color_ready(&colors[i], replay, i))
			continue;
		// Its resolve was put off only for a whole pass, whose area holds any load's.
		assert(!colors[i].unresolved);
		if (render_pass->color_count > 1)
			set_one_target(replay, i);
		v4x_profile_pass_event(V4X_PROFILE_DRAWN_BACK);
		edram_counts.drawn_back++;
		v4x_blit_draw(&queue->blit, &framebuffer->attachments[i]->texture, framebuffer->width, framebuffer->height,
			&replay->area, 0, 1);
		framebuffer->attachments[i]->used_serial = replay->serial;
		colors[i] = holding_color(replay, i, replay->area);
		drawn = true;
	}
	if (drawn && render_pass->color_count > 1)
		set_target(replay);
}

// A clear needs eDRAM at the clear values over the area, which a resolve of the area into the attachment sets, copying
// junk the pass overwrites, or the image itself after a load; depth clears with the first resolve, or the first
// target's if no colour clears.
static void clear_targets(VkQueue queue, const Replay *replay, EdramPart *colors)
{
	const RenderPass *const render_pass = replay->render_pass;
	const Framebuffer *const framebuffer = replay->framebuffer;
	EdramPart *const depth = &queue->depths[replay->depth_part];
	const bool clears_depth = replay->clears_depth && !depth_ready(depth, replay);
	bool depth_left = clears_depth;
	bool resolved = false;
	if (clears_depth)
		set_depth_clear(queue, replay->clear_depth, replay->clear_stencil);
	for (uint32_t i = 0; i < render_pass->color_count; i++) {
		if (color_ready(&colors[i], replay, i))
			continue;
		v4x_profile_pass_event(V4X_PROFILE_CLEAR_RESOLVE);
		edram_counts.clear_resolves++;
		resolve(framebuffer->attachments[i], i, replay, true, depth_left, replay->clears->colors[i]);
		colors[i] = cleared_color(replay, i, replay->clears->colors[i], replay->area);
		depth_left = false;
		resolved = true;
	}
	if (depth_left) {
		v4x_profile_pass_event(V4X_PROFILE_CLEAR_RESOLVE);
		edram_counts.clear_resolves++;
		resolve(framebuffer->attachments[0], 0, replay, false, true, replay->clears->colors[0]);
	}
	if (resolved || depth_left)
		set_target(replay);
	if (clears_depth)
		*depth =
			cleared_depth(framebuffer, replay->depth_tile, replay->clear_depth, replay->clear_stencil, replay->area);
}

static void begin_render_pass(VkQueue queue, Replay *replay)
{
	const RenderPass *const render_pass = replay->render_pass;
	v4x_profile_pass_mark(true);
	place_colors(queue, replay);
	place_depth(queue, replay);
	EdramPart colors[V4X_MAX_COLOR_ATTACHMENTS];
	for (uint32_t i = 0; i < render_pass->color_count; i++) {
		colors[i] = held_color(queue, replay, i);
		if (colors[i].contents == EDRAM_IMAGE && colors[i].image != replay->framebuffer->attachments[i])
			colors[i] = (EdramPart){ .contents = EDRAM_UNKNOWN };
	}
	forget_colors(queue, replay);
	v4x_profile_pass_lap(V4X_PROFILE_PASS_PLACE);
	set_target(replay);
	v4x_profile_pass_lap(V4X_PROFILE_PASS_TARGET);
	if (render_pass->has_depth && render_pass->loads_depth && !replay->clears_depth && !replay->draws_image_clear)
		load_depth(queue, replay);
	if (replay->draws_image_clear)
		clear_image_depth(queue, replay, &queue->depths[replay->depth_part]);
	draw_back(queue, replay, colors);
	clear_targets(queue, replay, colors);
	clear_depth_part(queue, replay);
	v4x_profile_pass_lap(V4X_PROFILE_PASS_FILL);
	if (keep_colors(queue, colors, render_pass->color_count, replay->serial))
		set_target(replay);
	replay->pipeline_dirty = true;
	forget_constants(replay);
	replay->clip_planes_on = false;
	// Drawing an image back and resolves point streams and slots of their own.
	memset(replay->pointed_streams, 0, sizeof replay->pointed_streams);
	memset(replay->pointed_textures, 0, sizeof replay->pointed_textures);
	v4x_profile_pass_lap(V4X_PROFILE_PASS_KEEP);
}

// The resolve clears target i over the area as the next pass in the command buffer clears the target at its tile, in
// its format, at this size and within this area, and keeps it otherwise; the last pass clears to its own colour, so the
// next frame finds it ready.
static bool end_color_clear(const Replay *replay, uint32_t target, const Command *next, const PassClears *next_clears,
	const VkRect2D *next_area, const float **rgba)
{
	*rgba = replay->clears->colors[target];
	if (!next)
		return replay->render_pass->load_ops[target] == VK_ATTACHMENT_LOAD_OP_CLEAR;
	const RenderPass *const pass = next->begin.render_pass;
	const Framebuffer *const framebuffer = next->begin.framebuffer;
	const XsdkColorTarget *const own = &replay->framebuffer->targets[target];
	if (framebuffer->width != replay->framebuffer->width || framebuffer->height != replay->framebuffer->height ||
		framebuffer->samples != replay->framebuffer->samples || !contains(&replay->area, next_area))
		return false;
	for (uint32_t i = 0; i < pass->color_count; i++) {
		if (framebuffer->targets[i].tile != own->tile || framebuffer->targets[i].format != own->format)
			continue;
		*rgba = next_clears->colors[i];
		return pass->load_ops[i] == VK_ATTACHMENT_LOAD_OP_CLEAR;
	}
	return false;
}

// Whether a barrier after index, before the next pass, leaves the depth image to be read (resolve_depth_to_read), which
// takes it from eDRAM.
static bool barrier_reads_depth(VkCommandBuffer buffer, uint32_t index, const Image *depth)
{
	for (uint32_t c = index + 1; c < buffer->count && buffer->commands[c].type != COMMAND_BEGIN_RENDER_PASS; c++) {
		if (buffer->commands[c].type == COMMAND_RESOLVE_DEPTH && buffer->commands[c].depth_to_read == depth)
			return true;
	}
	return false;
}

// The same for depth, over the same area alone, as eDRAM holds a depth image's depth around a pass's area; a pass
// without depth never clears it, as a later pass may load an earlier one's, and nor does one whose depth a barrier
// after it leaves to be read.
static bool end_depth_clear(VkCommandBuffer buffer, uint32_t index, const Replay *replay, const Command *next,
	const PassClears *next_clears, const VkRect2D *next_area, float *depth, uint32_t *stencil)
{
	if (!replay->render_pass->has_depth || barrier_reads_depth(buffer, index, replay->framebuffer->depth))
		return false;
	if (!next) {
		*depth = replay->clear_depth;
		*stencil = replay->clear_stencil;
		return replay->render_pass->clears_depth;
	}
	const Framebuffer *const framebuffer = next->begin.framebuffer;
	*depth = next_clears->depth;
	*stencil = next_clears->stencil;
	return next->begin.render_pass->clears_depth && framebuffer->width == replay->framebuffer->width &&
		framebuffer->height == replay->framebuffer->height && framebuffer->samples == replay->framebuffer->samples &&
		contains(&replay->area, next_area) && contains(next_area, &replay->area);
}

// A sampled depth attachment the pass leaves to be read goes into its texture first, clearing nothing, so the colour's
// resolve clears as it would; so does a vkCmdResolveImage's destination, sample 0 at 2 and 4 samples.
static void resolve_depth(Image *depth, uint32_t serial)
{
	v4x_profile_pass_event(V4X_PROFILE_END_RESOLVE);
	xsdk_gpu_set_resolve_clears(false, false);
	xsdk_gpu_resolve_depth_texture(&depth->texture);
	depth->used_serial = serial;
	depth->depth_in_texture = true;
}

// A barrier leaving a sampled depth image to be read, which a pass left as an attachment: its depth goes into its
// texture from where eDRAM holds it, as at a pass's end, the targets set over it there. Depth eDRAM no longer holds is
// undefined (docs/SUPPORT.md, Render passes), so the texture keeps what it held.
static void resolve_depth_to_read(VkQueue queue, Replay *replay, Image *image)
{
	for (uint32_t i = 0; i < V4X_EDRAM_DEPTHS; i++) {
		const EdramPart *const part = &queue->depths[i];
		if (part->contents != EDRAM_IMAGE || part->image != image)
			continue;
		// A colour target as a resolve needs one set; it copies depth alone and clears nothing.
		const XsdkColorTarget target = { .format = XSDK_TARGET_8_8_8_8, .tile = 0 };
		xsdk_gpu_set_targets_samples(part->width, part->height, part->samples, &target, 1, part->tile);
		// The target set turned the clip planes off.
		replay->clip_planes_on = false;
		resolve_depth(image, replay->serial);
		return;
	}
}

// Where eDRAM holds an image once a rectangle of it is resolved: where it held it, if over the rectangle, else there.
static VkRect2D stored_area(const EdramPart *color, const Image *image, const VkRect2D *rect)
{
	const bool held = color->contents == EDRAM_IMAGE && color->image == image && contains(&color->area, rect);
	return held ? color->area : *rect;
}

// Whether a pass draws into the image as a colour attachment, so its own resolve may wait for it; one that resolves
// into it or takes it as depth reads or writes its memory first.
static bool pass_draws_into(const Command *begin, const Image *image, bool *touches)
{
	const Framebuffer *const framebuffer = begin->begin.framebuffer;
	*touches = framebuffer->depth == image;
	for (uint32_t i = 0; i < begin->begin.render_pass->color_count; i++) {
		*touches = *touches || framebuffer->resolves[i] == image;
		if (framebuffer->attachments[i] == image)
			return true;
	}
	return false;
}

// Whether a draw with these sets bound may sample the image, through any combined image sampler viewing it.
static bool sets_view(const DescriptorSet *const *sets, const Image *image)
{
	for (uint32_t s = 0; s < V4X_MAX_DESCRIPTOR_SETS; s++) {
		for (uint32_t b = 0; sets[s] && b < V4X_MAX_DESCRIPTOR_BINDINGS; b++) {
			if (sets[s]->layout->bindings[b].type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER &&
				sets[s]->descriptors[b].image == image)
				return true;
		}
	}
	return false;
}

// Whether an image a whole pass stored can stay in eDRAM unresolved: within the scan's reach after the pass's end, a
// pass draws into it again before any draw may sample it or a command but those below runs; replay is in order, as
// vkCmdPipelineBarrier records nothing. The rest of the command buffer may read it, so its end resolves what's left.
static bool resolve_can_wait(VkCommandBuffer buffer, uint32_t end, const Replay *replay, const Image *image)
{
	const DescriptorSet *sets[V4X_MAX_DESCRIPTOR_SETS];
	memcpy(sets, replay->sets, sizeof sets);
	const uint32_t last = buffer->count - end > RESOLVE_SCAN_COMMANDS ? end + RESOLVE_SCAN_COMMANDS : buffer->count;
	for (uint32_t c = end + 1; c < last; c++) {
		const Command *const command = &buffer->commands[c];
		bool touches = false;
		switch (command->type) {
		case COMMAND_BEGIN_RENDER_PASS:
			if (pass_draws_into(command, image, &touches))
				return true;
			if (touches)
				return false;
			break;
		case COMMAND_BIND_DESCRIPTOR_SET:
			sets[command->descriptor_set.index] = command->descriptor_set.set;
			break;
		case COMMAND_DRAW:
		case COMMAND_DRAW_INDEXED:
		case COMMAND_DRAW_INDIRECT:
		case COMMAND_DRAW_INDEXED_INDIRECT:
			if (sets_view(sets, image))
				return false;
			break;
		case COMMAND_END_RENDER_PASS:
		case COMMAND_BIND_PIPELINE:
		case COMMAND_BIND_VERTEX_BUFFER:
		case COMMAND_BIND_INDEX_BUFFER:
		case COMMAND_PUSH_CONSTANTS:
		case COMMAND_SET_VIEWPORT:
		case COMMAND_SET_SCISSOR:
		case COMMAND_SET_STENCIL:
		case COMMAND_SET_DEPTH_BIAS:
		case COMMAND_SET_BLEND_CONSTANTS:
		case COMMAND_CLEAR_ATTACHMENTS:
		case COMMAND_COPY_BUFFER:
		case COMMAND_UPDATE_BUFFER:
		case COMMAND_FILL_BUFFER:
		case COMMAND_BEGIN_QUERY:
		case COMMAND_END_QUERY:
		case COMMAND_WRITE_TIMESTAMP:
		// A depth image's resolve reads only depth.
		case COMMAND_RESOLVE_DEPTH:
			break;
		// Copies, blits, image clears, events and secondary command buffers may read it.
		default:
			return false;
		}
	}
	return false;
}

// Whether target i's resolve can wait: a whole pass at one sample, of its image's size, stored with nothing cleared, as
// resolve_part resolves it.
static bool put_off(VkCommandBuffer buffer, uint32_t index, const Replay *replay, uint32_t i)
{
	const Framebuffer *const framebuffer = replay->framebuffer;
	const Image *const image = framebuffer->attachments[i];
	return whole_area(replay) && framebuffer->samples == 1 && image->width == framebuffer->width &&
		image->height == framebuffer->height && !framebuffer->resolves[i] &&
		resolve_can_wait(buffer, index, replay, image);
}

// Each stored target's area is resolved into its attachment, the first of them clearing depth for the next pass too, or
// left unresolved where nothing reads it before its next pass (put_off); a sampled depth image takes the whole of
// eDRAM's depth, which holds it all. A multisampled target's average goes into its resolve attachment first, clearing
// nothing if its own image takes it too.
static void end_render_pass(VkQueue queue, VkCommandBuffer buffer, uint32_t index, Replay *replay,
	Image *resolved_depth, const Command *next, const PassClears *next_clears, const VkRect2D *next_area)
{
	const RenderPass *const render_pass = replay->render_pass;
	const Framebuffer *const framebuffer = replay->framebuffer;
	EdramPart *const depth_part = &queue->depths[replay->depth_part];
	v4x_profile_pass_mark(false);
	if (render_pass->has_depth)
		*depth_part = holding(framebuffer->depth, replay->depth_tile, whole(framebuffer));
	if (render_pass->has_depth && render_pass->leaves_depth_to_read && framebuffer->depth->is_sampled_depth)
		resolve_depth(framebuffer->depth, replay->serial);
	else if (render_pass->has_depth)
		framebuffer->depth->depth_in_texture = false;
	if (resolved_depth)
		resolve_depth(resolved_depth, replay->serial);
	float depth = 0.0f;
	uint32_t stencil = 0;
	bool clear_depth = end_depth_clear(buffer, index, replay, next, next_clears, next_area, &depth, &stencil);
	for (uint32_t i = 0; i < render_pass->color_count; i++) {
		Image *const resolved = framebuffer->resolves[i];
		const bool stores = render_pass->store_ops[i] == VK_ATTACHMENT_STORE_OP_STORE;
		// What a whole pass left unresolved goes in first, as a pass of a smaller area keeps the image around it.
		const bool whole_put_off = queue->colors[i].unresolved && (!stores || !whole_area(replay));
		if (whole_put_off)
			resolve_part(&queue->colors[i], replay->serial);
		if (!stores && !resolved) {
			queue->colors[i] = (EdramPart){ .contents = EDRAM_UNKNOWN };
			continue;
		}
		if (whole_put_off)
			set_target(replay);
		v4x_profile_pass_lap(V4X_PROFILE_PASS_REST);
		const float *rgba;
		const bool clear_color = end_color_clear(replay, i, next, next_clears, next_area, &rgba);
		if (clear_depth)
			set_depth_clear(queue, depth, stencil);
		const VkRect2D stored = stored_area(&queue->colors[i], framebuffer->attachments[i], &replay->area);
		const bool waits = stores && !clear_color && !clear_depth && put_off(buffer, index, replay, i);
		v4x_profile_pass_lap(V4X_PROFILE_PASS_DECIDE);
		if (resolved)
			resolve(resolved, i, replay, clear_color && !stores, clear_depth && !stores, rgba);
		if (stores && !waits)
			resolve(framebuffer->attachments[i], i, replay, clear_color, clear_depth, rgba);
		v4x_profile_pass_lap(V4X_PROFILE_PASS_RESOLVE);
		if (resolved || !waits)
			v4x_profile_pass_event(V4X_PROFILE_END_RESOLVE);
		edram_counts.resolves_put_off += waits;
		queue->colors[i] =
			clear_color ? cleared_color(replay, i, rgba, replay->area) : holding_color(replay, i, stored);
		queue->colors[i].unresolved = waits;
		if (clear_depth)
			*depth_part = cleared_depth(framebuffer, replay->depth_tile, depth, stencil, replay->area);
		clear_depth = false;
		v4x_profile_pass_lap(V4X_PROFILE_PASS_REST);
	}
}

// Where a tiled pass keeps a whole depth: ending at eDRAM's top (render_pass.c, tile_targets).
static uint32_t top_depth_tile(const Framebuffer *framebuffer)
{
	return XSDK_EDRAM_TILES -
		xsdk_gpu_target_sample_tiles(framebuffer->width, framebuffer->height, framebuffer->samples);
}

// A tiled pass's bands reach every tile but its whole depth's, so eDRAM keeps the depth part holding the pass's own
// depth there, or the clear it wants, as part 0, and loses every other part and the colour targets.
static void keep_tiled_depth(VkQueue queue, Replay *replay)
{
	const Framebuffer *const framebuffer = replay->framebuffer;
	const uint32_t tile = top_depth_tile(framebuffer);
	EdramPart kept = { .contents = EDRAM_UNKNOWN };
	for (uint32_t i = 0; i < V4X_EDRAM_DEPTHS && framebuffer->tiling.depth_whole; i++) {
		const EdramPart *const depth = &queue->depths[i];
		if (depth->tile == tile &&
			((depth->contents == EDRAM_IMAGE && depth->image == framebuffer->depth && same_size(depth, framebuffer)) ||
				(replay->clears_depth && depth_ready(depth, replay))))
			kept = *depth;
	}
	for (uint32_t i = 0; i < V4X_EDRAM_DEPTHS; i++)
		queue->depths[i] = i ? (EdramPart){ .contents = EDRAM_UNKNOWN } : kept;
	lose_parts(queue, replay->serial);
	replay->depth_part = 0;
	replay->depth_tile = tile;
}

// Whether the depth image's texture takes the pass's depth a band at a time: in bands, stored and sampled; whole, left
// to be read, as an untiled pass leaves it.
static bool resolves_depth(const RenderPass *render_pass, const Framebuffer *framebuffer)
{
	if (!render_pass->has_depth || !framebuffer->depth->is_sampled_depth)
		return false;
	return framebuffer->tiling.depth_whole ? render_pass->leaves_depth_to_read : render_pass->stores_depth;
}

// Depth in bands that loads comes back from its image's texture, which the last pass to store it filled.
static bool draws_depth_back(const Replay *replay)
{
	const RenderPass *const render_pass = replay->render_pass;
	return render_pass->has_depth && !replay->framebuffer->tiling.depth_whole && render_pass->loads_depth &&
		!replay->clears_depth;
}

// Resolves never clear a whole depth, so one eDRAM doesn't hold cleared is drawn; one in bands is cleared with band 0's
// clear by the last resolve that isn't drawn back, or drawn if every resolve is.
static bool draws_depth_clear(const Replay *replay)
{
	const RenderPass *const render_pass = replay->render_pass;
	const Framebuffer *const framebuffer = replay->framebuffer;
	if (!render_pass->has_depth || !replay->clears_depth)
		return false;
	if (framebuffer->tiling.depth_whole)
		return !depth_ready(&replay->queue->depths[0], replay);
	bool resolved = resolves_depth(render_pass, framebuffer);
	for (uint32_t i = 0; i < render_pass->color_count; i++)
		resolved = resolved || render_pass->load_ops[i] != VK_ATTACHMENT_LOAD_OP_LOAD;
	return !resolved;
}

// Into the recording first, so each band draws its own rows: the depth clear no resolve makes, depth drawn back, and
// each colour attachment that loads, drawn into its target alone by the write masks.
static void load_tiles(VkQueue queue, const Replay *replay)
{
	static bool stencil_logged;
	const RenderPass *const render_pass = replay->render_pass;
	const Framebuffer *const framebuffer = replay->framebuffer;
	const uint32_t count = render_pass->color_count;
	if (draws_depth_clear(replay)) {
		const ClearRect clear = { .rect = whole(framebuffer),
			.depth = replay->clear_depth,
			.stencil = replay->clear_stencil,
			.clears_depth = true,
			.clears_stencil = true };
		v4x_blit_clear(&queue->blit, &clear, count, framebuffer->width, framebuffer->height);
	}
	if (draws_depth_back(replay)) {
		if (!stencil_logged)
			xsdk_log_write("vulkan4xenon: depth past eDRAM in bands comes back without its stencil");
		stencil_logged = true;
		v4x_blit_draw_depth(&queue->blit, &framebuffer->depth->texture, framebuffer->width, framebuffer->height, count);
		framebuffer->depth->used_serial = replay->serial;
	} else if (render_pass->has_depth && render_pass->loads_depth && !replay->clears_depth &&
		!depth_kept(queue, replay)) {
		depth_undefined();
	}
	clear_depth_part(queue, replay);
	for (uint32_t i = 0; i < count; i++) {
		if (render_pass->load_ops[i] != VK_ATTACHMENT_LOAD_OP_LOAD)
			continue;
		v4x_blit_draw(&queue->blit, &framebuffer->attachments[i]->texture, framebuffer->width, framebuffer->height,
			&replay->area, i, count);
		framebuffer->attachments[i]->used_serial = replay->serial;
	}
}

// The GPU done with a pass recorded in the queue's space, as the CPU is about to write over it.
static void wait_for_span(const TileSpan *span)
{
	if (xsdk_gpu_fence_done(span->fence))
		return;
	v4x_profile_wait_start();
	const NTSTATUS status = xsdk_gpu_wait(span->fence, IDLE_TIMEOUT_MS);
	v4x_profile_wait_end(V4X_PROFILE_WAIT_SPAN);
	if (!NT_SUCCESS(status))
		xsdk_log_write("vulkan4xenon: a pass past eDRAM's recording didn't finish: 0x%08X", (unsigned)status);
}

// The span i after the oldest the queue keeps.
static const TileSpan *span_at(VkQueue queue, uint32_t i)
{
	return &queue->tile_spans[(queue->tile_span_first + i) % V4X_TILE_SPANS];
}

// Room for a pass past eDRAM's recording: V4X_TILE_RECORDING_DWORDS from the space's next 128-byte line, or from its
// start where they don't fit, once the GPU is done with the passes recorded there. Their fences land in order, so the
// newest of them is the one to wait for, and the spans up to it go.
static XsdkCommandBuffer *tile_room(VkQueue queue)
{
	uint32_t first = (queue->tile_write + V4X_TILE_ALIGN_DWORDS - 1) & ~(uint32_t)(V4X_TILE_ALIGN_DWORDS - 1);
	if (first + V4X_TILE_RECORDING_DWORDS > V4X_TILE_SPACE_DWORDS)
		first = 0;
	uint32_t covered = 0;
	for (uint32_t i = 0; i < queue->tile_span_count; i++) {
		const TileSpan *const span = span_at(queue, i);
		if (span->first < first + V4X_TILE_RECORDING_DWORDS && first < span->end)
			covered = i + 1;
	}
	// With every span kept, the oldest goes too, so this pass's has a place.
	if (!covered && queue->tile_span_count == V4X_TILE_SPANS)
		covered = 1;
	if (covered)
		wait_for_span(span_at(queue, covered - 1));
	queue->tile_span_first = (queue->tile_span_first + covered) % V4X_TILE_SPANS;
	queue->tile_span_count -= covered;
	queue->tile_recording = (XsdkCommandBuffer){ .dwords = queue->tile_space + first,
		.address = xsdk_gpu_address(queue->tile_space) + first * 4,
		.capacity_dwords = V4X_TILE_RECORDING_DWORDS };
	return &queue->tile_recording;
}

// The pass just ended kept as a span of the queue's space, which the GPU runs until the fence after its bands; one that
// recorded nothing, or outgrew its room, queued nothing.
static void keep_span(VkQueue queue, uint32_t fence)
{
	const XsdkCommandBuffer *const recording = &queue->tile_recording;
	const uint32_t first = (uint32_t)(recording->dwords - queue->tile_space);
	queue->tile_write = first + recording->count;
	if (!recording->count)
		return;
	queue->tile_spans[(queue->tile_span_first + queue->tile_span_count) % V4X_TILE_SPANS] =
		(TileSpan){ .first = first, .end = first + recording->count, .fence = fence };
	queue->tile_span_count++;
}

// A subpass past eDRAM's tiles is a tiled pass (xsdk:include/xsdk/gpu.h): its commands are replayed once into a
// recording, in the queue's space, that each band of rows runs.
static void begin_tiled_pass(VkQueue queue, Replay *replay)
{
	const Framebuffer *const framebuffer = replay->framebuffer;
	v4x_profile_tiles_begin();
	XsdkCommandBuffer *const recording = tile_room(queue);
	keep_tiled_depth(queue, replay);
	// Resolves clear depth in bands to it, and the hierarchical buffer takes it as each band's.
	if (replay->clears_depth && !framebuffer->tiling.depth_whole)
		set_depth_clear(queue, replay->clear_depth, replay->clear_stencil);
	const NTSTATUS status = xsdk_gpu_begin_tiles(&framebuffer->tiling, recording);
	if (!NT_SUCCESS(status))
		xsdk_log_write("vulkan4xenon: xsdk_gpu_begin_tiles failed: 0x%08X", (unsigned)status);
	replay->tiling = true;
	load_tiles(queue, replay);
	replay->pipeline_dirty = true;
	forget_constants(replay);
	replay->clip_planes_on = false;
	memset(replay->pointed_streams, 0, sizeof replay->pointed_streams);
	memset(replay->pointed_textures, 0, sizeof replay->pointed_textures);
	// A band begins with the loop constants the last band left, so the recording writes its own.
	queue->loops_written = false;
	v4x_profile_tiles_begun();
}

// Colour target i's band into an image, clearing the target to its clear for the next band; one drawn back is left out
// of band 0's clear.
static void add_band_resolve(const Replay *replay, uint32_t i, Image *image, XsdkTileResolve *resolve)
{
	*resolve = (XsdkTileResolve){ .target = i,
		.texture = &image->texture,
		.drawn_back = replay->render_pass->load_ops[i] == VK_ATTACHMENT_LOAD_OP_LOAD };
	memcpy(resolve->clear_rgba, replay->clears->colors[i], sizeof resolve->clear_rgba);
	image->used_serial = replay->serial;
}

// Each colour attachment is resolved a band at a time, into its image whatever its store op, as the resolve clears the
// band, but for one not stored whose resolve attachment takes it; into its resolve attachment too, which xsdk lets
// clear it alone (xsdk:include/xsdk/gpu.h, xsdk_gpu_end_tiles). So is depth, as resolves_depth says. eDRAM then holds
// the last band, which no untiled pass uses, and a whole depth at the top.
static void end_tiled_pass(VkQueue queue, Replay *replay, Image *resolved_depth)
{
	const RenderPass *const render_pass = replay->render_pass;
	const Framebuffer *const framebuffer = replay->framebuffer;
	v4x_profile_tiles_end();
	XsdkTileResolve resolves[2 * V4X_MAX_COLOR_ATTACHMENTS + 2];
	uint32_t count = 0;
	for (uint32_t i = 0; i < render_pass->color_count; i++) {
		Image *const resolved = framebuffer->resolves[i];
		if (render_pass->store_ops[i] == VK_ATTACHMENT_STORE_OP_STORE || !resolved)
			add_band_resolve(replay, i, framebuffer->attachments[i], &resolves[count++]);
		if (resolved)
			add_band_resolve(replay, i, resolved, &resolves[count++]);
	}
	Image *const depth = framebuffer->depth;
	if (resolves_depth(render_pass, framebuffer)) {
		resolves[count++] = (XsdkTileResolve){
			.target = XSDK_TILE_DEPTH, .texture = &depth->texture, .drawn_back = draws_depth_back(replay)
		};
		depth->used_serial = replay->serial;
	}
	if (render_pass->has_depth)
		depth->depth_in_texture = resolves_depth(render_pass, framebuffer);
	// Left out of band 0's clear, which would copy junk into it and could clear depth on a depth resolve
	// (xsdk:docs/HARDWARE.md, "A band's depth clear goes on a colour resolve, milestone 44 step 5").
	if (resolved_depth) {
		resolves[count++] =
			(XsdkTileResolve){ .target = XSDK_TILE_DEPTH, .texture = &resolved_depth->texture, .drawn_back = true };
		resolved_depth->used_serial = replay->serial;
	}
	replay->tiling = false;
	if (!NT_SUCCESS(xsdk_gpu_end_tiles(resolves, count)))
		(void)v4x_host_unsupported("a pass past eDRAM whose commands outgrow its recording's 1 MB");
	keep_span(queue, xsdk_gpu_fence());
	queue->depths[0] = render_pass->has_depth && framebuffer->tiling.depth_whole
		? holding(depth, replay->depth_tile, whole(framebuffer))
		: (EdramPart){ .contents = EDRAM_UNKNOWN };
	replay->pipeline_dirty = true;
	forget_constants(replay);
	replay->clip_planes_on = false;
	memset(replay->pointed_streams, 0, sizeof replay->pointed_streams);
	memset(replay->pointed_textures, 0, sizeof replay->pointed_textures);
	v4x_profile_tiles_ended(queue->tile_recording.count);
}

// The next render pass in the command buffer after this command, if there is one.
static const Command *next_render_pass(VkCommandBuffer buffer, uint32_t after)
{
	for (uint32_t c = after + 1; c < buffer->count; c++) {
		if (buffer->commands[c].type == COMMAND_BEGIN_RENDER_PASS)
			return &buffer->commands[c];
	}
	return NULL;
}

// The blit is drawn from the texture into eDRAM at its destination's size, a target in its format from tile 0, outside
// any render pass, so the next one finds that target holding the destination over the rectangle, and the colour targets
// and depths it reached lost. The replay doesn't wait for it.
// A rectangle's sides out to the 8-pixel grid a resolve copies on, or the image's edges.
static VkRect2D grid_around(const VkRect2D *rect, const Image *image)
{
	const uint32_t align = XSDK_RESOLVE_ALIGNMENT;
	const uint32_t left = (uint32_t)rect->offset.x & ~(align - 1);
	const uint32_t top = (uint32_t)rect->offset.y & ~(align - 1);
	uint32_t right = ((uint32_t)rect->offset.x + rect->extent.width + align - 1) & ~(align - 1);
	uint32_t bottom = ((uint32_t)rect->offset.y + rect->extent.height + align - 1) & ~(align - 1);
	right = right < image->width ? right : image->width;
	bottom = bottom < image->height ? bottom : image->height;
	return (VkRect2D){ { (int32_t)left, (int32_t)top }, { right - left, bottom - top } };
}

// A rectangle off the grid is drawn inside the grid around it, which is resolved: the destination drawn back there
// first, unless eDRAM holds it there.
static void draw_blit(VkQueue queue, Replay *replay, const DrawnBlit *blit, const XsdkTexture *texture)
{
	Image *const destination = blit->destination;
	const VkRect2D grid = grid_around(&blit->rect, destination);
	const VkRect2D *const rect = &grid;
	const XsdkColorTarget target = { .format = XSDK_TARGET_8_8_8_8, .tile = 0 };
	const uint32_t tiles = xsdk_gpu_target_tiles(destination->width, destination->height);
	for (uint32_t i = 0; i < V4X_EDRAM_DEPTHS; i++) {
		if (part_overlaps(&queue->depths[i], 0, tiles))
			queue->depths[i] = (EdramPart){ .contents = EDRAM_UNKNOWN };
	}
	const EdramPart held = held_part(queue, &target);
	const VkRect2D stored = stored_area(&held, destination, rect);
	const bool held_grid = held.contents == EDRAM_IMAGE && held.image == destination && contains(&held.area, &grid);
	for (uint32_t i = 0; i < V4X_EDRAM_COLORS; i++) {
		if (color_overlaps(&queue->colors[i], 0, tiles) || queue->colors[i].image == destination)
			lose_part(&queue->colors[i], replay->serial);
	}
	const uint32_t depth_tile = XSDK_EDRAM_TILES - xsdk_gpu_target_tiles(destination->width, destination->height);
	xsdk_gpu_set_targets(destination->width, destination->height, &target, 1, depth_tile);
	// The target set turned the clip planes off.
	replay->clip_planes_on = false;
	if (!contains(&blit->rect, &grid) && !held_grid)
		v4x_blit_draw(&queue->blit, &destination->texture, destination->width, destination->height, &grid, 0, 1);
	v4x_blit_region(&queue->blit, blit, texture);
	xsdk_gpu_set_resolve_clears(false, false);
	xsdk_gpu_resolve_texture_rect(&destination->texture, (uint32_t)rect->offset.x, (uint32_t)rect->offset.y,
		rect->extent.width, rect->extent.height, 0);
	destination->used_serial = replay->serial;
	EdramPart part = holding(destination, 0, stored);
	part.format = XSDK_TARGET_8_8_8_8;
	(void)keep_colors(queue, &part, 1, replay->serial);
	// The draw and the resolve point streams, slots and shaders of their own, as a pass's begin does.
	replay->pipeline_dirty = true;
	forget_constants(replay);
	memset(replay->pointed_streams, 0, sizeof replay->pointed_streams);
	memset(replay->pointed_textures, 0, sizeof replay->pointed_textures);
}

// A sampled depth image's depth copied on the GPU, with no wait: drawn from the source's texture into eDRAM's bottom
// tiles over the destination's own, drawn back there first unless the copy covers it, then resolved into the
// destination's texture, which a pass loading it draws back (load_depth). Xenos exports no stencil, so the
// destination's stencil comes back undefined, as a draw-back leaves it anyway; the colour target set is written
// nowhere.
static void draw_depth_copy(VkQueue queue, Replay *replay, const DrawnBlit *blit)
{
	Image *const destination = blit->destination;
	const uint32_t width = destination->width;
	const uint32_t height = destination->height;
	const uint32_t tiles = xsdk_gpu_target_tiles(width, height);
	for (uint32_t i = 0; i < V4X_EDRAM_DEPTHS; i++) {
		if (part_overlaps(&queue->depths[i], 0, tiles) || queue->depths[i].image == destination)
			queue->depths[i] = (EdramPart){ .contents = EDRAM_UNKNOWN };
	}
	for (uint32_t i = 0; i < V4X_EDRAM_COLORS; i++) {
		if (color_overlaps(&queue->colors[i], 0, tiles))
			lose_part(&queue->colors[i], replay->serial);
	}
	const XsdkColorTarget target = { .format = XSDK_TARGET_8_8_8_8, .tile = tiles };
	xsdk_gpu_set_targets(width, height, &target, 1, 0);
	replay->clip_planes_on = false;
	const VkRect2D all = { { 0, 0 }, { width, height } };
	if (!contains(&blit->rect, &all))
		v4x_blit_draw_depth(&queue->blit, &destination->texture, width, height, 1);
	v4x_blit_region_depth(&queue->blit, blit, &blit->source->texture);
	xsdk_gpu_set_resolve_clears(false, false);
	xsdk_gpu_resolve_depth_texture(&destination->texture);
	destination->used_serial = replay->serial;
	blit->source->used_serial = replay->serial;
	destination->depth_in_texture = true;
	destination->clear_pending = false;
	replay->pipeline_dirty = true;
	forget_constants(replay);
	memset(replay->pointed_streams, 0, sizeof replay->pointed_streams);
	memset(replay->pointed_textures, 0, sizeof replay->pointed_textures);
}

// A render pass's area, in its command buffer's data.
static const VkRect2D *area_of(VkCommandBuffer buffer, const Command *begin)
{
	return (const VkRect2D *)(buffer->data + begin->begin.area_at);
}

// The pass ends before the next one in the command buffer begins, which its resolves clear for.
static void end_pass_command(VkQueue queue, VkCommandBuffer buffer, Replay *replay, uint32_t index)
{
	Image *const resolved_depth = buffer->commands[index].resolved_depth;
	v4x_profile_pass_end();
	if (replay->framebuffer->tiled) {
		end_tiled_pass(queue, replay, resolved_depth);
	} else {
		const Command *const next = next_render_pass(buffer, index);
		const PassClears *const next_clears = next ? (const PassClears *)(buffer->data + next->begin.clears_at) : NULL;
		end_render_pass(
			queue, buffer, index, replay, resolved_depth, next, next_clears, next ? area_of(buffer, next) : NULL);
	}
	v4x_profile_pass_ended();
}

static void prepare_draw(Replay *replay)
{
	const Pipeline *const pipeline = replay->pipeline;
	v4x_profile_draw();
	replay->queue->drawn = true;
	if (replay->pipeline_dirty || pipeline != replay->applied.pipeline) {
		apply_pipeline(pipeline, replay);
	} else {
		if (replay->viewport_dirty)
			apply_viewport(pipeline, replay);
		if (replay->dynamic_dirty)
			apply_dynamic(pipeline, replay);
	}
	replay->pipeline_dirty = false;
	replay->viewport_dirty = false;
	replay->dynamic_dirty = false;
	v4x_profile_lap(V4X_PROFILE_PIPELINE);
	apply_resources(pipeline, replay);
	v4x_profile_lap(V4X_PROFILE_RESOURCES);
	apply_clip_planes(pipeline, replay);
}

// xsdk draws from vertex 0, so each stream at the vertex's rate starts at the draw's first vertex, which may come
// before the binding's; one at the instance's rate stays at the binding's start, the shader fetching each instance's
// element (pipeline.c). A vertex shader reading gl_VertexIndex adds the first vertex back to the GPU's index as its
// vertex base (xost:docs/xsc.md, "Interface conventions"); a float holds it exactly up to 2^24.
static void point_streams(Replay *replay, int32_t first_vertex)
{
	const Pipeline *const pipeline = replay->pipeline;
	if (pipeline->reads_vertex_index) {
		const float base[4] = { (float)first_vertex, 0.0f, 0.0f, 0.0f };
		write_constants(replay, true, pipeline->vertex_base, base, 1);
	}
	for (uint32_t s = 0; s < pipeline->stream_count; s++) {
		const VertexStream *const source = &pipeline->streams[s];
		const VertexBinding *const binding = &replay->bindings[source->binding];
		const uint32_t skipped = source->per_instance ? 0 : (uint32_t)(first_vertex * (int32_t)source->stride_bytes);
		const VertexBinding stream = { .address = binding->address + skipped,
			.size_bytes = binding->size_bytes - skipped };
		if (replay->pointed_streams[s].address == stream.address &&
			replay->pointed_streams[s].size_bytes == stream.size_bytes)
			continue;
		v4x_profile_count(V4X_PROFILE_STREAMS, 1);
		xsdk_gpu_set_vertices(s, stream.address, stream.size_bytes);
		replay->pointed_streams[s] = stream;
	}
}

// An instanced vertex shader's group for a draw of one instance: 1/S, 0.5/S and S 0, so its prologue keeps the vertex's
// index and takes the instance from w (xost:docs/xsc.md, "Interface conventions"); a float holds it exactly up to 2^24.
static void write_instance(Replay *replay, uint32_t instance)
{
	const Pipeline *const pipeline = replay->pipeline;
	if (!pipeline->vertex.instanced)
		return;
	const float values[4] = { 0.0f, 0.0f, 0.0f, (float)instance };
	write_constants(replay, true, pipeline->vertex.instance_constant, values, 1);
}

// One instance, in the pieces its pipeline splits a draw into (Pipeline, piece_vertices).
static void draw_instance(Replay *replay, uint32_t vertex_count, uint32_t first_vertex, uint32_t instance)
{
	const Pipeline *const pipeline = replay->pipeline;
	write_instance(replay, instance);
	for (uint32_t start = 0;; start += pipeline->piece_step) {
		point_streams(replay, (int32_t)(first_vertex + start));
		const uint32_t left = vertex_count - start;
		v4x_profile_lap(V4X_PROFILE_CHECKS);
		xsdk_gpu_draw(pipeline->primitive, left < pipeline->piece_vertices ? left : pipeline->piece_vertices);
		v4x_profile_lap(V4X_PROFILE_DRAWS);
		if (left <= pipeline->piece_vertices)
			break;
	}
}

static void draw_indexed_instance(
	Replay *replay, uint32_t count, uint32_t first_index, int32_t vertex_offset, uint32_t instance)
{
	const Pipeline *const pipeline = replay->pipeline;
	write_instance(replay, instance);
	point_streams(replay, vertex_offset);
	const uint32_t index_bytes = replay->index_32_bit ? 4 : 2;
	for (uint32_t start = 0;; start += pipeline->piece_step) {
		const uint32_t address = replay->index_address + (first_index + start) * index_bytes;
		const uint32_t left = count - start;
		const uint32_t indices = left < pipeline->piece_vertices ? left : pipeline->piece_vertices;
		v4x_profile_lap(V4X_PROFILE_CHECKS);
		xsdk_gpu_draw_indexed(pipeline->primitive, address, indices, replay->index_32_bit);
		v4x_profile_lap(V4X_PROFILE_DRAWS);
		if (left <= pipeline->piece_vertices)
			break;
	}
}

// What a draw refuses as it's recorded, one recorded where its pipeline wasn't bound, or an indirect one, refuses as
// it's replayed, drawing nothing.
static bool drawable(const Replay *replay, uint32_t count, uint32_t instances)
{
	if (!count || !instances)
		return false;
	if (count > V4X_MAX_DRAW_VERTICES && !replay->pipeline->piece_step) {
		(void)v4x_host_unsupported("triangle fans of more than 65535 vertices");
		return false;
	}
	return true;
}

// An instanced pipeline's list draws its instances together, each count vertices or indices taken down to whole
// primitives, as Vulkan draws no partial one; 0 where they go an instance at a time: a pipeline that isn't instanced, a
// strip, a fan, or an instance past what a draw packet holds (docs/SUPPORT.md, Commands).
static uint32_t instanced_list(const Pipeline *pipeline, uint32_t count)
{
	if (!pipeline->vertex.instanced || !pipeline->list_vertices || count > V4X_MAX_DRAW_VERTICES)
		return 0;
	return count - count % pipeline->list_vertices;
}

// A draw of one instance in one piece under a vertex shader that isn't instanced: drawable, and drawn as it is, with no
// instance group, copies or pieces.
static bool plain(const Pipeline *pipeline, uint32_t count, uint32_t instances)
{
	return instances == 1 && count && count <= pipeline->piece_vertices && !pipeline->vertex.instanced;
}

// Instances or pieces, kept out of draw so a plain draw saves no more registers than it uses.
static __attribute__((noinline)) void draw_instances(
	Replay *replay, uint32_t vertex_count, uint32_t first_vertex, uint32_t instance_count, uint32_t first_instance)
{
	const Pipeline *const pipeline = replay->pipeline;
	if (!drawable(replay, vertex_count, instance_count))
		return;
	prepare_draw(replay);
	const uint32_t whole = instanced_list(pipeline, vertex_count);
	if (whole) {
		point_streams(replay, (int32_t)first_vertex);
		v4x_profile_lap(V4X_PROFILE_CHECKS);
		xsdk_gpu_draw_instanced(pipeline->primitive, whole, first_instance, instance_count);
		lose_constant(replay, pipeline->vertex.instance_constant);
		v4x_profile_lap(V4X_PROFILE_DRAWS);
		return;
	}
	for (uint32_t i = 0; i < instance_count; i++)
		draw_instance(replay, vertex_count, first_vertex, first_instance + i);
}

static void draw(
	Replay *replay, uint32_t vertex_count, uint32_t first_vertex, uint32_t instance_count, uint32_t first_instance)
{
	v4x_profile_lap(V4X_PROFILE_DISPATCH);
	const Pipeline *const pipeline = replay->pipeline;
	if (!plain(pipeline, vertex_count, instance_count)) {
		draw_instances(replay, vertex_count, first_vertex, instance_count, first_instance);
		return;
	}
	prepare_draw(replay);
	point_streams(replay, (int32_t)first_vertex);
	v4x_profile_lap(V4X_PROFILE_CHECKS);
	xsdk_gpu_draw(pipeline->primitive, vertex_count);
	v4x_profile_lap(V4X_PROFILE_DRAWS);
}

// A list's indices are repeated, a copy an instance, unless the copies' memory is full (transfer.c); one instance draws
// from the app's own, which a copy would only read back first, from write-combined memory at 80 MB/s
// (xsdk:docs/HARDWARE.md, "Instancing on the console, milestone 47 step 1").
static __attribute__((noinline)) void draw_indexed_instances(Replay *replay, uint32_t count, uint32_t first_index,
	int32_t vertex_offset, uint32_t instance_count, uint32_t first_instance)
{
	const Pipeline *const pipeline = replay->pipeline;
	const uint32_t index_bytes = replay->index_32_bit ? 4 : 2;
	if (!drawable(replay, count, instance_count))
		return;
	prepare_draw(replay);
	const uint32_t whole = instanced_list(pipeline, count);
	XsdkRepeatedIndices repeated;
	if (whole && instance_count > 1 &&
		v4x_transfer_repeat_indices(replay->queue, replay->index_bytes + first_index * index_bytes,
			replay->index_32_bit, whole, instance_count, &repeated)) {
		point_streams(replay, vertex_offset);
		v4x_profile_lap(V4X_PROFILE_CHECKS);
		xsdk_gpu_draw_indexed_instanced(pipeline->primitive, &repeated, first_instance, instance_count);
		lose_constant(replay, pipeline->vertex.instance_constant);
		v4x_profile_lap(V4X_PROFILE_DRAWS);
		return;
	}
	for (uint32_t i = 0; i < instance_count; i++)
		draw_indexed_instance(replay, count, first_index, vertex_offset, first_instance + i);
}

static void draw_indexed(Replay *replay, uint32_t count, uint32_t first_index, int32_t vertex_offset,
	uint32_t instance_count, uint32_t first_instance)
{
	v4x_profile_lap(V4X_PROFILE_DISPATCH);
	const Pipeline *const pipeline = replay->pipeline;
	if (!plain(pipeline, count, instance_count)) {
		draw_indexed_instances(replay, count, first_index, vertex_offset, instance_count, first_instance);
		return;
	}
	prepare_draw(replay);
	point_streams(replay, vertex_offset);
	const uint32_t address = replay->index_address + first_index * (replay->index_32_bit ? 4 : 2);
	v4x_profile_lap(V4X_PROFILE_CHECKS);
	xsdk_gpu_draw_indexed(pipeline->primitive, address, count, replay->index_32_bit);
	v4x_profile_lap(V4X_PROFILE_DRAWS);
}

// Its parameters are read now, in order with the replay: the host wrote them before the submit, or a copy in it did.
// They're a VkDrawIndirectCommand: vertexCount, instanceCount, firstVertex, firstInstance.
static void draw_indirect(Replay *replay, volatile const uint32_t *parameters)
{
	draw(replay, parameters[0], parameters[2], parameters[1], parameters[3]);
}

// The same with a VkDrawIndexedIndirectCommand: indexCount, instanceCount, firstIndex, vertexOffset, firstInstance.
static void draw_indexed_indirect(Replay *replay, volatile const uint32_t *parameters)
{
	draw_indexed(replay, parameters[0], parameters[2], (int32_t)parameters[3], parameters[1], parameters[4]);
}

// A stencil mask or reference, for each face the command names.
static void set_stencil(DynamicState *dynamic, const Command *command)
{
	uint8_t *values = dynamic->stencil_reference;
	if (command->stencil.state == VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK)
		values = dynamic->stencil_compare_mask;
	else if (command->stencil.state == VK_DYNAMIC_STATE_STENCIL_WRITE_MASK)
		values = dynamic->stencil_write_mask;
	for (uint32_t face = 0; face < V4X_STENCIL_FACES; face++) {
		if (command->stencil.faces & 1u << face)
			values[face] = command->stencil.value;
	}
}

static void set_dynamic(Replay *replay, const Command *command)
{
	DynamicState *const dynamic = &replay->dynamic;
	if (command->type == COMMAND_SET_DEPTH_BIAS) {
		dynamic->depth_bias_constant = command->depth_bias.constant;
		dynamic->depth_bias_slope = command->depth_bias.slope;
	} else if (command->type == COMMAND_SET_BLEND_CONSTANTS) {
		memcpy(dynamic->blend_constants, command->blend_constants, sizeof dynamic->blend_constants);
	} else {
		set_stencil(dynamic, command);
	}
	replay->dynamic_dirty = true;
}

// A pass over the whole framebuffer clears to its depth image's own clear unless it clears to its own; a smaller one
// draws the image's clear over the whole first, then clears its area to its own.
static void begin_command(VkQueue queue, VkCommandBuffer buffer, Replay *replay, const Command *command)
{
	replay->render_pass = command->begin.render_pass;
	replay->framebuffer = command->begin.framebuffer;
	replay->area = *area_of(buffer, command);
	replay->clears = (const PassClears *)(buffer->data + command->begin.clears_at);
	replay->clear_depth = replay->clears->depth;
	replay->clear_stencil = replay->clears->stencil;
	replay->clears_depth = replay->render_pass->clears_depth;
	Image *const depth = replay->render_pass->has_depth ? replay->framebuffer->depth : NULL;
	replay->draws_image_clear = depth && depth->clear_pending && !whole_area(replay);
	if (depth && depth->clear_pending && !replay->clears_depth && whole_area(replay)) {
		replay->clears_depth = true;
		replay->clear_depth = depth->pending_depth;
		replay->clear_stencil = depth->pending_stencil;
	}
	if (depth)
		depth->clear_pending = false;
	v4x_profile_pass_begin(replay->framebuffer, replay->render_pass, &replay->area);
	replay->color_tile = 0;
	if (replay->framebuffer->tiled)
		begin_tiled_pass(queue, replay);
	else
		begin_render_pass(queue, replay);
	v4x_profile_pass_begun(replay->framebuffer->tiled ? 0 : replay->color_tile);
}

// A depth image's depth lives in eDRAM, so its clear waits for the next pass to load it; a sampled one's texture
// takes the clear now too, for a shader to sample.
static void clear_depth_image(VkQueue queue, const Command *command)
{
	Image *const image = command->depth_clear.image;
	image->clear_pending = true;
	image->pending_depth = command->depth_clear.depth;
	image->pending_stencil = command->depth_clear.stencil;
	if (image->is_sampled_depth)
		v4x_transfer_fill_depth(queue, image, command->depth_clear.depth, command->depth_clear.stencil);
}

// The clear draws with the layer's own shaders and state, and its rectangle in stream 0, so they're set again after;
// no clip plane cuts it, and an occlusion query open doesn't count it: the query's id ends before it, and its next id
// begins after, in the same status word.
// shortcut: a query's clears past its 31st count toward it, its ids used up; give it more words if a port does that.
static void clear_attachments(VkQueue queue, Replay *replay, const ClearRect *clear)
{
	const bool pauses_query = replay->query_address && replay->visibility_id + 1 < VISIBILITY_WORD_IDS;
	if (pauses_query)
		xsdk_gpu_end_visibility(replay->visibility_id, replay->query_address);
	if (replay->clip_planes_on)
		xsdk_gpu_set_clip_planes(0, NULL);
	replay->clip_planes_on = false;
	v4x_blit_clear(
		&queue->blit, clear, replay->render_pass->color_count, replay->framebuffer->width, replay->framebuffer->height);
	replay->pipeline_dirty = true;
	forget_constants(replay);
	replay->pointed_streams[0] = (VertexBinding){ 0 };
	if (pauses_query)
		xsdk_gpu_begin_visibility(++replay->visibility_id);
}

// The GPU waits for each event's word, then its caches take what the host wrote before it set one.
// shortcut: what the replay reads on the CPU at vkQueueSubmit (copies, indirect draws' parameters, uniform buffers the
// GPU can't load) doesn't wait for an event the host sets later; hold that work back for the event if a port needs it.
static void wait_events(VkCommandBuffer buffer, const Command *command)
{
	for (uint32_t i = 0; i < command->wait_events.count; i++) {
		VkEvent event;
		memcpy(&event, buffer->data + command->wait_events.events_at + i * sizeof event, sizeof event);
		xsdk_gpu_wait_word(((const Event *)v4x_object(event))->address, 1);
	}
	xsdk_gpu_invalidate(0, ALL_MEMORY_BYTES);
}

// A tiled pass refuses queries and time stamps as they're recorded (command_buffer.c), but a secondary command buffer
// doesn't know its pass, so its are refused as they're replayed.
static bool refused_in_tiles(const Replay *replay, const char *what)
{
	if (replay->tiling)
		(void)v4x_host_unsupported(what);
	return replay->tiling;
}

static void write_timestamp(const Replay *replay, const Command *command)
{
	if (refused_in_tiles(replay, "time stamps in a render pass past eDRAM"))
		return;
	QueryPool *const pool = command->timestamp.pool;
	const uint32_t slot_bytes = V4X_QUERY_SLOT_WORDS * sizeof(uint32_t);
	xsdk_gpu_write_clock(pool->address + command->timestamp.query * slot_bytes, command->timestamp.after_work);
	pool->used_serial = replay->serial;
}

// Occlusion queries begin and end inside a render pass (vkCmdBeginQuery), where the layer's only draws are clears,
// which clear_attachments keeps out of them. Each takes visibility ids from 0: an id's end copies its status word once
// the GPU is idle, before anything after it can begin the id again (xsdk:include/xsdk/gpu.h), so a submission takes
// any number of queries, a wait for the GPU each.
static void begin_query(Replay *replay, const Command *command)
{
	if (refused_in_tiles(replay, "queries in a render pass past eDRAM"))
		return;
	QueryPool *const pool = command->queries.pool;
	replay->query_address = pool->address + command->queries.first * V4X_QUERY_SLOT_WORDS * sizeof(uint32_t);
	replay->visibility_id = 0;
	xsdk_gpu_begin_visibility(0);
	pool->used_serial = replay->serial;
}

// The status word, then the last id the query took, written after it as a fence is (query.c). An end whose begin was
// refused as it was recorded has nothing to end.
static void end_query(Replay *replay)
{
	if (!replay->query_address)
		return;
	xsdk_gpu_end_visibility(replay->visibility_id, replay->query_address);
	xsdk_gpu_write_word(replay->query_address + V4X_QUERY_LAST_WORD * sizeof(uint32_t), replay->visibility_id);
	replay->query_address = 0;
}

// The command after index in its command buffer, or NULL.
static const Command *next_command(VkCommandBuffer buffer, uint32_t index)
{
	return index + 1 < buffer->count ? &buffer->commands[index + 1] : NULL;
}

static void replay_commands(VkQueue queue, VkCommandBuffer buffer, Replay *replay);

static void replay_command(VkQueue queue, VkCommandBuffer buffer, Replay *replay, uint32_t index)
{
	const Command *const command = &buffer->commands[index];
	switch (command->type) {
	case COMMAND_BEGIN_RENDER_PASS:
		begin_command(queue, buffer, replay, command);
		break;
	case COMMAND_END_RENDER_PASS:
		end_pass_command(queue, buffer, replay, index);
		break;
	// The next draw sets what differs from the pipeline it last set.
	case COMMAND_BIND_PIPELINE:
		replay->pipeline = command->pipeline;
		break;
	case COMMAND_BIND_VERTEX_BUFFER:
		replay->bindings[command->vertex_buffer.binding] = (VertexBinding){ .address = command->vertex_buffer.address,
			.size_bytes = command->vertex_buffer.size_bytes };
		break;
	case COMMAND_DRAW:
		draw(replay, command->draw.vertex_count, command->draw.first_vertex, command->draw.instance_count,
			command->draw.first_instance);
		break;
	case COMMAND_BIND_DESCRIPTOR_SET:
		replay->sets[command->descriptor_set.index] = command->descriptor_set.set;
		replay->dynamic_offsets[command->descriptor_set.index] =
			(const uint32_t *)(buffer->data + command->descriptor_set.offsets_at);
		break;
	case COMMAND_PUSH_CONSTANTS:
		v4x_profile_lap(V4X_PROFILE_DISPATCH);
		push_constants(replay, buffer->data + command->push_constants.data_at, command->push_constants.offset_bytes,
			command->push_constants.size_bytes);
		v4x_profile_lap(V4X_PROFILE_PUSH);
		break;
	case COMMAND_COPY_BUFFER_TO_IMAGE:
		v4x_transfer_buffer_to_image(
			queue, (const LevelCopy *)(buffer->data + command->state_at), next_command(buffer, index));
		break;
	case COMMAND_COPY_IMAGE_TO_BUFFER:
		v4x_transfer_image_to_buffer(queue, (const LevelCopy *)(buffer->data + command->state_at));
		break;
	case COMMAND_COPY_IMAGE:
		v4x_transfer_copy_image(queue, command);
		break;
	case COMMAND_COPY_IMAGE_PART:
		v4x_transfer_copy_part(queue, (const PartCopy *)(buffer->data + command->state_at));
		break;
	case COMMAND_DRAW_DEPTH_COPY:
		draw_depth_copy(queue, replay, (const DrawnBlit *)(buffer->data + command->state_at));
		break;
	case COMMAND_BLIT_IMAGE:
		v4x_transfer_blit(queue, command, next_command(buffer, index));
		break;
	case COMMAND_DRAW_BLIT: {
		const DrawnBlit *const blit = (const DrawnBlit *)(buffer->data + command->state_at);
		draw_blit(queue, replay, blit, &blit->source->texture);
		blit->source->used_serial = replay->serial;
		break;
	}
	case COMMAND_DRAW_UPLOAD: {
		const DrawnUpload *const upload = (const DrawnUpload *)(buffer->data + command->state_at);
		// The submit's invalidate of all memory left a texture fetch the rows drawn in from there before
		// (upload_check).
		xsdk_gpu_invalidate(upload->texture.address, upload->texture.size_bytes);
		draw_blit(queue, replay, &upload->blit, &upload->texture);
		// Of 4-byte texels, as an 8_8_8_8 target's formats are.
		v4x_profile_count(
			V4X_PROFILE_UPLOAD_DRAWN_BYTES, upload->blit.rect.extent.width * upload->blit.rect.extent.height * 4);
		// The GPU reads the buffer, so a copy into it waits (transfer.c, wait_for_draws).
		queue->drawn = true;
		break;
	}
	case COMMAND_RESOLVE_DEPTH:
		resolve_depth_to_read(queue, replay, command->depth_to_read);
		forget_constants(replay);
		break;
	case COMMAND_CLEAR_COLOR_IMAGE:
		v4x_transfer_clear(queue, command);
		break;
	case COMMAND_COPY_BUFFER:
		v4x_transfer_copy_buffer(queue, command, command->buffer_copy.source);
		break;
	case COMMAND_UPDATE_BUFFER:
		v4x_transfer_copy_buffer(queue, command, buffer->data + command->buffer_copy.data);
		break;
	case COMMAND_FILL_BUFFER:
		v4x_transfer_fill_buffer(queue, command);
		break;
	case COMMAND_SET_VIEWPORT:
		memcpy(&replay->viewport, buffer->data + command->state_at, sizeof replay->viewport);
		replay->viewport_dirty = true;
		break;
	case COMMAND_SET_SCISSOR:
		memcpy(&replay->scissor, buffer->data + command->state_at, sizeof replay->scissor);
		replay->viewport_dirty = true;
		break;
	case COMMAND_SET_STENCIL:
	case COMMAND_SET_DEPTH_BIAS:
	case COMMAND_SET_BLEND_CONSTANTS:
		set_dynamic(replay, command);
		break;
	case COMMAND_CLEAR_ATTACHMENTS:
		clear_attachments(queue, replay, (const ClearRect *)(buffer->data + command->state_at));
		break;
	case COMMAND_CLEAR_DEPTH_IMAGE:
		clear_depth_image(queue, command);
		break;
	// In place, with the state the replay has bound; a secondary command buffer begins and ends no render pass.
	case COMMAND_EXECUTE_COMMANDS:
		replay_commands(queue, command->secondary, replay);
		break;
	case COMMAND_BIND_INDEX_BUFFER:
		replay->index_bytes = command->index_buffer.bytes;
		replay->index_address = command->index_buffer.address;
		replay->index_32_bit = command->index_buffer.is_32_bit;
		break;
	case COMMAND_DRAW_INDEXED:
		draw_indexed(replay, command->draw_indexed.index_count, command->draw_indexed.first_index,
			command->draw_indexed.vertex_offset, command->draw_indexed.instance_count,
			command->draw_indexed.first_instance);
		break;
	case COMMAND_DRAW_INDIRECT:
		draw_indirect(replay, command->parameters);
		break;
	case COMMAND_DRAW_INDEXED_INDIRECT:
		draw_indexed_indirect(replay, command->parameters);
		break;
	case COMMAND_WRITE_EVENT:
		xsdk_gpu_write_word(command->event.address, command->event.value);
		break;
	// What the host wrote before it set an event, uniform buffers among it, may differ from what groups loaded.
	case COMMAND_WAIT_EVENTS:
		wait_events(buffer, command);
		forget_constants(replay);
		break;
	case COMMAND_RESET_QUERIES:
		v4x_transfer_reset_queries(queue, command);
		break;
	case COMMAND_WRITE_TIMESTAMP:
		write_timestamp(replay, command);
		break;
	case COMMAND_COPY_QUERY_RESULTS:
		v4x_transfer_copy_queries(queue, (const QueryCopy *)(buffer->data + command->state_at));
		break;
	case COMMAND_BEGIN_QUERY:
		begin_query(replay, command);
		break;
	case COMMAND_END_QUERY:
		end_query(replay);
		break;
	}
	// What the pushes and draws didn't charge to their own stages: the other commands, and their dispatch.
	v4x_profile_command(command->type);
}

// A command buffer's commands in order; kept out of line, so replay_command is inlined into it and a command costs no
// call.
static __attribute__((noinline)) void replay_commands(VkQueue queue, VkCommandBuffer buffer, Replay *replay)
{
	v4x_profile_commands(buffer->count);
	for (uint32_t c = 0; c < buffer->count; c++)
		replay_command(queue, buffer, replay, c);
}

V4xEdramCounts v4x_edram_counts(void)
{
	return edram_counts;
}

// XAM draws in eDRAM between frames while the Guide is open, and in the splash's frames between submits while a
// notification shows (xsdk:include/xsdk/gpu.h, XsdkGpuStats and xsdk_gpu_release).
void v4x_queue_forget_system_draws(VkQueue queue)
{
	XsdkGpuStats stats;
	xsdk_gpu_stats(&stats);
	if (stats.system_draws == queue->system_draws)
		return;
	queue->system_draws = stats.system_draws;
	for (uint32_t i = 0; i < V4X_EDRAM_COLORS; i++)
		queue->colors[i] = (EdramPart){ .contents = EDRAM_UNKNOWN };
	for (uint32_t i = 0; i < V4X_EDRAM_DEPTHS; i++)
		queue->depths[i] = (EdramPart){ .contents = EDRAM_UNKNOWN };
}

VKAPI_ATTR VkResult VKAPI_CALL vkQueueSubmit(
	VkQueue queue, uint32_t submitCount, const VkSubmitInfo *pSubmits, VkFence fence)
{
	const uint32_t began = v4x_profile_call_start();
	v4x_profile_submit();
	v4x_queue_forget_system_draws(queue);
	// Drain the CPU's write-combining, so the GPU reads what the app wrote to mapped memory.
	__asm__ volatile("sync" ::: "memory");
	// Mapped memory is coherent, so the app may have written any of it; one invalidate covers it all, as xsdk's set-up
	// covers memory (xsdk:src/gpu_setup.c).
	xsdk_gpu_invalidate(0, ALL_MEMORY_BYTES);
	v4x_profile_gpu_begin();
	queue->serial = queue->serial + 1 ? queue->serial + 1 : 1;
	v4x_profile_lap(V4X_PROFILE_SUBMIT);
	for (uint32_t i = 0; i < submitCount; i++) {
		for (uint32_t j = 0; j < pSubmits[i].commandBufferCount; j++) {
			const VkCommandBuffer buffer = pSubmits[i].pCommandBuffers[j];
			Replay replay = { .queue = queue, .serial = queue->serial, .pipeline_dirty = true };
			for (uint32_t q = 0; q < PUSH_QUADS; q++)
				replay.push_quads[q] = &replay.push[4 * q];
			replay_commands(queue, buffer, &replay);
			// Whatever comes after may read what's left unresolved (resolve_can_wait).
			for (uint32_t c = 0; c < V4X_EDRAM_COLORS; c++) {
				if (queue->colors[c].unresolved)
					resolve_part(&queue->colors[c], replay.serial);
			}
		}
	}
	// One queue replays in order, so semaphores need nothing; the fence submits the ring either way.
	v4x_profile_gpu_end();
	const uint32_t submitted = xsdk_gpu_fence();
	queue->submit_fences[queue->serial % V4X_SUBMIT_FENCES] = submitted;
	v4x_sync_submitted(v4x_object(fence), submitted);
	// Each submit sets what it draws with, so the splash's frames may run until the next (xsdk:include/xsdk/gpu.h).
	xsdk_gpu_release();
	v4x_profile_lap(V4X_PROFILE_SUBMIT);
	v4x_profile_call_end(V4X_PROFILE_CALL_SUBMIT, began);
	return VK_SUCCESS;
}

// The queue family has no sparse binding, as the GPU addresses physical memory (docs/SUPPORT.md, Device).
VKAPI_ATTR VkResult VKAPI_CALL vkQueueBindSparse(
	VkQueue queue, uint32_t bindInfoCount, const VkBindSparseInfo *pBindInfo, VkFence fence)
{
	(void)queue;
	(void)bindInfoCount;
	(void)pBindInfo;
	(void)fence;
	return v4x_host_unsupported("sparse binding");
}

VKAPI_ATTR VkResult VKAPI_CALL vkQueueWaitIdle(VkQueue queue)
{
	const uint32_t began = v4x_profile_fence_wait_start();
	const NTSTATUS status = xsdk_gpu_wait(xsdk_gpu_fence(), IDLE_TIMEOUT_MS);
	v4x_profile_fence_wait_end(began);
	v4x_profile_call_end(V4X_PROFILE_CALL_IDLE_WAIT, began);
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("vulkan4xenon: the GPU didn't go idle: 0x%08X", (unsigned)status);
		return VK_ERROR_DEVICE_LOST;
	}
	queue->drawn = false;
	return VK_SUCCESS;
}
