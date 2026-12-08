/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Triangle rasterizer for WASM apps (raster_tris).
 *
 * Draws a depth-sorted batch of perspective-correct, textured, Gouraud-shaded
 * triangles into an RGB565 screen and a 16-bit depth buffer. Everything it
 * reads or writes lives in the calling app's linear memory, so it needs no
 * capability: every app offset is bounds- and alignment-checked against that
 * memory, and pixel writes are clamped to the screen the app described.
 *
 * The core (akira_raster_run) is plain C with no Zephyr dependency, so host
 * test builds of an app can compile this file and run the same code.
 */

#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* Job layout shared with apps (all fields 32-bit, offsets into app memory). */
typedef struct {
	uint32_t tris;   /* tris[n]: u32 texture offset + float verts[3][10]   */
	uint32_t keys;   /* keys[n]: {u32 sort key, i32 tris index}, draw order */
	uint32_t n;
	uint32_t screen; /* RGB565, ppr pixels per row                          */
	int32_t ppr;
	uint32_t depth;  /* u16, sw pixels per row                              */
	int32_t sw, sh;
	uint32_t flags;
	float depth_bias;
} akira_raster_job_t;

#define RASTER_CULL    0x1
#define RASTER_DTEST   0x2
#define RASTER_DWRITE  0x4
#define RASTER_LIGHTER 0x8

#define TRIS_STRIDE   124 /* texture offset + 30 floats */
#define TEXTURE_SIZE  12  /* {i32 w, i32 h, u32 pixels offset} */
#define RASTER_MAX_WH 4096

struct raster_target {
	uint16_t *screen;
	uint16_t *depth;
	int32_t ppr, sw, sh, y_min, y_max, y_phase, y_step;
	uint32_t flags;
	float depth_bias;
};

/* Plane-equation gradients per triangle, edge stepping per row, perspective
 * divide every SUB px, fixed-point u/v/depth/colour inside sub-spans. */
#define SUB_SHIFT 4
#define SUB       (1 << SUB_SHIFT)

#define RMIN(a, b)        ((a) < (b) ? (a) : (b))
#define RCLAMP(v, lo, hi) ((v) < (lo) ? (lo) : (v) > (hi) ? (hi) : (v))

static inline int32_t f2fx(float f)
{
	return (int32_t)(f * 65536.0f);
}

/* RGB565 blending; a is the source alpha, 0-255. */
static inline uint16_t color_mix(uint16_t in, int32_t r, int32_t g, int32_t b, int32_t a)
{
	int32_t ir = in >> 11, ig = (in >> 5) & 63, ib = in & 31;

	ir += (r - ir) * a / 255;
	ig += (g - ig) * a / 255;
	ib += (b - ib) * a / 255;
	return (ir << 11) | (ig << 5) | ib;
}

static inline uint16_t color_add(uint16_t in, int32_t r, int32_t g, int32_t b, int32_t a)
{
	int32_t ir = RMIN((in >> 11) + r * a / 255, 31);
	int32_t ig = RMIN(((in >> 5) & 63) + g * a / 255, 63);
	int32_t ib = RMIN((in & 31) + b * a / 255, 31);

	return (ir << 11) | (ig << 5) | ib;
}

/* v[i] = {x, y, z, w, u, v, r, g, b, a}: x/y/z already divided by w. */
static void raster_tri(const struct raster_target *tg, const float v[3][10],
		       const uint16_t *tex, int32_t tw, int32_t th)
{
	if (tg->flags & RASTER_CULL) {
		float signed_area = (v[1][0] - v[0][0]) * (v[2][1] - v[0][1]) -
				    (v[1][1] - v[0][1]) * (v[2][0] - v[0][0]);
		if (signed_area <= 0.0f) {
			return;
		}
	}

	bool is_flat = true;

	for (int k = 6; k < 10; k++) {
		if (v[0][k] != v[1][k] || v[0][k] != v[2][k]) {
			is_flat = false;
		}
	}

	const int32_t sw = tg->sw, sh = tg->sh;
	const float hw = sw * 0.5f, hh = sh * 0.5f;

	/* Screen positions and attributes: q, u*q, v*q, z, (r,g,b,a)*q */
	float px[3], py[3], at[3][8];

	for (int i = 0; i < 3; i++) {
		float q = 1.0f / v[i][3];

		px[i] = v[i][0] * hw + hw;
		py[i] = hh - v[i][1] * hh;
		at[i][0] = q;
		at[i][1] = v[i][4] * q;
		at[i][2] = v[i][5] * q;
		at[i][3] = v[i][2] * 0.5f;
		at[i][4] = v[i][6] * q;
		at[i][5] = v[i][7] * q;
		at[i][6] = v[i][8] * q;
		at[i][7] = v[i][9] * q;
	}
	int nat = is_flat ? 4 : 8;

	int i0 = 0, i1 = 1, i2 = 2, tmp;

	if (py[i1] < py[i0]) { tmp = i0; i0 = i1; i1 = tmp; }
	if (py[i2] < py[i1]) { tmp = i1; i1 = i2; i2 = tmp; }
	if (py[i1] < py[i0]) { tmp = i0; i0 = i1; i1 = tmp; }
	float total_dy = py[i2] - py[i0];

	if (!(total_dy > 0.0f)) {
		return;
	}

	float fys = ceilf(py[i0] - 0.5f), fye = floorf(py[i2] - 0.5f);

	/* Reject and clamp as floats: NaN or huge coordinates never reach an int cast. */
	if (!(fys <= fye) || fys > tg->y_max || fye < tg->y_min) {
		return;
	}
	int32_t y_start = fys > tg->y_min ? (int32_t)fys : tg->y_min;
	int32_t y_end = fye < tg->y_max ? (int32_t)fye : tg->y_max;

	/* first row of this core's interleave (rows where y % y_step == y_phase) */
	y_start += ((tg->y_phase - y_start) % tg->y_step + tg->y_step) % tg->y_step;
	if (y_start > y_end) {
		return;
	}

	float area = (px[1] - px[0]) * (py[2] - py[0]) - (px[2] - px[0]) * (py[1] - py[0]);

	if (area == 0.0f) {
		return;
	}
	float ia = 1.0f / area;
	float dx[8], dy[8];

	for (int k = 0; k < nat; k++) {
		float d1 = at[1][k] - at[0][k], d2 = at[2][k] - at[0][k];

		dx[k] = (d1 * (py[2] - py[0]) - d2 * (py[1] - py[0])) * ia;
		dy[k] = (d2 * (px[1] - px[0]) - d1 * (px[2] - px[0])) * ia;
	}

	const int32_t umax = ((tw - 1) << 16) | 0xffff, vmax = ((th - 1) << 16) | 0xffff;
	const bool dtest = tg->flags & RASTER_DTEST, dwrite = tg->flags & RASTER_DWRITE;
	const bool lighter = tg->flags & RASTER_LIGHTER;
	/* colour as 8.8 multipliers */
	int32_t fr = (int32_t)(v[0][6] * 256.0f), fg = (int32_t)(v[0][7] * 256.0f);
	int32_t fb = (int32_t)(v[0][8] * 256.0f), fa = (int32_t)(255 * v[0][9] + 0.5f);
	const bool flat_opaque = is_flat && !lighter && fa >= 255;

	/* edge slopes x per y */
	float sl02 = (px[i2] - px[i0]) / total_dy;
	float d01 = py[i1] - py[i0], d12 = py[i2] - py[i1];
	float sl01 = d01 > 0.0f ? (px[i1] - px[i0]) / d01 : 0.0f;
	float sl12 = d12 > 0.0f ? (px[i2] - px[i1]) / d12 : 0.0f;

	for (int32_t y = y_start; y <= y_end; y += tg->y_step) {
		float fy = y + 0.5f;
		float xa = px[i0] + (fy - py[i0]) * sl02;
		float xb = fy < py[i1] ? px[i0] + (fy - py[i0]) * sl01 : px[i1] + (fy - py[i1]) * sl12;

		if (xa > xb) {
			float s = xa;

			xa = xb;
			xb = s;
		}
		float fxs = ceilf(xa - 0.5f), fxe = floorf(xb - 0.5f);

		if (!(fxs <= fxe) || fxe < 0.0f || fxs > (float)(sw - 1)) {
			continue;
		}
		int32_t x_s = fxs > 0.0f ? (int32_t)fxs : 0;
		int32_t x_e = fxe < (float)(sw - 1) ? (int32_t)fxe : sw - 1;

		/* attributes at pixel centre (x_s + 0.5, fy) */
		float ox = (x_s + 0.5f) - px[0], oy = fy - py[0];
		float q = at[0][0] + dx[0] * ox + dy[0] * oy;
		float uq = at[0][1] + dx[1] * ox + dy[1] * oy;
		float vq = at[0][2] + dx[2] * ox + dy[2] * oy;
		float z = at[0][3] + dx[3] * ox + dy[3] * oy;
		float cq[4];

		if (!is_flat) {
			for (int k = 0; k < 4; k++) {
				cq[k] = at[0][4 + k] + dx[4 + k] * ox + dy[4 + k] * oy;
			}
		}

		/* depth as 16.12 fixed, linear across the span */
		float d0 = RCLAMP(z + tg->depth_bias, 0.0f, 1.0f) * 65535.0f;
		float zend = z + dx[3] * (x_e - x_s);
		float d1 = RCLAMP(zend + tg->depth_bias, 0.0f, 1.0f) * 65535.0f;
		int32_t len = x_e - x_s;
		int32_t dfx = (int32_t)(d0 * 4096.0f);
		int32_t dstep = len ? (int32_t)((d1 - d0) * 4096.0f) / len : 0;

		uint16_t *sp = tg->screen + tg->ppr * y + x_s;
		uint16_t *dp = tg->depth + sw * y + x_s;

		float iq = 1.0f / q;
		int32_t u = RCLAMP(f2fx(uq * iq), 0, umax), vv = RCLAMP(f2fx(vq * iq), 0, vmax);
		int32_t cr = fr, cg = fg, cb = fb, ca = fa, dcr = 0, dcg = 0, dcb = 0, dca = 0;

		if (!is_flat) {
			cr = (int32_t)(cq[0] * iq * 65536.0f);
			cg = (int32_t)(cq[1] * iq * 65536.0f);
			cb = (int32_t)(cq[2] * iq * 65536.0f);
			ca = (int32_t)(cq[3] * iq * 255.0f * 256.0f);
		}

		for (int32_t x = 0; x <= len;) {
			int32_t n = len + 1 - x;

			if (n > SUB) {
				n = SUB;
			}
			/* node at end of this sub-span */
			q += dx[0] * n;
			uq += dx[1] * n;
			vq += dx[2] * n;
			iq = 1.0f / q;
			int32_t u1 = RCLAMP(f2fx(uq * iq), 0, umax), v1 = RCLAMP(f2fx(vq * iq), 0, vmax);
			int32_t du, dv;

			if (n == SUB) {
				du = (u1 - u) >> SUB_SHIFT;
				dv = (v1 - vv) >> SUB_SHIFT;
			} else {
				du = (u1 - u) / n;
				dv = (v1 - vv) / n;
			}
			if (!is_flat) {
				for (int k = 0; k < 4; k++) {
					cq[k] += dx[4 + k] * n;
				}
				int32_t r1 = (int32_t)(cq[0] * iq * 65536.0f);
				int32_t g1 = (int32_t)(cq[1] * iq * 65536.0f);
				int32_t b1 = (int32_t)(cq[2] * iq * 65536.0f);
				int32_t a1 = (int32_t)(cq[3] * iq * 255.0f * 256.0f);

				dcr = (r1 - cr) / n;
				dcg = (g1 - cg) / n;
				dcb = (b1 - cb) / n;
				dca = (a1 - ca) / n;
			}
			if (flat_opaque) {
				/* Most pixels: same result as the loop below, without the
				 * colour steps and blend selection. */
				for (int32_t e = x + n; x < e; x++) {
					uint16_t depth = (uint16_t)(dfx >> 12);

					if (!dtest || depth <= dp[x]) {
						uint16_t texel = tex[(vv >> 16) * tw + (u >> 16)];

						if (texel) {
							sp[x] = ((((texel >> 11) * fr) >> 8) << 11) |
								(((((texel >> 5) & 63) * fg) >> 8) << 5) |
								(((texel & 31) * fb) >> 8);
							if (dwrite) {
								dp[x] = depth;
							}
						}
					}
					dfx += dstep;
					u += du;
					vv += dv;
				}
				u = u1;
				vv = v1;
				continue;
			}
			for (int32_t e = x + n; x < e; x++) {
				uint16_t depth = (uint16_t)(dfx >> 12);

				if (!dtest || depth <= dp[x]) {
					/* u, vv stay in [0, umax/vmax]: steps between two
					 * clamped nodes cannot overshoot either end. */
					uint16_t texel = tex[(vv >> 16) * tw + (u >> 16)];

					if (texel) {
						int32_t r, g, bb, al;

						if (is_flat) {
							r = ((texel >> 11) * fr) >> 8;
							g = (((texel >> 5) & 63) * fg) >> 8;
							bb = ((texel & 31) * fb) >> 8;
							al = fa;
						} else {
							r = ((texel >> 11) * (cr >> 8)) >> 8;
							g = (((texel >> 5) & 63) * (cg >> 8)) >> 8;
							bb = ((texel & 31) * (cb >> 8)) >> 8;
							al = ca >> 8;
						}
						sp[x] = lighter ? color_add(sp[x], r, g, bb, al)
							: al >= 255 ? (r << 11) | (g << 5) | bb
							: color_mix(sp[x], r, g, bb, al);
						if (dwrite) {
							dp[x] = depth;
						}
					}
				}
				dfx += dstep;
				u += du;
				vv += dv;
				cr += dcr;
				cg += dcg;
				cb += dcb;
				ca += dca;
			}
			u = u1;
			vv = v1;
		}
	}
}

/* [off, off + len) lies in app memory and off is align-aligned. */
static inline bool in_mem(uint64_t mem_size, uint32_t off, uint64_t len, uint32_t align)
{
	return (off & (align - 1)) == 0 && off <= mem_size && len <= mem_size - off;
}

/*
 * Draw job->n triangles in key order, only rows where y % y_step == y_phase.
 * base: native address of app offset 0; mem_size: app memory size in bytes.
 * Returns the number of triangles visited, or -EINVAL.
 */
int akira_raster_run(uintptr_t base, uint64_t mem_size, const akira_raster_job_t *job,
		     int32_t y_phase, int32_t y_step)
{
	const int32_t sw = job->sw, sh = job->sh, ppr = job->ppr;
	const uint32_t n = job->n;

	if (sw < 1 || sh < 1 || sw > RASTER_MAX_WH || sh > RASTER_MAX_WH ||
	    ppr < sw || ppr > RASTER_MAX_WH || n > 65536 ||
	    !in_mem(mem_size, job->tris, (uint64_t)n * TRIS_STRIDE, 4) ||
	    !in_mem(mem_size, job->keys, (uint64_t)n * 8, 4) ||
	    !in_mem(mem_size, job->screen, ((uint64_t)ppr * (sh - 1) + sw) * 2, 2) ||
	    !in_mem(mem_size, job->depth, (uint64_t)sw * sh * 2, 2) ||
	    y_step < 1 || y_phase < 0 || y_phase >= y_step) {
		return -EINVAL;
	}

	struct raster_target tg = {
		.screen = (uint16_t *)(base + job->screen),
		.depth = (uint16_t *)(base + job->depth),
		.ppr = ppr, .sw = sw, .sh = sh,
		.y_min = 0, .y_max = sh - 1, .y_phase = y_phase, .y_step = y_step,
		.flags = job->flags,
		.depth_bias = job->depth_bias,
	};
	const int32_t *keys = (const int32_t *)(base + job->keys);

	for (uint32_t i = 0; i < n; i++) {
		uint32_t idx = (uint32_t)keys[i * 2 + 1];

		if (idx >= n) {
			return -EINVAL;
		}
		const uint8_t *t = (const uint8_t *)(base + job->tris + idx * TRIS_STRIDE);
		uint32_t tex_off = *(const uint32_t *)t;

		if (!in_mem(mem_size, tex_off, TEXTURE_SIZE, 4)) {
			return -EINVAL;
		}
		const int32_t *texture = (const int32_t *)(base + tex_off);
		int32_t tw = texture[0], th = texture[1];
		uint32_t pix_off = (uint32_t)texture[2];

		if (tw < 1 || th < 1 || tw > RASTER_MAX_WH || th > RASTER_MAX_WH ||
		    !in_mem(mem_size, pix_off, (uint64_t)tw * th * 2, 2)) {
			return -EINVAL;
		}
		raster_tri(&tg, (const float (*)[10])(t + 4), (const uint16_t *)(base + pix_off),
			   tw, th);
	}
	return (int)n;
}

#ifdef __ZEPHYR__
#include <wasm_export.h>
#include <akira_native_registry.h>
#include <zephyr/kernel.h>

static K_THREAD_STACK_DEFINE(raster_stack, 2048);
static struct k_thread raster_thread;
static k_tid_t raster_tid;
static K_MUTEX_DEFINE(raster_lock);
static K_SEM_DEFINE(raster_go, 0, 1);
static K_SEM_DEFINE(raster_done, 0, 1);
static struct raster_work {
	uintptr_t base;
	uint64_t mem_end;
	const akira_raster_job_t *job;
	int ret;
} raster_work;

static void raster_worker(void *a, void *b, void *c)
{
	for (;;) {
		k_sem_take(&raster_go, K_FOREVER);
		raster_work.ret = akira_raster_run(raster_work.base, raster_work.mem_end,
						   raster_work.job, 1, 2);
		k_sem_give(&raster_done);
	}
}

static int akira_native_raster_tris(wasm_exec_env_t exec_env, const void *job_buf,
				    uint32_t job_size)
{
	wasm_module_inst_t inst = wasm_runtime_get_module_inst(exec_env);
	akira_raster_job_t job;
	uint64_t mem_end;
	uint8_t *base;

	if (job_size != sizeof(job) ||
	    !wasm_runtime_get_app_addr_range(inst, 0, NULL, &mem_end) ||
	    !(base = wasm_runtime_addr_app_to_native(inst, 0))) {
		return -EINVAL;
	}
	memcpy(&job, job_buf, sizeof(job));

	/* A worker on the other core draws the odd rows while this thread draws the even ones. */
	k_mutex_lock(&raster_lock, K_FOREVER);
	if (!raster_tid) {
		raster_tid = k_thread_create(&raster_thread, raster_stack,
					     K_THREAD_STACK_SIZEOF(raster_stack), raster_worker,
					     NULL, NULL, NULL, CONFIG_AKIRA_WASM_APP_PRIORITY, 0,
					     K_FOREVER);
		k_thread_name_set(raster_tid, "raster");
		k_thread_start(raster_tid);
	}
	raster_work = (struct raster_work){ (uintptr_t)base, mem_end, &job, 0 };
	k_sem_give(&raster_go);
	int ret = akira_raster_run((uintptr_t)base, mem_end, &job, 0, 2);

	k_sem_take(&raster_done, K_FOREVER);
	if (raster_work.ret < 0) {
		ret = raster_work.ret;
	}
	k_mutex_unlock(&raster_lock);
	return ret;
}

static const NativeSymbol akira_raster_natives[] = {
	{"raster_tris", (void *)akira_native_raster_tris, "(*~)i", NULL},
};
AKIRA_NATIVE_API_DEFINE(akira_raster_api, "env", akira_raster_natives);
#endif
