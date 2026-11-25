/**
 * @file src/mic_jitter_buffer.cpp
 * @brief Definitions for the drift-compensating microphone jitter buffer.
 */
// standard includes
#include <algorithm>
#include <bit>
#include <cstring>
#include <stdexcept>

// local includes
#include "mic_jitter_buffer.h"

namespace audio {
  namespace {
    constexpr double kWatermarkSeconds = 0.005;
    constexpr double kSmoothingSeconds = 0.5;
    constexpr int kFadeDivisor = 400;  // 2.5 ms

    std::uint64_t samples_for(int sample_rate, std::chrono::milliseconds duration) {
      return static_cast<std::uint64_t>(sample_rate) * static_cast<std::uint64_t>(duration.count()) / 1000;
    }

    int validated_rate(int sample_rate, std::chrono::milliseconds target, std::chrono::milliseconds max) {
      if (sample_rate <= 0 || target.count() <= 0 || max < target) {
        throw std::invalid_argument("mic_jitter_buffer_t: invalid sample rate or latency bounds");
      }
      return sample_rate;
    }
  }  // namespace

  mic_jitter_buffer_t::mic_jitter_buffer_t(int sample_rate, std::chrono::milliseconds target, std::chrono::milliseconds max):
      sample_rate_ {validated_rate(sample_rate, target, max)},
      target_samples_ {std::max<std::uint64_t>(1, samples_for(sample_rate, target))},
      max_samples_ {std::max(target_samples_, samples_for(sample_rate, max))},
      // While a resync is pending the consumer may still hold up to `max` old samples while the
      // producer appends up to `target` new ones; the doubling leaves room for bursts on top.
      capacity_ {std::bit_ceil(2 * (max_samples_ + target_samples_))},
      mask_ {capacity_ - 1},
      crossfade_samples_ {std::max<std::uint64_t>(8, static_cast<std::uint64_t>(sample_rate) / 1000)},
      adjust_interval_ {std::max(crossfade_samples_ + 1, static_cast<std::uint64_t>(sample_rate) / 200)},
      fade_samples_ {std::max<std::uint64_t>(1, static_cast<std::uint64_t>(sample_rate) / kFadeDivisor)},
      high_watermark_ {static_cast<double>(target_samples_) + sample_rate * kWatermarkSeconds},
      low_watermark_ {static_cast<double>(target_samples_) - sample_rate * kWatermarkSeconds},
      smoothing_samples_ {sample_rate * kSmoothingSeconds},
      ring_ {std::make_unique<float[]>(capacity_)},
      fade_in_pos_ {fade_samples_} {
  }

  void mic_jitter_buffer_t::render_silence(std::span<float> out) noexcept {
    if (ramp_pending_) {
      ramp_pending_ = false;
      ramp_remaining_ = fade_samples_;
      ramp_from_ = last_out_;
    }
    for (auto &sample : out) {
      if (ramp_remaining_ > 0) {
        sample = ramp_from_ * static_cast<float>(--ramp_remaining_) / static_cast<float>(fade_samples_);
      } else {
        sample = 0.0f;
      }
    }
  }

  void mic_jitter_buffer_t::apply_fade_in(std::span<float> audio) noexcept {
    for (auto &sample : audio) {
      if (fade_in_pos_ >= fade_samples_) {
        break;
      }
      const float gain = static_cast<float>(++fade_in_pos_) / static_cast<float>(fade_samples_);
      sample = fade_from_ + (sample - fade_from_) * gain;
    }
  }

  float mic_jitter_buffer_t::sample_at(std::uint64_t position) const noexcept {
    return ring_[position & mask_];
  }

  void mic_jitter_buffer_t::copy_out(std::uint64_t position, float *dest, std::size_t count) const noexcept {
    const auto offset = position & mask_;
    const auto first = std::min<std::uint64_t>(count, capacity_ - offset);
    std::memcpy(dest, &ring_[offset], first * sizeof(float));
    std::memcpy(dest + first, &ring_[0], (count - first) * sizeof(float));
  }

  void mic_jitter_buffer_t::write_in(std::uint64_t position, const float *src, std::size_t count) noexcept {
    const auto offset = position & mask_;
    const auto first = std::min<std::uint64_t>(count, capacity_ - offset);
    std::memcpy(&ring_[offset], src, first * sizeof(float));
    std::memcpy(&ring_[0], src + first, (count - first) * sizeof(float));
  }

  void mic_jitter_buffer_t::push(std::span<const float> samples) {
    if (samples.empty()) {
      return;
    }

    const auto write = write_pos_.load(std::memory_order_relaxed);
    const auto skip = skip_to_.load(std::memory_order_relaxed);
    // Pairs with pull(): either we see the pull in progress, or that pull sees our latest skip and
    // never reads below it. Only an in-progress pull can still be reading skipped slots.
    const bool pulling = pull_active_.load(std::memory_order_seq_cst);
    const auto read_pos = read_pos_.load(std::memory_order_acquire);
    const auto read = pulling ? read_pos : std::max(read_pos, skip);
    const auto queued = write - std::max(read_pos, skip);

    std::uint64_t new_skip = 0;
    bool overflow = queued + samples.size() > max_samples_;
    if (overflow) {
      if (samples.size() >= target_samples_) {
        samples = samples.last(target_samples_);
        new_skip = write;
      } else {
        new_skip = write + samples.size() - target_samples_;
      }
    }

    // Slots in [read, write) may still be read by the consumer, so running out of room means a pull
    // is in progress across a large burst. Discard everything queued and keep the newest audio that fits.
    if (write + samples.size() - read > capacity_) {
      overflow = true;
      new_skip = write;
      samples = samples.last(std::min<std::uint64_t>(samples.size(), capacity_ - (write - read)));
    }

    if (overflow) {
      // Overflows before the consumer's next pull belong to the same event.
      const auto pulls = pulls_.load(std::memory_order_relaxed);
      if (pulls != overflow_pull_mark_) {
        overflow_pull_mark_ = pulls;
        overflows_.fetch_add(1, std::memory_order_relaxed);
      }
    }

    write_in(write, samples.data(), samples.size());
    // skip_to_ is published before write_pos_ so that a consumer seeing the new skip never sees it beyond the write position.
    if (overflow) {
      skip_to_.store(new_skip, std::memory_order_seq_cst);
    }
    write_pos_.store(write + samples.size(), std::memory_order_release);
  }

  void mic_jitter_buffer_t::reset() {
    skip_to_.store(write_pos_.load(std::memory_order_relaxed), std::memory_order_seq_cst);
    reset_seq_.fetch_add(1, std::memory_order_release);
  }

  void mic_jitter_buffer_t::pull(std::span<float> out) noexcept {
    if (out.empty()) {
      return;
    }

    pull_active_.store(true, std::memory_order_seq_cst);
    const auto reset_seq = reset_seq_.load(std::memory_order_acquire);
    if (reset_seq != reset_seen_) {
      reset_seen_ = reset_seq;
      ramp_pending_ = ramp_pending_ || state_ == state_e::playing;
      state_ = state_e::idle;
      crossfade_dir_ = 0;
    }

    bool reseed = false;
    const auto skip = skip_to_.load(std::memory_order_seq_cst);
    if (skip > read_) {
      read_ = skip;
      crossfade_dir_ = 0;
      reseed = true;
      if (state_ == state_e::playing) {
        // Blend from the last delivered sample; the discarded slots may already be overwritten.
        fade_in_pos_ = 0;
        fade_from_ = last_out_;
      }
    }

    const auto write = write_pos_.load(std::memory_order_acquire);
    if (state_ != state_e::playing) {
      // A ramp to silence in progress finishes before audio resumes, so the output never jumps.
      if (write - read_ < target_samples_ || ramp_remaining_ > 0 || ramp_pending_) {
        render_silence(out);
        read_pos_.store(read_, std::memory_order_release);
        pulls_.store(++pull_count_, std::memory_order_relaxed);
        pull_active_.store(false, std::memory_order_release);
        return;
      }
      state_ = state_e::playing;
      fade_in_pos_ = 0;
      fade_from_ = 0.0f;
      since_adjust_ = 0;
      reseed = true;
    }

    const auto level = static_cast<double>(write - read_ - (crossfade_dir_ != 0 ? crossfade_pos_ : 0));
    if (reseed) {
      smoothed_ = level;
    } else {
      smoothed_ += (level - smoothed_) * std::min(1.0, static_cast<double>(out.size()) / smoothing_samples_);
    }
    const int wanted_dir = smoothed_ > high_watermark_ ? 1 : (smoothed_ < low_watermark_ ? -1 : 0);

    const auto length = crossfade_samples_;
    std::size_t i = 0;
    while (i < out.size()) {
      if (crossfade_dir_ != 0) {
        // Read position moves (length + dir) samples over `length` outputs, linearly
        // interpolated, so the one-sample drop or duplicate is a brief, tiny pitch shift.
        const auto stride = crossfade_dir_ > 0 ? length + 1 : length - 1;
        while (i < out.size() && crossfade_pos_ < length) {
          const auto scaled = crossfade_pos_ * stride;
          const auto index = scaled / length;
          const float frac = static_cast<float>(scaled % length) / static_cast<float>(length);
          const float a = sample_at(read_ + index);
          const float b = sample_at(read_ + index + 1);
          out[i++] = a + (b - a) * frac;
          ++crossfade_pos_;
          ++since_adjust_;
        }
        if (crossfade_pos_ == length) {
          read_ += stride;
          crossfade_dir_ = 0;
        }
        continue;
      }

      const auto avail = write - read_;
      if (avail == 0) {
        underruns_.fetch_add(1, std::memory_order_relaxed);
        state_ = state_e::buffering;
        ramp_pending_ = true;
        break;
      }

      if (wanted_dir != 0 && since_adjust_ >= adjust_interval_ && avail >= length + 2) {
        crossfade_dir_ = wanted_dir;
        crossfade_pos_ = 0;
        since_adjust_ = 0;
        smoothed_ -= wanted_dir;
        continue;
      }

      auto count = std::min<std::uint64_t>(out.size() - i, avail);
      if (wanted_dir != 0 && since_adjust_ < adjust_interval_) {
        count = std::min(count, adjust_interval_ - since_adjust_);
      }
      copy_out(read_, &out[i], count);
      read_ += count;
      i += count;
      since_adjust_ += count;
    }

    if (i > 0) {
      apply_fade_in(out.first(i));
      last_out_ = out[i - 1];
    }
    render_silence(out.subspan(i));

    read_pos_.store(read_, std::memory_order_release);
    pulls_.store(++pull_count_, std::memory_order_relaxed);
    pull_active_.store(false, std::memory_order_release);
  }

  std::chrono::microseconds mic_jitter_buffer_t::queued() const noexcept {
    const auto skip = skip_to_.load(std::memory_order_acquire);
    const auto read = read_pos_.load(std::memory_order_acquire);
    const auto write = write_pos_.load(std::memory_order_acquire);
    const auto base = std::min(write, std::max(read, skip));
    return std::chrono::microseconds {static_cast<std::int64_t>((write - base) * 1'000'000 / static_cast<std::uint64_t>(sample_rate_))};
  }

  std::uint64_t mic_jitter_buffer_t::underruns() const noexcept {
    return underruns_.load(std::memory_order_relaxed);
  }

  std::uint64_t mic_jitter_buffer_t::overflows() const noexcept {
    return overflows_.load(std::memory_order_relaxed);
  }
}  // namespace audio
