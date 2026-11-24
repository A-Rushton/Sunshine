/**
 * @file src/platform/macos/virtual_mic_driver/loopback_ring.c
 * @brief Lock-free single-producer, single-consumer ring indexed by device sample time.
 *
 * Slots follow a per-slot sequence lock: the producer invalidates a slot's stamp before replacing its sample and
 * publishes the new stamp afterwards, and the consumer rejects any sample whose stamp changed while it was read.
 */
#include "loopback_ring.h"

static uint32_t slot_for(uint64_t sample_time) {
  return (uint32_t) (sample_time % VMIC_RING_CAPACITY_FRAMES);
}

static uint32_t next_slot(uint32_t slot) {
  return slot + 1 == VMIC_RING_CAPACITY_FRAMES ? 0 : slot + 1;
}

void vmic_ring_init(vmic_ring *r) {
  for (uint32_t slot = 0; slot < VMIC_RING_CAPACITY_FRAMES; ++slot) {
    atomic_store_explicit(&r->stamps[slot], 0, memory_order_relaxed);
    atomic_store_explicit(&r->samples[slot], 0.0f, memory_order_relaxed);
  }
}

void vmic_ring_write(vmic_ring *r, const float *src, uint32_t frames, uint64_t sample_time) {
  // Only the newest lap of a write larger than the ring can survive, so skip the frames it would overwrite.
  if (frames > VMIC_RING_CAPACITY_FRAMES) {
    const uint32_t skipped = frames - VMIC_RING_CAPACITY_FRAMES;
    src += skipped;
    sample_time += skipped;
    frames = VMIC_RING_CAPACITY_FRAMES;
  }

  const uint32_t first = slot_for(sample_time);
  uint32_t slot = first;
  for (uint32_t i = 0; i < frames; ++i, slot = next_slot(slot)) {
    atomic_store_explicit(&r->stamps[slot], 0, memory_order_relaxed);
  }
  atomic_thread_fence(memory_order_release);
  slot = first;
  for (uint32_t i = 0; i < frames; ++i, slot = next_slot(slot)) {
    atomic_store_explicit(&r->samples[slot], src[i], memory_order_relaxed);
  }
  atomic_thread_fence(memory_order_release);
  slot = first;
  for (uint32_t i = 0; i < frames; ++i, slot = next_slot(slot)) {
    atomic_store_explicit(&r->stamps[slot], sample_time + i + 1, memory_order_relaxed);
  }
}

void vmic_ring_read(vmic_ring *r, float *dst, uint32_t frames, uint64_t sample_time) {
  const uint32_t first = slot_for(sample_time);
  uint32_t slot = first;
  for (uint32_t i = 0; i < frames; ++i, slot = next_slot(slot)) {
    const uint64_t stamp = atomic_load_explicit(&r->stamps[slot], memory_order_acquire);
    dst[i] = stamp == sample_time + i + 1 ? atomic_load_explicit(&r->samples[slot], memory_order_relaxed) : 0.0f;
  }
  atomic_thread_fence(memory_order_acquire);
  slot = first;
  for (uint32_t i = 0; i < frames; ++i, slot = next_slot(slot)) {
    if (atomic_load_explicit(&r->stamps[slot], memory_order_relaxed) != sample_time + i + 1) {
      dst[i] = 0.0f;
    }
  }
}

void vmic_ring_clear(vmic_ring *r) {
  for (uint32_t slot = 0; slot < VMIC_RING_CAPACITY_FRAMES; ++slot) {
    atomic_store_explicit(&r->stamps[slot], 0, memory_order_relaxed);
  }
}
