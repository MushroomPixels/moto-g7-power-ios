/*
 * OceanMetal's CPU-side counters (always on: relaxed atomic adds and
 * mach_absolute_time, a few per draw). -[OceanMTLDevice oceanPerfCounters]
 * returns a pointer to the live struct; mtl-probe's CA frame timing
 * subtracts two snapshots and prints per-frame stage times
 * (mtl-probe-ca.c). Ticks are mach_absolute_time units (tb_numer /
 * tb_denom ns per tick).
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_PERF_H
#define OM_PERF_H

#define OM_PERF_VERSION 3u

struct om_perf {
	uint32_t version, size;
	uint32_t tb_numer, tb_denom;
	/* om_note (every OceanMetal method): calls, frame walks (an entry that can still log), return
	 * addresses classified with dladdr (once per address now), time inside om_note */
	uint64_t note_calls, note_walks, note_dladdr, note_ticks;
	/* objects: command buffers and render encoders made, and the time in those methods */
	uint64_t cb_new, cb_new_ticks, renc_new, renc_new_ticks;
	/* render encoder setters (render.c) and those that rebound what the slot already held */
	uint64_t set_calls, set_same;
	/* M8 draws: count, whole m8_draw, the emitter inside it (om_m8_emit_ex), resources newly held
	 * by the command buffer (per encoder and object) */
	uint64_t draws, draw_ticks, emit_ticks, holds;
	/* commit on the calling thread (cb_commit .. return) */
	uint64_t commits, commit_ticks;
	/* GPU ranges started (s_submit, under the scheduler lock, on the committing or completion
	 * thread): total, the pre-GPU sync (flush_targets) and its OGPU_SYNC / WRITE ioctls, the IB
	 * copy into the ring (bytes) or none (the stream is GPU memory: referenced), the submit ioctl */
	uint64_t submits, submit_ticks, flush_ticks, flush_ioctls, copy_bytes, copy_ticks, zero_copy, ioctl_ticks;
	uint64_t ring_full;             /* om_ibring_alloc had to wait for an earlier submit */
	/* completion thread: loop iterations, OGPU_WAITs, the post-GPU sync (invalidate / read back)
	 * and its ioctls, cb_finish, command buffers retired, wake-ups commit signalled */
	uint64_t ct_loops, ct_kwaits, post_ticks, post_ioctls, finish_ticks, retired, wake_signals;
	/* waitUntilCompleted: calls and time blocked */
	uint64_t wait_calls, wait_ticks;
	/* M8 draws whose pipeline's FS is a generic function-constant fallback (library.c om_fc_fallback) */
	uint64_t fallback_draws;
	/* growable streams (cmdbuf.c cb_stream_chain): chunks started because one was full; imports
	 * a SUBMIT2 list had no room for (OGPU_MAXRES), cleaned by the driver instead */
	uint64_t stream_chains, res_unlisted;
	/* version 3: what else CoreAnimation's frames cost in the driver (the frame line's "frame CPU:"
	 * line, cmdbuf.c fl_emit + omperf.c). Setters: time in the bind code (render.c, without
	 * om_note); set*Bytes calls, bytes, and calls whose bytes equalled what the slot held (no copy) */
	uint64_t set_ticks, bytes_calls, bytes_bytes, bytes_same;
	/* arena buffers (set*Bytes data, border colours, texture tables) newly allocated (pool empty) */
	uint64_t arena_new;
	/* device / texture methods (omperf.c times them around the implementation, om_note included):
	 * newTextureWithDescriptor:, newTextureWithDescriptor:iosurface:plane: (with its OGPU_IMPORT),
	 * newBuffer*, newRenderPipelineState*, newFunction*, replaceRegion: */
	uint64_t tex_new, tex_new_ticks, tex_surf, tex_surf_ticks, buf_new, buf_new_ticks;
	uint64_t pso_new, pso_ticks, fn_new, fn_ticks, upload_calls, upload_ticks;
	/* IOSurface imports (OGPU_IMPORT ioctls, life.c) and their frees (OGPU_FREE of an import) */
	uint64_t imports, import_ticks, import_frees, import_free_ticks;
	/* commit before the GPU work is queued (the import cache tick, the queue-room check), and the
	 * committing thread's waits for the scheduler lock (held by the completion thread across
	 * OGPU_SUBMIT2 / the post-GPU sync) */
	uint64_t precommit_ticks, sched_waits, sched_wait_ticks;
	/* log lines written (line_emit: /dev/console or os_log) and the time in the write */
	uint64_t log_lines, log_ticks;
	/* blit.c: copies the 2D engine did inside the GPU stream, blit operations left to CPU steps;
	 * cmdbuf.c: CPU steps run (blits) and their time (the GPU is drained around each) */
	uint64_t blit_gpu, blit_cpu, cpu_steps, cpu_step_ticks;
	/* render.c: draws that got the framebuffer-fetch barrier (oa5_fs_reads_fb) */
	uint64_t fb_barriers;
	/* cmdbuf.c s_submit: imports only read by the GPU range (each listing), and those left out of
	 * the kernel's clean because their IOSurface seed had not changed since the last clean
	 * (OCEANMETAL_SEED_SKIP=1), with their bytes */
	uint64_t res_read_imports, res_seed_skips, res_seed_skip_bytes;
	/* render.c m8_draw_body, where a draw's time goes besides the emitter: the bindings (buffer /
	 * texture views, keeping each resource with the command buffer), the arena tables (border
	 * colours, texture tables) */
	uint64_t draw_bind_ticks, draw_table_ticks;
	/* waitUntilCompleted (cb_wait, docs/60fps-plan.md section 12): calls on a command buffer
	 * already completed (no wait), calls that blocked 1 ms or more; texture waitUntilComplete
	 * (resource SPI, CoreAnimation's finish_image with CA_FORCE_RESOURCE_SYNC) */
	uint64_t wait_done_calls, wait_long_calls, tex_wait_calls;
	/* API 5 GPU-only hints: SUBMIT2 entries sent with OGPU_RES_GPU_ONLY and their bytes; post-GPU
	 * invalidates sent with OGPU_SYNC_SWAP (the kernel leaves those of swap surfaces out) */
	uint64_t go_hinted, go_hint_bytes, go_swap_invals, go_swap_bytes;
	/* render.c: continued draws whose FS reads the render target but whose rectangle overlaps
	 * nothing drawn since the last colour flush: no framebuffer-fetch barrier (om_fbw_need,
	 * OCEANMETAL_FB_OVERLAP); blit.c: of blit_cpu, the generateMipmapsForTexture: and
	 * fillBuffer: steps (the rest are copies the 2D engine cannot address) */
	uint64_t fb_skipped, blit_cpu_mips, blit_cpu_fills;
};

#endif
