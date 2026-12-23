/*
 * external/metal2vulkan/test/calliope_bloom_test.c: the glow of the Astronomy wallpapers (NanoUniverse's NUNICalliopeRenderer) on a Vulkan driver of
 * the host, through the same bridge the phone's Metal device calls (nmb_*, NativeMetalObjects.h).
 *
 * The renderer adds the glow only where the device is of MTLGPUFamilyApple4 (boot-arg m2v_aegir=1 says so to that one framework). These
 * are its passes after the scene, with its own shaders, formats, usages and blending, as read in the disassembly:
 *   1  the scene (drawable, 555) -> R8Unorm at a quarter of its size          calliope_bloom_downsample_vsh/_fsh
 *   2  one compute encoder over an R16Float mip chain, down and up again       calliope_bloom_chain_downsample_csh/_upsample_csh
 *   3  the chain added to the drawable, taken from the content mask (R8)       calliope_post_vsh/_fsh
 * Before that every function of the library is looked up, and its kernels are made into pipelines. Of the
 * scene's own draws only one is run, the orrery's rings: two targets with framebuffer fetch of both.
 *
 *   cc -I$NMB calliope_bloom_test.c libadreno_metal_bridge.a -lpthread -ldl -lm -o calliope_bloom_test
 *   calliope_bloom_test VULKAN_LIBRARY CACHE_DIR NanoUniverse.framework/default.metallib [nogpu]
 * nogpu: a driver whose GPU does nothing (Mesa's drm-shim): the calls must succeed, the pixels are not looked at.
 * The metallib is iOS's own: not in this tree.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "NativeMetalObjects.h"

enum { W = 256, H = 256, BGR10_XR_SRGB = 555, R8 = 10, R16F = 25, LEVELS = 4 };

#ifndef __APPLE__
void sys_dcache_flush(void *p, size_t n) { (void)p; (void)n; }
#endif

#define MUST(x) do { if (!(x)) { const char *e = nmb_last_error(); \
	printf("FAIL %s:%d %s: %s\n", __FILE__, __LINE__, #x, e ? e : "?"); exit(1); } } while (0)

static NmbDevice *dev;
static NmbLibrary *lib;

static NmbFunction *
function(const char *name)
{
	NmbFunction *f = nmb_function_new(lib, name);
	MUST(f);
	return f;
}

static NmbTexture *
texture(uint64_t format, uint64_t w, uint64_t h, uint64_t levels, uint64_t usage, uint64_t options)
{
	struct NmbTextureDescriptor d = { .type = 2, .format = format, .width = w, .height = h, .depth = 1, .levels = levels,
	    .samples = 1, .array_length = 1, .usage = usage, .options = options, .allow_gpu_optimized_contents = 1 };
	NmbTexture *t = nmb_texture_new(dev, &d);
	MUST(t);
	return t;
}

/* The renderer's blend modes: 0 none, 2 One/One Add, 3 One/One ReverseSubtract */
static struct NmbColorAttachment
colour(uint64_t format, int mode)
{
	uint64_t one = 1, zero = 0, op = mode == 3 ? 2 : 0;
	return (struct NmbColorAttachment){ format, 15, mode != 0, one, mode ? one : zero, op, one, mode ? one : zero, op };
}

/* A pass of the scene's kind: two targets, both read by the shader where it draws (framebuffer fetch): the orrery's rings, over the
 * whole target. scene, before: the drawable of the glow and where to read it back to first (NULL: nothing is read back). */
static bool
fetch_pass(NmbQueue *queue, NmbTexture *scene, void *before)
{
	uint64_t whole[6] = { 0, 0, 0, W, H, 1 };
	if (before != NULL) MUST(nmb_texture_get_bytes(scene, before, W * 4, W * H * 4, W * H * 4, whole, 0, 0));
	/* linear, over the bytes of a surface, as the drawable and the mask are */
	struct NmbTextureDescriptor t = { .type = 2, .format = BGR10_XR_SRGB, .width = W, .height = H, .depth = 1, .levels = 1, .samples = 1,
	    .array_length = 1, .usage = 5 | 16 };	/* (views of other formats too: the case of tu_gen8=8) */
	NmbBuffer *surface0 = nmb_buffer_new(dev, W * H * 4, 0, NULL), *surface1 = nmb_buffer_new(dev, W * H, 0, NULL);
	MUST(surface0 && surface1);
	NmbTexture *colour0 = nmb_texture_new_on_buffer(surface0, &t, 0, W * 4, true);
	MUST(colour0);
	t.format = R8;
	NmbTexture *colour1 = nmb_texture_new_on_buffer(surface1, &t, 0, W, true);
	MUST(colour1);
	struct NmbRenderPipelineDescriptor d = { 0 };
	MUST(d.vertex = nmb_function_new_specialized_zero_rest(lib, "calliope_sprite_orrery_rings_vsh", NULL, 0));
	MUST(d.fragment = nmb_function_new_specialized_zero_rest(lib, "calliope_sprite_orrery_rings_fsh", NULL, 0));
	d.colors[0] = colour(BGR10_XR_SRGB, 0);
	d.colors[1] = colour(R8, 0);
	d.samples = 1; d.rasterization = 1;
	NmbRenderPipeline *rings = nmb_render_pipeline_new(dev, &d);
	MUST(rings);
	NmbCommandBuffer *cb = nmb_command_buffer_new(queue);
	MUST(cb);
	struct NmbRenderPassDescriptor p = { 0 };
	p.colors[0] = (struct NmbPassAttachment){ .texture = colour0, .load = 2, .store = 1, .clear = { 0.25, 0.5, 0.75, 1 } };
	p.colors[1] = (struct NmbPassAttachment){ .texture = colour1, .load = 2, .store = 1, .clear = { 1, 1, 1, 1 } };
	p.tile_width = p.tile_height = 32;
	NmbEncoder *e = nmb_render_encoder_new(cb, &p);
	MUST(e);
	MUST(nmb_render_set_pipeline(e, rings));
	uint16_t corners[3][2] = { { 0xbc00, 0xbc00 }, { 0x4200, 0xbc00 }, { 0xbc00, 0x4200 } };	/* halves: -1, 3 */
	float uniforms[52] = { [24] = 1, [29] = 1, [34] = 1, [39] = 1, [40] = 1 };	/* the matrix at 96, the opacity at 160 */
	MUST(nmb_encoder_set_bytes(e, 1, corners, sizeof(corners), 0));
	MUST(nmb_encoder_set_bytes(e, 1, uniforms, sizeof(uniforms), 1));
	MUST(nmb_encoder_set_bytes(e, 2, uniforms, sizeof(uniforms), 0));
	MUST(nmb_render_draw(e, 3, 0, 3, 1, 0));
	MUST(nmb_encoder_end(e));
	MUST(nmb_command_buffer_commit(cb));
	nmb_command_buffer_wait(cb, 20000);
	bool done = nmb_command_buffer_status(cb) == 4;
	if (before == NULL || !done) return done;
	/* Between the rings the shader leaves the colour it read; a ring darkens it, and only where the mask it read is 1. */
	static uint8_t px[H][W][4], m[H][W];
	MUST(nmb_texture_get_bytes(colour0, px, W * 4, sizeof(px), sizeof(px), whole, 0, 0));
	MUST(nmb_texture_get_bytes(colour1, m, W, sizeof(m), sizeof(m), whole, 0, 0));
	uint8_t *c = px[0][0];
	int darker = 0;
	for (int x = 0; x < W; x++) darker += px[H / 2][x][0] < c[0];
	printf("rings: corner %u %u %u %u mask %u, %d of %d pixels of the middle row in a ring\n", c[0], c[1], c[2], c[3], m[0][0], darker, W);
	return c[0] > c[1] && c[1] > c[2] && c[2] > 0 && m[0][0] == 0 && darker > 0 && darker < W;
}

int
main(int argc, char **argv)
{
	if (argc < 4) {
		fprintf(stderr, "usage: %s VULKAN_LIBRARY CACHE_DIR METALLIB [nogpu]\n", argv[0]);
		return 2;
	}
	bool nogpu = argc > 4 && strcmp(argv[4], "nogpu") == 0;
	FILE *f = fopen(argv[3], "rb");
	if (f == NULL) { perror(argv[3]); return 2; }
	fseek(f, 0, SEEK_END);
	size_t size = (size_t)ftell(f);
	rewind(f);
	void *bytes = malloc(size);
	if (fread(bytes, 1, size, f) != size) return 2;
	fclose(f);
	MUST(dev = nmb_device_open(argv[1], argv[2]));
	char name[256] = "";
	nmb_device_name(dev, name, sizeof(name));
	printf("device: %s\n", name);
	MUST(lib = nmb_library_new(dev, bytes, size, false));

	/* every function: found, and specialized where it has constants; the compute ones as pipelines */
	uint32_t n = nmb_library_function_count(lib), kernels = 0, refused = 0;
	for (uint32_t i = 0; i < n; i++) {
		char fn[256] = "";
		nmb_library_function_name(lib, i, fn, sizeof(fn));
		NmbFunction *x = nmb_function_new_specialized_zero_rest(lib, fn, NULL, 0);
		if (x == NULL) {
			printf("refused: %s: %s\n", fn, nmb_last_error());
			refused++;
			continue;
		}
		/* (calliope_bloom_downsample_tsh is a tile function; the renderer sets _bloomDownsampleUsingTileShaders to 0) */
		if (nmb_function_type(x) == 3 && strcmp(fn + strlen(fn) - 4, "_tsh") != 0) {
			NmbComputePipeline *p = nmb_compute_pipeline_new(dev, x);
			kernels++;
			if (p == NULL) {
				printf("refused: %s: %s\n", fn, nmb_last_error());
				refused++;
			} else {
				nmb_compute_pipeline_release(p);
			}
		}
		nmb_function_release(x);
	}
	printf("%u functions, %u of them kernels made into pipelines, %u refused\n", n, kernels, refused);

	struct NmbRenderPipelineDescriptor d = { 0 };
	d.vertex = function("calliope_bloom_downsample_vsh");
	d.fragment = function("calliope_bloom_downsample_fsh");
	d.colors[0] = colour(R8, 0);
	d.samples = 1; d.rasterization = 1;
	NmbRenderPipeline *first = nmb_render_pipeline_new(dev, &d);
	MUST(first);
	memset(&d, 0, sizeof(d));
	d.vertex = function("calliope_post_vsh");
	d.fragment = function("calliope_post_fsh");
	d.colors[0] = colour(BGR10_XR_SRGB, 2);
	d.colors[1] = colour(R8, 3);
	d.samples = 1; d.rasterization = 1;
	NmbRenderPipeline *post = nmb_render_pipeline_new(dev, &d);
	MUST(post);
	NmbComputePipeline *down = nmb_compute_pipeline_new(dev, function("calliope_bloom_chain_downsample_csh"));
	MUST(down);
	NmbComputePipeline *up = nmb_compute_pipeline_new(dev, function("calliope_bloom_chain_upsample_csh"));
	MUST(up);

	/* the scene: a white disc of radius 24 in the middle of nothing, the mask all ones */
	NmbTexture *scene = texture(BGR10_XR_SRGB, W, H, 1, 5, 0), *mask = texture(R8, W, H, 1, 5, 0);
	static uint8_t px[H][W][4], ones[H][W], out[H][W][4], left[H][W];
	uint64_t whole[6] = { 0, 0, 0, W, H, 1 };
	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++) {
			int dx = x - W / 2, dy = y - H / 2;
			memset(px[y][x], dx * dx + dy * dy < 24 * 24 ? 255 : 0, 4);
		}
	memset(ones, 255, sizeof(ones));
	MUST(nmb_texture_replace(scene, whole, 0, 0, px, W * 4, sizeof(px), sizeof(px)));
	MUST(nmb_texture_replace(mask, whole, 0, 0, ones, W, sizeof(ones), sizeof(ones)));

	NmbTexture *small = texture(R8, W / 4, H / 4, 1, 5, 32);
	NmbTexture *chain = texture(R16F, W / 8, H / 8, LEVELS, 3, 32), *level[LEVELS + 1] = { small };
	for (uint64_t i = 0; i < LEVELS; i++) {
		uint64_t levels[2] = { i, 1 }, slices[2] = { 0, 1 };
		MUST(level[i + 1] = nmb_texture_new_view(chain, R16F, 2, levels, slices, false));
	}

	NmbQueue *queue = nmb_queue_new(dev);
	MUST(queue);
	NmbCommandBuffer *cb = nmb_command_buffer_new(queue);
	MUST(cb);
	struct NmbRenderPassDescriptor p = { 0 };
	p.colors[0] = (struct NmbPassAttachment){ .texture = small, .load = 0, .store = 1 };
	NmbEncoder *e = nmb_render_encoder_new(cb, &p);
	MUST(e);
	MUST(nmb_render_set_pipeline(e, first));
	MUST(nmb_encoder_set_texture(e, 2, scene, 0));
	MUST(nmb_render_draw(e, 3, 0, 3, 1, 0));
	MUST(nmb_encoder_end(e));

	MUST(e = nmb_compute_encoder_new(cb));
	uint64_t group[3] = { 8, 8, 1 };
	MUST(nmb_compute_set_pipeline(e, down));
	for (int i = 0; i < LEVELS; i++) {
		uint64_t t[3] = { W / 8 >> i, H / 8 >> i, 1 };
		MUST(nmb_encoder_set_texture(e, 0, level[i], 0));
		MUST(nmb_encoder_set_texture(e, 0, level[i + 1], 1));
		MUST(nmb_compute_dispatch(e, t, group, true));
	}
	MUST(nmb_compute_set_pipeline(e, up));
	for (int i = LEVELS - 1; i > 0; i--) {
		uint64_t t[3] = { W / 8 >> (i - 1), H / 8 >> (i - 1), 1 };
		MUST(nmb_encoder_set_texture(e, 0, level[i + 1], 0));
		MUST(nmb_encoder_set_texture(e, 0, level[i], 1));
		MUST(nmb_compute_dispatch(e, t, group, true));
	}
	MUST(nmb_encoder_end(e));

	memset(&p, 0, sizeof(p));
	p.colors[0] = (struct NmbPassAttachment){ .texture = scene, .load = 1, .store = 1 };
	p.colors[1] = (struct NmbPassAttachment){ .texture = mask, .load = 1, .store = 1 };
	MUST(e = nmb_render_encoder_new(cb, &p));
	MUST(nmb_render_set_pipeline(e, post));
	uint8_t uniforms[208] = { 0 };
	float strength = 1.0f / LEVELS;		/* 1 / (levels of the chain, the quarter texture included, less one) */
	memcpy(uniforms + 192, &strength, 4);
	MUST(nmb_encoder_set_bytes(e, 2, uniforms, sizeof(uniforms), 0));
	MUST(nmb_encoder_set_texture(e, 2, chain, 1));
	MUST(nmb_render_draw(e, 3, 0, 3, 1, 0));
	MUST(nmb_encoder_end(e));
	MUST(nmb_command_buffer_commit(cb));
	nmb_command_buffer_wait(cb, 20000);
	char why[512] = "";
	nmb_command_buffer_error(cb, why, sizeof(why));
	printf("command buffer: status %llu %s\n", (unsigned long long)nmb_command_buffer_status(cb), why);
	if (nmb_command_buffer_status(cb) != 4) return 1;
	bool rings = fetch_pass(queue, scene, nogpu ? NULL : out);
	if (nogpu) {
		printf("%s (calls only)\n", rings && refused == 0 ? "PASS" : "FAIL");
		return !(rings && refused == 0);
	}

	MUST(nmb_texture_get_bytes(mask, left, W, sizeof(left), sizeof(left), whole, 0, 0));
	printf("from the middle:");
	for (int r = 0; r < 128; r += 12)
		printf("  %d: %u a%u m%u", r, out[H / 2][W / 2 + r][1], out[H / 2][W / 2 + r][3], left[H / 2][W / 2 + r]);
	printf("\n");
	uint8_t *in = out[H / 2][W / 2], *near = out[H / 2][W / 2 + 32], *off = out[H / 2][W / 2 + 60];
	bool good = rings && in[1] == 255 && near[1] > 20 && near[1] > off[1] && near[0] == near[1] && near[1] == near[2] && near[3] == 255 &&
	    left[H / 2][W / 2 + 32] < 255 && left[H / 2][W / 2 + 32] < left[H / 2][W / 2 + 60];
	printf("%s\n", good && refused == 0 ? "PASS" : "FAIL");
	return !(good && refused == 0);
}
