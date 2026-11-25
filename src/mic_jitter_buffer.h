/**
 * @file src/mic_jitter_buffer.h
 * @brief Declarations for the drift-compensating microphone jitter buffer.
 */
#pragma once

// standard includes
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace audio {
  /**
   * @brief Single-producer single-consumer jitter buffer for mono microphone samples.
   *
   * Absorbs bursty delivery from the network and slow drift between the client's capture
   * clock and the consumer's device clock. Drift is corrected by dropping or duplicating one
   * sample at a time through a short crossfade; gross overflow resyncs to the target latency
   * and underrun re-buffers to the target before resuming. Audio fades in over 2.5 ms whenever it
   * starts, ramps to silence over 2.5 ms when it stops, and blends from the last delivered sample over
   * 2.5 ms after an overflow resync, so these transitions do not step.
   *
   * Threading contract: push() and reset() are called only from the producer thread, pull()
   * only from the consumer thread; reset() is applied by the consumer at the start of its next pull().
   */
  class mic_jitter_buffer_t {
  public:
    /**
     * @brief Construct the buffer and allocate all storage.
     *
     * @param sample_rate Sample rate in hertz.
     * @param target Latency the buffer converges to.
     * @param max Occupancy above which push() discards the oldest audio down to `target`.
     * @throws std::invalid_argument If the configuration is not positive or `target` exceeds `max`.
     */
    explicit mic_jitter_buffer_t(int sample_rate = 48000, std::chrono::milliseconds target = std::chrono::milliseconds {20}, std::chrono::milliseconds max = std::chrono::milliseconds {40});

    mic_jitter_buffer_t(const mic_jitter_buffer_t &) = delete;
    mic_jitter_buffer_t &operator=(const mic_jitter_buffer_t &) = delete;

    /**
     * @brief Queue decoded samples. Producer thread only.
     *
     * @param samples Samples to append.
     */
    void push(std::span<const float> samples);

    /**
     * @brief Fill `out` with buffered audio, or silence when none is available. Consumer thread only.
     *
     * Real-time safe: no locks, allocation, logging or exceptions.
     *
     * @param out Destination buffer.
     */
    void pull(std::span<float> out) noexcept;

    /**
     * @brief Drop all queued audio and wait for the target to fill again. Producer thread only.
     */
    void reset();

    /**
     * @brief Audio currently queued for the consumer.
     *
     * @return Queued duration.
     */
    std::chrono::microseconds queued() const noexcept;

    /**
     * @brief Number of times the consumer ran dry after playback had started.
     *
     * @return Underrun count.
     */
    std::uint64_t underruns() const noexcept;

    /**
     * @brief Number of events in which push() discarded audio; repeated discards before the next pull count once.
     *
     * @return Overflow count.
     */
    std::uint64_t overflows() const noexcept;

  private:
    enum class state_e {
      idle,  ///< Not started or reset; silence without counting underruns.
      buffering,  ///< Recovering from an underrun.
      playing,  ///< Delivering audio.
    };

    float sample_at(std::uint64_t position) const noexcept;
    void copy_out(std::uint64_t position, float *dest, std::size_t count) const noexcept;
    void write_in(std::uint64_t position, const float *src, std::size_t count) noexcept;
    void render_silence(std::span<float> out) noexcept;
    void apply_fade_in(std::span<float> audio) noexcept;

    const int sample_rate_;
    const std::uint64_t target_samples_;
    const std::uint64_t max_samples_;
    const std::uint64_t capacity_;
    const std::uint64_t mask_;
    const std::uint64_t crossfade_samples_;
    const std::uint64_t adjust_interval_;
    const std::uint64_t fade_samples_;
    const double high_watermark_;
    const double low_watermark_;
    const double smoothing_samples_;
    std::unique_ptr<float[]> ring_;

    // Positions are monotonically increasing sample counts; ring slots are position & mask_.
    alignas(64) std::atomic<std::uint64_t> write_pos_ {0};  ///< Written by the producer.
    alignas(64) std::atomic<std::uint64_t> read_pos_ {0};  ///< Published by the consumer.
    alignas(64) std::atomic<std::uint64_t> skip_to_ {0};  ///< Producer-requested minimum read position.
    std::atomic<std::uint64_t> reset_seq_ {0};
    std::atomic<std::uint64_t> underruns_ {0};
    std::atomic<std::uint64_t> overflows_ {0};
    std::atomic<bool> pull_active_ {false};
    std::atomic<std::uint64_t> pulls_ {0};  ///< Consumer pull count, used to group overflows into events.

    // Producer-owned state.
    alignas(64) std::uint64_t overflow_pull_mark_ = ~std::uint64_t {0};

    // Consumer-owned state.
    alignas(64) std::uint64_t read_ = 0;
    std::uint64_t pull_count_ = 0;
    std::uint64_t reset_seen_ = 0;
    state_e state_ = state_e::idle;
    double smoothed_ = 0.0;
    std::uint64_t since_adjust_ = 0;
    std::uint64_t crossfade_pos_ = 0;
    int crossfade_dir_ = 0;  ///< +1 drops a sample, -1 duplicates one, 0 when inactive.
    std::uint64_t fade_in_pos_ = 0;  ///< Blend progress from fade_from_; complete once it reaches fade_samples_.
    float fade_from_ = 0.0f;  ///< Value the blend starts from: silence when audio starts, the last delivered sample on resync.
    std::uint64_t ramp_remaining_ = 0;  ///< Samples left in the ramp from the last delivered sample to silence.
    bool ramp_pending_ = false;  ///< Audio just stopped; the ramp starts from the last delivered sample.
    float ramp_from_ = 0.0f;
    float last_out_ = 0.0f;
  };
}  // namespace audio
