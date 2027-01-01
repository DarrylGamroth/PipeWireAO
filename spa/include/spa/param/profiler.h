/* Simple Plugin API */
/* SPDX-FileCopyrightText: Copyright © 2020 Wim Taymans */
/* SPDX-License-Identifier: MIT */

#ifndef SPA_PARAM_PROFILER_H
#define SPA_PARAM_PROFILER_H

#include <spa/param/param.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * \addtogroup spa_param
 * \{
 */

/** properties for SPA_TYPE_OBJECT_Profiler */
enum spa_profiler {
	SPA_PROFILER_START,

	SPA_PROFILER_START_Driver	= 0x10000,	/**< driver related profiler properties */
	SPA_PROFILER_info,				/**< Generic info, counter and CPU load,
							  * (Struct(
							  *      Long : counter,
							  *      Float : cpu_load fast,
							  *      Float : cpu_load medium,
							  *      Float : cpu_load slow),
							  *      Int : xrun-count))  */
	SPA_PROFILER_clock,				/**< clock information
							  *  (Struct(
							  *      Int : clock flags,
							  *      Int : clock id,
							  *      String: clock name,
							  *      Long : clock nsec,
							  *      Fraction : clock rate,
							  *      Long : clock position,
							  *      Long : clock duration,
							  *      Long : clock delay,
							  *      Double : clock rate_diff,
							  *      Long : clock next_nsec,
							  *      Int : transport_state,
							  *      Int : clock cycle,
							  *      Long : xrun duration)) */
	SPA_PROFILER_driverBlock,			/**< generic driver info block
							  *  (Struct(
							  *      Int : driver_id,
							  *      String : name,
							  *      Long : driver prev_signal,
							  *      Long : driver signal,
							  *      Long : driver awake,
							  *      Long : driver finish,
							  *      Int : driver status,
							  *      Fraction : latency,
							  *      Int : xrun_count,
							  *      Int : pending,
							  *      Int : required))  */

	SPA_PROFILER_START_Follower	= 0x20000,	/**< follower related profiler properties */
	SPA_PROFILER_followerBlock,			/**< generic follower info block
							  *  (Struct(
							  *      Int : id,
							  *      String : name,
							  *      Long : prev_signal,
							  *      Long : signal,
							  *      Long : awake,
							  *      Long : finish,
							  *      Int : status,
							  *      Fraction : latency,
							  *      Int : xrun_count,
							  *      Bool : async,
							  *      Int : pending,
							  *      Int : required))  */
	SPA_PROFILER_followerClock,			/**< follower clock information
							  *  (Struct(
							  *      Int : clock id,
							  *      String: clock name,
							  *      Long : clock nsec,
							  *      Fraction : clock rate,
							  *      Long : clock position,
							  *      Long : clock duration,
							  *      Long : clock delay,
							  *      Double : clock rate_diff,
							  *      Long : clock next_nsec,
							  *      Long : xrun duration)) */
	SPA_PROFILER_START_CUSTOM	= 0x1000000,
	SPA_PROFILER_nodeTiming,	/**< Struct(Int node id, Long object serial, Bytes timing batch) */
};

/** Single-writer timing buffer. Words 0..3 are kind, paused, period (ns)
 * or label count, and release-published record count. The owner and up to
 * 64 labels occupy 128 bytes each (name and optional descriptor, both NUL
 * terminated). Each record contains five atomic uint64_t words. Publish
 * whole invocations together, up to 67 records plus FGN GPU detail.
 * The profiler sends only
 * used labels and committed records, replacing words 1 and 3 with first
 * and exclusive end indices. Like SPA PODs these are native endian.
 * WFS records: generation, sequence, acquisition, publication, receipt.
 * Stage records: invocation, label, start, finish, result. Times in ns.
 * Result (duration_ns << 8) | 7 indicates a measured CUDA replay.
 * Children follow in the same invocation. Tag 8 uses the first label,
 * CUDA start/end offsets, and (last_label << 8) | 8 for fused ranges.
 * FGN tags 11 and 12 give host launch and launch return to sync completion
 * in monotonic ns. Tags 13 and 14 give setup and readback in CUDA offsets.
 * Optional first record: invocation, sequence, Header PTS, generation, 9.
 * Optional next record: invocation, 0, signal, awake, 10. The filter supplies
 * signal and awake in two extra words after the ring during process only. */
enum spa_profiler_timing {
	SPA_PROFILER_TIMING_WFS = 1,
	SPA_PROFILER_TIMING_FGN,
	SPA_PROFILER_TIMING_JULIA,
	SPA_PROFILER_TIMING_LATENCY,
	SPA_PROFILER_TIMING_HISTOGRAM,
};
/** Latest cumulative WFS histogram, independent of the optional trace.
 * Words 0..3: kind, revision (odd during publication), period ns, reserved.
 * Words 4..19: immutable NUL-terminated source. Words 20..31: generation,
 * sequence, acquired ns, received ns (0 if missing), received count, late,
 * missing, overflow, p50, p99, p99.9 and exact in-range max in ns.
 * Remaining words: counts, eight bins per octave from 1 ns to 10 s.
 * Publish each mutable word atomically with release ordering. */
#define SPA_PROFILER_LATENCY_WORDS (32u + 266u)
/** Optional extension to the cumulative snapshot. Two blocks in order,
 * trailing 10 s and 60 s. Each begins with the covered duration in ns,
 * followed by the same eight fields and 266 bins as words 24..297.
 * All three distributions share one publication revision. */
#define SPA_PROFILER_LATENCY_WINDOW_WORDS (9u + 266u)
#define SPA_PROFILER_LATENCY_EXTENDED_WORDS (SPA_PROFILER_LATENCY_WORDS + 2u * SPA_PROFILER_LATENCY_WINDOW_WORDS)
/** Optional HDR interval history following the two rolling summaries.
 * Word 848 is the total number of words in use, including the prefix.
 * Up to eight whole intervals follow, newest first. Each consists of
 * monotonic start and end (ns), timed, late, missing and overflow counts,
 * then number of pairs and that many (lowest equivalent ns, count) pairs
 * from the three-digit HDR interval. Zero pairs for nonzero timed count
 * indicates unavailable detail. Only used words are transmitted. */
#define SPA_PROFILER_LATENCY_HDR_WORDS (SPA_PROFILER_LATENCY_EXTENDED_WORDS + 1u + 2048u)
/* In an attached detail ring the main loop owns word 1. Producers
 * atomically read it once per invocation and skip tracing when nonzero.
 * In a transmitted batch this word is the first record index instead. */
#define SPA_PROFILER_TIMING_SLOTS 16384u
#define SPA_PROFILER_FGN_GPU_RECORDS (64u + 4u)
#define SPA_PROFILER_TIMING_HEADER (4u + 65u * 16u)
#define SPA_PROFILER_TIMING_WORDS (SPA_PROFILER_TIMING_HEADER + SPA_PROFILER_TIMING_SLOTS * 5u)
#define SPA_PROFILER_STAGE_WORDS (SPA_PROFILER_TIMING_WORDS + 2u)
/** Filter-owned recording uses caller-provided scratch after the two
 * activation timestamps. The serialized callback writes elapsed ns + 1
 * for successful calls, zero for absent samples. Slot zero is the fused
 * group, slots 1..64 follow the dictionary. The filter consumes and clears
 * the slots on return. These words are never transmitted. */
#define SPA_PROFILER_STAGE_HISTOGRAM_WORDS (SPA_PROFILER_STAGE_WORDS + 65u)
/** SPA_PROFILER_TIMING_HISTOGRAM, one cumulative snapshot per series.
 * Words 0..3 hold kind, controller kind, series index and dictionary size
 * including the three reserved entries (callback, signal to awake, fused).
 * Words 4..9 hold in-range count, p50, p99, p99.9, exact maximum in ns and
 * overflow count. Two 128-byte dictionary slots follow (owner, series),
 * then 266 counts using the latency histogram's eight bins per octave.
 * After the owner's fused=N metadata, N optional C strings name the stages. */
#define SPA_PROFILER_HISTOGRAM_WORDS (10u + 32u + 266u)
#define SPA_PROFILER_TIMING_MAX_BYTES 49152u


/**
 * \}
 */

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* SPA_PARAM_PROFILER_H */
