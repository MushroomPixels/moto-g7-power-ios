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

#define OM_PERF_VERSION 2u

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
};

#endif
