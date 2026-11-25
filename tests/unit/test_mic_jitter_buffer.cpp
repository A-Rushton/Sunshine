/**
 * @file tests/unit/test_mic_jitter_buffer.cpp
 * @brief Tests for the drift-compensating microphone jitter buffer.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <numbers>
#include <stdexcept>
#include <thread>
#include <vector>

// local includes
#include <src/mic_jitter_buffer.h>

using namespace std::chrono_literals;

namespace {
  constexpr int kRate = 48000;
  constexpr int kFrame = 480;  // 10 ms
  constexpr int kFade = 120;  // 2.5 ms

  // Produces a ramp 1, 2, 3, ... so that delayed-copy and ordering checks are exact.
  class ramp_source_t {
  public:
    std::vector<float> next(int count) {
      std::vector<float> block(count);
      for (auto &s : block) {
        s = static_cast<float>(++value_);
      }
      return block;
    }

    long last() const {
      return value_;
    }

  private:
    long value_ = 0;
  };

  class sine_source_t {
  public:
    static constexpr double kAmplitude = 0.5;
    static constexpr double kFrequency = 1000.0;

    std::vector<float> next(int count) {
      std::vector<float> block(count);
      for (auto &s : block) {
        s = static_cast<float>(kAmplitude * std::sin(2.0 * std::numbers::pi * kFrequency * index_ / kRate));
        ++index_;
      }
      return block;
    }

  private:
    long index_ = 0;
  };

  constexpr long kMaxAgeSamples = kRate * 40 / 1000;

  // Fails if any played sample is older than 40 ms relative to the newest pushed sample.
  // The first kFade samples may blend in the last pre-resync sample and are not checked.
  void expect_fresh(const std::vector<float> &out, const ramp_source_t &source, int iteration) {
    for (std::size_t i = kFade; i < out.size(); ++i) {
      const float s = out[i];
      if (s != 0.0f) {
        ASSERT_LE(source.last() - static_cast<long>(s), kMaxAgeSamples) << "iteration " << iteration;
      }
    }
  }

  float max_step(const std::vector<float> &v, float previous = 0.0f) {
    float worst = 0.0f;
    for (float s : v) {
      worst = std::max(worst, std::abs(s - previous));
      previous = s;
    }
    return worst;
  }

  bool all_zero(const std::vector<float> &v) {
    return std::ranges::all_of(v, [](float s) {
      return s == 0.0f;
    });
  }
}  // namespace

TEST(MicJitterBuffer, SilenceBeforeFirstPush) {
  audio::mic_jitter_buffer_t buffer;
  std::vector<float> out(kFrame, 1.0f);

  buffer.pull(out);

  EXPECT_TRUE(all_zero(out));
  EXPECT_EQ(buffer.underruns(), 0u);
  EXPECT_EQ(buffer.queued(), 0us);
}

TEST(MicJitterBuffer, SteadyStateHoldsTarget) {
  audio::mic_jitter_buffer_t buffer;
  ramp_source_t source;
  std::vector<float> out(kFrame);
  float expected = 1.0f;
  bool started = false;
  int faded = 0;

  for (int i = 0; i < 10000; ++i) {
    buffer.push(source.next(kFrame));
    if (i >= 10) {
      // Occupancy as the consumer sees it at the start of each pull.
      EXPECT_GE(buffer.queued(), 15ms) << "iteration " << i;
      EXPECT_LE(buffer.queued(), 25ms) << "iteration " << i;
    }

    buffer.pull(out);
    for (float s : out) {
      if (!started && s == 0.0f) {
        continue;
      }
      started = true;
      if (faded < kFade) {  // the first samples ramp in from silence
        ++faded;
        ASSERT_LE(s, expected) << "iteration " << i;
      } else {
        ASSERT_EQ(s, expected) << "iteration " << i;
      }
      expected += 1.0f;
    }
  }

  EXPECT_TRUE(started);
  EXPECT_EQ(buffer.underruns(), 0u);
  EXPECT_EQ(buffer.overflows(), 0u);
}

TEST(MicJitterBuffer, FastProducerStaysBounded) {
  audio::mic_jitter_buffer_t buffer;
  ramp_source_t source;
  std::vector<float> out(kFrame);
  auto peak = 0us;

  for (int i = 0; i < 6000; ++i) {  // 60 s of consumer time
    buffer.push(source.next(kFrame + 1));
    peak = std::max(peak, buffer.queued());
    if (i >= 1000) {
      ASSERT_LE(buffer.queued(), 27ms) << "iteration " << i;  // held near the band edge
    }
    buffer.pull(out);
  }

  EXPECT_LE(peak, 40ms);
  EXPECT_EQ(buffer.overflows(), 0u);
  EXPECT_EQ(buffer.underruns(), 0u);
}

TEST(MicJitterBuffer, DriftBeyondTenMsCapStaysBounded) {
  audio::mic_jitter_buffer_t buffer;
  ramp_source_t source;
  std::vector<float> out(kFrame);

  // +0.31% drift: more than one correction per 10 ms can absorb, within one per 5 ms.
  for (int i = 0; i < 6000; ++i) {
    buffer.push(source.next(kFrame + 1 + (i % 2)));
    ASSERT_LE(buffer.queued(), 30ms) << "iteration " << i;
    buffer.pull(out);
  }

  EXPECT_EQ(buffer.overflows(), 0u);
  EXPECT_EQ(buffer.underruns(), 0u);
}

TEST(MicJitterBuffer, SlowProducerStaysBounded) {
  audio::mic_jitter_buffer_t buffer;
  ramp_source_t source;
  std::vector<float> out(kFrame);

  for (int i = 0; i < 6000; ++i) {
    buffer.push(source.next(kFrame - 1));
    if (i >= 1000) {
      ASSERT_GE(buffer.queued(), 13ms) << "iteration " << i;  // held near the band edge
    }
    buffer.pull(out);
    if (i >= 10) {
      ASSERT_GT(buffer.queued(), 0us) << "iteration " << i;
    }
  }

  EXPECT_EQ(buffer.underruns(), 0u);
  EXPECT_EQ(buffer.overflows(), 0u);
}

TEST(MicJitterBuffer, BurstLossRecovers) {
  audio::mic_jitter_buffer_t buffer;
  ramp_source_t source;
  std::vector<float> out(kFrame);

  for (int i = 0; i < 100; ++i) {
    buffer.push(source.next(kFrame));
    buffer.pull(out);
  }
  EXPECT_EQ(buffer.underruns(), 0u);

  // 200 ms gap. The queued audio drains within the first pulls, then it's silence.
  for (int i = 0; i < 20; ++i) {
    buffer.pull(out);
    if (i >= 3) {  // the pull that runs dry ramps to silence
      EXPECT_TRUE(all_zero(out)) << "gap pull " << i;
    }
  }
  EXPECT_GE(buffer.underruns(), 1u);
  const auto underruns_after_gap = buffer.underruns();

  int recovered_at = -1;
  for (int i = 0; i < 200; ++i) {
    buffer.push(source.next(kFrame));
    const auto q = buffer.queued();
    const bool in_target = q >= 15ms && q <= 25ms;
    if (recovered_at < 0 && in_target) {
      recovered_at = i;
    }
    if (recovered_at >= 0) {
      EXPECT_TRUE(in_target) << "iteration " << i << " queued " << q.count() << "us";
    }
    buffer.pull(out);
  }

  ASSERT_GE(recovered_at, 0);
  EXPECT_LE(recovered_at, 50);  // 500 ms
  EXPECT_EQ(buffer.underruns(), underruns_after_gap);
  EXPECT_FALSE(all_zero(out));
}

TEST(MicJitterBuffer, OverflowResyncs) {
  audio::mic_jitter_buffer_t buffer;
  ramp_source_t source;

  buffer.push(source.next(kRate / 2));  // 500 ms

  EXPECT_EQ(buffer.overflows(), 1u);
  EXPECT_LE(buffer.queued(), 40ms);
  EXPECT_GE(buffer.queued(), 15ms);
}

TEST(MicJitterBuffer, OverflowKeepsNewestAudio) {
  audio::mic_jitter_buffer_t buffer;
  ramp_source_t source;
  constexpr int kBlock = kRate * 2;  // far larger than the ring

  buffer.push(source.next(kBlock));
  ASSERT_EQ(buffer.overflows(), 1u);

  const auto queued_samples = static_cast<int>(buffer.queued().count() * kRate / 1'000'000);
  std::vector<float> out(queued_samples);
  buffer.pull(out);

  for (int i = kFade; i < queued_samples; ++i) {
    ASSERT_EQ(out[i], static_cast<float>(kBlock - queued_samples + i + 1)) << "index " << i;
  }
}

TEST(MicJitterBuffer, OverflowWithQueuedAudioDropsOldest) {
  audio::mic_jitter_buffer_t buffer;
  ramp_source_t source;

  buffer.push(source.next(kRate * 30 / 1000));  // 30 ms
  buffer.push(source.next(kRate * 15 / 1000));  // 45 ms total, above max

  EXPECT_EQ(buffer.overflows(), 1u);
  ASSERT_EQ(buffer.queued(), 20ms);

  std::vector<float> out(kRate * 20 / 1000);
  buffer.pull(out);
  const float last = static_cast<float>(kRate * 45 / 1000);
  EXPECT_EQ(out.back(), last);
  EXPECT_EQ(out[kFade], last - static_cast<float>(out.size()) + 1.0f + kFade);
}

TEST(MicJitterBuffer, StalledConsumerNeverReplaysStaleAudio) {
  audio::mic_jitter_buffer_t buffer;
  ramp_source_t source;
  std::vector<float> out(kFrame);

  for (int i = 0; i < 100; ++i) {
    buffer.push(source.next(kFrame));
    buffer.pull(out);
  }

  // Consumer stalls for 2 s while the producer keeps delivering every 10 ms.
  for (int i = 0; i < 200; ++i) {
    buffer.push(source.next(kFrame));
    ASSERT_LE(buffer.queued(), 40ms) << "stall push " << i;
  }
  EXPECT_EQ(buffer.overflows(), 1u);

  bool played = false;
  for (int i = 0; i < 200; ++i) {
    buffer.push(source.next(kFrame));
    buffer.pull(out);
    expect_fresh(out, source, i);
    played = played || !all_zero(out);
  }

  EXPECT_TRUE(played);
  EXPECT_EQ(buffer.overflows(), 1u);
}

TEST(MicJitterBuffer, BurstWithinOnePullKeepsNewestAudio) {
  audio::mic_jitter_buffer_t buffer;
  ramp_source_t source;
  std::vector<float> out(kFrame);

  for (int burst = 1; burst <= 2; ++burst) {
    for (int i = 0; i < 100; ++i) {
      buffer.push(source.next(kFrame));
      buffer.pull(out);
      expect_fresh(out, source, i);
    }

    for (int f = 0; f < 15; ++f) {
      buffer.push(source.next(kFrame));
    }
    EXPECT_LE(buffer.queued(), 40ms);
    EXPECT_EQ(buffer.overflows(), static_cast<std::uint64_t>(burst));  // one per event, not per frame

    buffer.pull(out);
    ASSERT_FALSE(all_zero(out));
    expect_fresh(out, source, -burst);
  }

  EXPECT_EQ(buffer.underruns(), 0u);
}

TEST(MicJitterBuffer, ResetDropsAudio) {
  audio::mic_jitter_buffer_t buffer;
  ramp_source_t source;
  buffer.push(source.next(kRate * 20 / 1000));

  buffer.reset();
  std::vector<float> out(960, 1.0f);
  buffer.pull(out);

  EXPECT_TRUE(all_zero(out));
  EXPECT_EQ(buffer.queued(), 0us);
  EXPECT_EQ(buffer.underruns(), 0u);
}

TEST(MicJitterBuffer, ResetWhilePlayingRebuffers) {
  audio::mic_jitter_buffer_t buffer;
  ramp_source_t source;
  std::vector<float> out(kFrame);
  for (int i = 0; i < 10; ++i) {
    buffer.push(source.next(kFrame));
    buffer.pull(out);
  }
  ASSERT_FALSE(all_zero(out));

  buffer.reset();
  buffer.push(source.next(kFrame));
  buffer.pull(out);

  EXPECT_TRUE(std::all_of(out.begin() + kFade, out.end(), [](float s) {
    return s == 0.0f;
  }));  // ramps down, then waits for target again
  EXPECT_EQ(buffer.underruns(), 0u);  // a reset is not an underrun
}

TEST(MicJitterBuffer, UnderrunRampsToSilence) {
  audio::mic_jitter_buffer_t buffer;
  buffer.push(std::vector<float>(960, 1.0f));

  std::vector<float> out(960 + 240);
  buffer.pull(out);

  EXPECT_EQ(buffer.underruns(), 1u);
  EXPECT_LE(max_step(out), 1.0f / 100);
  EXPECT_EQ(out[959], 1.0f);
  EXPECT_GT(out[960], 0.9f);
  for (std::size_t i = out.size() - kFade; i < out.size(); ++i) {
    ASSERT_EQ(out[i], 0.0f) << "index " << i;
  }
}

TEST(MicJitterBuffer, UnderrunRampSpansPulls) {
  audio::mic_jitter_buffer_t buffer;
  buffer.push(std::vector<float>(960, 1.0f));

  std::vector<float> out(960 + 30);
  buffer.pull(out);
  std::vector<float> rest(300);
  buffer.pull(rest);

  EXPECT_LE(max_step(rest, out.back()), 1.0f / 100);
  EXPECT_EQ(rest[kFade - 31], 0.0f);
  EXPECT_TRUE(std::all_of(rest.begin() + kFade - 31, rest.end(), [](float s) {
    return s == 0.0f;
  }));
}

namespace {
  void expect_fades_in(audio::mic_jitter_buffer_t &buffer) {
    buffer.push(std::vector<float>(960, 1.0f));
    std::vector<float> out(960);
    buffer.pull(out);

    EXPECT_LE(max_step(out), 1.0f / 100);
    const auto first = std::ranges::find_if(out, [](float s) {
      return s != 0.0f;
    });
    ASSERT_NE(first, out.end());
    const auto start = first - out.begin();
    for (int i = 1; i < kFade; ++i) {
      ASSERT_GT(out[start + i], out[start + i - 1]) << "index " << i;
    }
    EXPECT_EQ(out[start + kFade - 1], 1.0f);
    EXPECT_EQ(out[start + kFade], 1.0f);
  }
}  // namespace

TEST(MicJitterBuffer, FirstAudioFadesIn) {
  audio::mic_jitter_buffer_t buffer;
  expect_fades_in(buffer);
}

TEST(MicJitterBuffer, ResumeFadesIn) {
  audio::mic_jitter_buffer_t buffer;
  buffer.push(std::vector<float>(960, 1.0f));
  std::vector<float> out(1200);
  buffer.pull(out);
  ASSERT_EQ(buffer.underruns(), 1u);

  expect_fades_in(buffer);
}

TEST(MicJitterBuffer, ResetFadesIn) {
  audio::mic_jitter_buffer_t buffer;
  buffer.push(std::vector<float>(960, 1.0f));
  std::vector<float> out(960);
  buffer.pull(out);
  buffer.reset();
  buffer.pull(out);

  EXPECT_LE(max_step(out, 1.0f), 1.0f / 100);
  EXPECT_EQ(buffer.underruns(), 0u);
  expect_fades_in(buffer);
}

TEST(MicJitterBuffer, ResumeDuringRampDoesNotJump) {
  audio::mic_jitter_buffer_t buffer;
  buffer.push(std::vector<float>(960, 1.0f));
  std::vector<float> out(960 + 30);
  buffer.pull(out);

  buffer.push(std::vector<float>(960, 1.0f));
  std::vector<float> next(480);
  buffer.pull(next);

  EXPECT_LE(max_step(next, out.back()), 1.0f / 100);
}

TEST(MicJitterBuffer, OverflowWhilePlayingBlendsWithoutStep) {
  audio::mic_jitter_buffer_t buffer;
  ramp_source_t source;
  std::vector<float> out(kFrame);
  for (int i = 0; i < 10; ++i) {
    buffer.push(std::vector<float>(kFrame, 1.0f));
    buffer.pull(out);
  }
  ASSERT_EQ(out.back(), 1.0f);

  buffer.push(std::vector<float>(kRate / 2, -1.0f));  // far above max while playing
  ASSERT_EQ(buffer.overflows(), 1u);
  buffer.pull(out);

  EXPECT_LE(max_step(out, 1.0f), 2.0f / kFade + 1e-6f);
  EXPECT_EQ(out.back(), -1.0f);
}

TEST(MicJitterBuffer, CompensationIsInaudible) {
  audio::mic_jitter_buffer_t buffer;
  sine_source_t source;
  std::vector<float> out(kFrame);
  const double max_step = sine_source_t::kAmplitude * 2.0 * std::sin(std::numbers::pi * sine_source_t::kFrequency / kRate);
  float previous = 0.0f;
  bool started = false;
  double worst_step = 0.0;
  auto peak = 0us;

  for (int i = 0; i < 2000; ++i) {  // 20 s, long enough for many adjustments
    buffer.push(source.next(kFrame + 1));
    peak = std::max(peak, buffer.queued());
    buffer.pull(out);
    for (float s : out) {
      if (!started) {
        if (s == 0.0f) {
          continue;
        }
        started = true;
      }
      worst_step = std::max(worst_step, static_cast<double>(std::abs(s - previous)));
      previous = s;
    }
  }

  ASSERT_TRUE(started);
  EXPECT_EQ(buffer.underruns(), 0u);
  EXPECT_EQ(buffer.overflows(), 0u);
  // Without compensation the queue would reach ~440 ms over 20 s.
  EXPECT_LE(peak, 40ms);
  EXPECT_LE(worst_step, max_step * 1.5);
}

TEST(MicJitterBuffer, SmallConsumerCallbacksAndBurstyProducer) {
  audio::mic_jitter_buffer_t buffer;
  ramp_source_t source;
  std::vector<float> out(128);
  int produced = 0;
  int consumed = 0;

  // Producer delivers three 10 ms frames every 30 ms; consumer pulls 128 frames at a time.
  for (int tick = 0; tick < 48000 * 10 / 128; ++tick) {
    while (produced <= consumed + 480) {
      for (int f = 0; f < 3; ++f) {
        buffer.push(source.next(kFrame));
      }
      produced += 3 * kFrame;
    }
    buffer.pull(out);
    consumed += static_cast<int>(out.size());
    EXPECT_LE(buffer.queued(), 40ms);
  }

  EXPECT_EQ(buffer.underruns(), 0u);
  EXPECT_EQ(buffer.overflows(), 0u);
}

TEST(MicJitterBuffer, EmptyCallsAreHarmless) {
  audio::mic_jitter_buffer_t buffer;
  buffer.push({});
  std::vector<float> none;
  buffer.pull(none);

  EXPECT_EQ(buffer.queued(), 0us);
  EXPECT_EQ(buffer.underruns(), 0u);
  EXPECT_EQ(buffer.overflows(), 0u);
}

TEST(MicJitterBuffer, RejectsInvalidConfiguration) {
  EXPECT_THROW(audio::mic_jitter_buffer_t(0), std::invalid_argument);
  EXPECT_THROW(audio::mic_jitter_buffer_t(48000, 0ms, 40ms), std::invalid_argument);
  EXPECT_THROW(audio::mic_jitter_buffer_t(48000, 40ms, 20ms), std::invalid_argument);
}

TEST(MicJitterBuffer, ConcurrentProducerAndConsumerKeepOrder) {
  audio::mic_jitter_buffer_t buffer;
  std::atomic<bool> done {false};
  std::atomic<bool> out_of_order {false};
  std::atomic<long> nonzero {0};

  std::thread consumer([&] {
    std::vector<float> out(256);
    float previous = 0.0f;
    int settle = 0;
    auto events = buffer.underruns() + buffer.overflows();
    while (!done.load()) {
      buffer.pull(out);
      // Ramps to silence descend by design: ignore ordering while one can still be playing.
      const auto now = buffer.underruns() + buffer.overflows();
      if (now != events) {
        events = now;
        settle = 3;
      }
      if (settle > 0) {
        --settle;
        previous = out.back();
        continue;
      }
      for (float s : out) {
        if (s == 0.0f) {
          continue;
        }
        if (s <= previous) {
          out_of_order = true;
        }
        previous = s;
        ++nonzero;
      }
      std::this_thread::sleep_for(1ms);
    }
  });

  ramp_source_t source;
  const auto end = std::chrono::steady_clock::now() + 300ms;
  while (std::chrono::steady_clock::now() < end) {
    buffer.push(source.next(kFrame));
    std::this_thread::sleep_for(5ms);
  }
  done = true;
  consumer.join();

  EXPECT_FALSE(out_of_order.load());
  EXPECT_GT(nonzero.load(), 0);
}
