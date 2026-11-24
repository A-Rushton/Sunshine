/**
 * @file src/platform/macos/virtual_mic_driver/loopback_ring.h
 * @brief Lock-free single-producer, single-consumer ring indexed by device sample time.
 *
 * Each slot remembers the sample time it was written for, so a read returns audio only for frames written at
 * exactly that time and silence for everything else. The read position therefore depends only on the sample
 * time requested, never on how the producer and consumer threads are interleaved.
 */
#pragma once

#include <stdatomic.h>
#include <stdint.h>

#define VMIC_RING_CAPACITY_FRAMES 9600
#define VMIC_LOOPBACK_OFFSET_FRAMES 480

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Fixed-capacity ring with embedded storage. Zero-initialised storage is an empty ring.
 */
typedef struct vmic_ring {
  _Atomic(uint64_t) stamps[VMIC_RING_CAPACITY_FRAMES];  ///< Sample time + 1 of the slot's frame; 0 when empty.
  _Atomic(float) samples[VMIC_RING_CAPACITY_FRAMES];
} vmic_ring;

/**
 * @brief Empties the ring. Must not run concurrently with any other call on the ring.
 */
void vmic_ring_init(vmic_ring *r);

/**
 * @brief Stores frames for sample times [sample_time, sample_time + frames). Producer only.
 */
void vmic_ring_write(vmic_ring *r, const float *src, uint32_t frames, uint64_t sample_time);

/**
 * @brief Loads frames for sample times [sample_time, sample_time + frames). Consumer only.
 *
 * Any frame not written for its exact sample time, or overwritten since, reads as 0.0f.
 */
void vmic_ring_read(vmic_ring *r, float *dst, uint32_t frames, uint64_t sample_time);

/**
 * @brief Drops all stored frames.
 *
 * Safe alongside a concurrent read or write; frames a concurrent write stores for their own sample times may survive.
 */
void vmic_ring_clear(vmic_ring *r);

#ifdef __cplusplus
}
#endif
