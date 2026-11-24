/**
 * @file tests/unit/platform/macos/test_virtual_mic.mm
 * @brief Tests for the macOS platform virtual microphone.
 */
#ifdef __APPLE__
  // test includes
  #include "../../../tests_common.h"
  #include "coreaudio_test_helpers.h"

  // standard includes
  #include <algorithm>
  #include <atomic>
  #include <chrono>
  #include <cmath>
  #include <cstdint>
  #include <functional>
  #include <memory>
  #include <mutex>
  #include <numbers>
  #include <optional>
  #include <span>
  #include <thread>
  #include <vector>

  // local includes
  #include <src/platform/common.h>
  #include <src/platform/macos/virtual_mic_feed.h>

namespace {
  using namespace vmic_test;

  constexpr AudioObjectID kFakeDevice = 41;
  constexpr AudioObjectID kOtherFakeDevice = 42;
  constexpr std::size_t kBlock = SUNSHINE_VMIC_SAMPLE_RATE / 100;  // 10 ms
  constexpr std::size_t kTarget = 2 * kBlock;  // jitter buffer default target, 20 ms
  constexpr float kTolerance = 1e-6f;

  /**
   * @brief State observed and driven by the test, shared with the fake so it outlives the virtual mic.
   */
  struct fake_feed_state_t {
    std::mutex mutex;
    std::optional<AudioObjectID> device {kFakeDevice};
    bool fail_start = false;
    int resolves = 0;
    int starts = 0;
    int stops = 0;
    AudioObjectID started_device = kAudioObjectUnknown;
    std::function<void(std::span<float>)> render;

    std::mutex callback_mutex;
    std::function<void()> devices_changed;

    void set_device(std::optional<AudioObjectID> dev) {
      std::lock_guard lock {mutex};
      device = dev;
    }

    bool running() {
      std::lock_guard lock {mutex};
      return static_cast<bool>(render);
    }

    bool listener_registered() {
      std::lock_guard lock {callback_mutex};
      return static_cast<bool>(devices_changed);
    }

    void fire_devices_changed() {
      std::lock_guard lock {callback_mutex};
      if (devices_changed) {
        devices_changed();
      }
    }

    /**
     * @brief Drive the render callback as the device IOProc would; silence when the device is stopped.
     */
    std::vector<float> render_frames(std::size_t frames) {
      std::vector<float> out(frames, 0.0f);
      std::lock_guard lock {mutex};
      for (std::size_t offset = 0; render && offset < frames; offset += kBlock) {
        render(std::span<float>(out).subspan(offset, std::min(kBlock, frames - offset)));
      }
      return out;
    }
  };

  /**
   * @brief Feed device that honours the feed_device_ops contract without touching CoreAudio.
   */
  struct fake_feed_ops_t: platf::vmic::feed_device_ops {
    explicit fake_feed_ops_t(std::shared_ptr<fake_feed_state_t> state):
        state_ {std::move(state)} {
    }

    std::optional<AudioObjectID> resolve_feed() override {
      std::lock_guard lock {state_->mutex};
      ++state_->resolves;
      return state_->device;
    }

    bool start(AudioObjectID dev, std::function<void(std::span<float>)> render) override {
      std::lock_guard lock {state_->mutex};
      ++state_->starts;
      if (state_->fail_start) {
        return false;
      }
      state_->started_device = dev;
      state_->render = std::move(render);
      return true;
    }

    void stop() override {
      std::lock_guard lock {state_->mutex};
      ++state_->stops;
      state_->render = nullptr;
    }

    void on_devices_changed(std::function<void()> cb) override {
      std::lock_guard lock {state_->callback_mutex};
      state_->devices_changed = std::move(cb);
    }

  private:
    std::shared_ptr<fake_feed_state_t> state_;
  };

  std::vector<float> ramp(std::size_t frames, float start = 0.0f) {
    std::vector<float> samples(frames);
    for (std::size_t i = 0; i < frames; ++i) {
      samples[i] = start + static_cast<float>(i + 1) / 1000.0f;
    }
    return samples;
  }

  bool all_silent(std::span<const float> samples) {
    return std::ranges::all_of(samples, [](float s) {
      return s == 0.0f;
    });
  }

  void expect_samples(std::span<const float> actual, std::span<const float> expected) {
    ASSERT_EQ(actual.size(), expected.size());
    for (std::size_t i = 0; i < actual.size(); ++i) {
      ASSERT_NEAR(actual[i], expected[i], kTolerance) << "at frame " << i;
    }
  }

  class VirtualMic: public ::testing::Test {
  protected:
    void SetUp() override {
      state = std::make_shared<fake_feed_state_t>();
      mic = platf::vmic::make_virtual_mic(std::make_unique<fake_feed_ops_t>(state));
      ASSERT_NE(mic, nullptr);
    }

    /**
     * @brief Submit 20 ms of ramp and check that it renders exactly.
     */
    void expect_audio_renders(float start) {
      const auto audio = ramp(kTarget, start);
      mic->submit(audio);
      const auto rendered = state->render_frames(kTarget);
      expect_samples(rendered, audio);
    }

    std::shared_ptr<fake_feed_state_t> state;
    std::unique_ptr<platf::virtual_mic_t> mic;
  };
}  // namespace

TEST_F(VirtualMic, SubmitReachesRenderCallback) {
  ASSERT_TRUE(state->running());
  EXPECT_EQ(state->starts, 1);
  EXPECT_EQ(state->started_device, kFakeDevice);

  // Delivered at real-time pace, the first 10 ms block is held back until the 20 ms target has filled.
  const auto audio = ramp(kTarget);
  std::vector<float> rendered;
  for (std::size_t block = 0; block < 3; ++block) {
    if (block < 2) {
      mic->submit(std::span<const float>(audio).subspan(block * kBlock, kBlock));
    }
    const auto out = state->render_frames(kBlock);
    rendered.insert(rendered.end(), out.begin(), out.end());
  }

  EXPECT_TRUE(all_silent(std::span<const float>(rendered).first(kBlock)));
  expect_samples(std::span<const float>(rendered).subspan(kBlock), audio);
}

TEST_F(VirtualMic, DeviceDisappearsStopsCleanly) {
  state->set_device(std::nullopt);
  state->fire_devices_changed();
  EXPECT_EQ(state->stops, 1);
  EXPECT_FALSE(state->running());

  const auto audio = ramp(SUNSHINE_VMIC_SAMPLE_RATE);
  for (int i = 0; i < 10; ++i) {
    mic->submit(audio);
  }
  mic->reset();

  state->fire_devices_changed();
  EXPECT_EQ(state->stops, 1);
  EXPECT_EQ(state->starts, 1);
}

TEST_F(VirtualMic, DeviceReappearsRestarts) {
  state->set_device(std::nullopt);
  state->fire_devices_changed();
  ASSERT_FALSE(state->running());

  state->set_device(kOtherFakeDevice);
  state->fire_devices_changed();
  EXPECT_EQ(state->starts, 2);
  EXPECT_EQ(state->started_device, kOtherFakeDevice);
  ASSERT_TRUE(state->running());

  expect_audio_renders(0.0f);
}

TEST_F(VirtualMic, ReconnectDiscardsAudioQueuedBeforeDisconnect) {
  mic->submit(ramp(kTarget));

  state->set_device(std::nullopt);
  state->fire_devices_changed();
  state->set_device(kFakeDevice);
  state->fire_devices_changed();
  ASSERT_TRUE(state->running());

  EXPECT_TRUE(all_silent(state->render_frames(kTarget)));
  expect_audio_renders(0.5f);
}

TEST_F(VirtualMic, DeviceIdChangeRestartsOnNewDevice) {
  state->set_device(kOtherFakeDevice);
  state->fire_devices_changed();
  EXPECT_EQ(state->stops, 1);
  EXPECT_EQ(state->starts, 2);
  EXPECT_EQ(state->started_device, kOtherFakeDevice);

  state->fire_devices_changed();
  EXPECT_EQ(state->stops, 1);
  EXPECT_EQ(state->starts, 2);

  expect_audio_renders(0.0f);
}

TEST_F(VirtualMic, FailedStartRetriesOnNextDeviceChange) {
  state->set_device(std::nullopt);
  state->fire_devices_changed();
  {
    std::lock_guard lock {state->mutex};
    state->fail_start = true;
    state->device = kFakeDevice;
  }
  state->fire_devices_changed();
  EXPECT_EQ(state->starts, 2);
  EXPECT_FALSE(state->running());

  {
    std::lock_guard lock {state->mutex};
    state->fail_start = false;
  }
  state->fire_devices_changed();
  EXPECT_EQ(state->starts, 3);
  ASSERT_TRUE(state->running());
  expect_audio_renders(0.0f);
}

TEST_F(VirtualMic, ResetProducesSilence) {
  mic->submit(ramp(kTarget));
  mic->reset();
  EXPECT_TRUE(all_silent(state->render_frames(kTarget)));

  expect_audio_renders(0.25f);
}

TEST_F(VirtualMic, DestructorStopsDevice) {
  ASSERT_TRUE(state->running());
  mic.reset();

  EXPECT_EQ(state->stops, 1);
  EXPECT_FALSE(state->running());
  EXPECT_FALSE(state->listener_registered());

  const int resolves = state->resolves;
  state->fire_devices_changed();
  EXPECT_EQ(state->resolves, resolves);
}

TEST_F(VirtualMic, DestroyWhileDevicesChangedFires) {
  for (int iteration = 0; iteration < 200; ++iteration) {
    if (!mic) {
      state = std::make_shared<fake_feed_state_t>();
      mic = platf::vmic::make_virtual_mic(std::make_unique<fake_feed_ops_t>(state));
    }
    std::atomic<bool> stop {false};
    std::atomic<int> fired {0};
    std::thread notifier([&] {
      bool present = false;
      while (!stop.load()) {
        state->set_device(present ? std::optional<AudioObjectID> {kFakeDevice} : std::nullopt);
        present = !present;
        state->fire_devices_changed();
        fired.fetch_add(1);
      }
    });
    while (fired.load() < 3) {
      std::this_thread::yield();
    }
    mic.reset();
    const int resolves = state->resolves;
    const int starts = state->starts;
    std::this_thread::sleep_for(std::chrono::microseconds(200));
    stop.store(true);
    notifier.join();

    ASSERT_FALSE(state->running());
    ASSERT_FALSE(state->listener_registered());
    ASSERT_EQ(state->resolves, resolves);
    ASSERT_EQ(state->starts, starts);
  }
}

TEST_F(VirtualMic, ConcurrentProducersAndDeviceChanges) {
  std::atomic<bool> stop {false};
  std::vector<std::thread> threads;
  for (int t = 0; t < 3; ++t) {
    threads.emplace_back([&, t] {
      const auto audio = ramp(kBlock, static_cast<float>(t));
      while (!stop.load()) {
        mic->submit(audio);
        if (t == 0) {
          mic->reset();
        }
      }
    });
  }
  threads.emplace_back([&] {
    bool present = false;
    while (!stop.load()) {
      state->set_device(present ? std::optional<AudioObjectID> {kFakeDevice} : std::nullopt);
      present = !present;
      state->fire_devices_changed();
    }
  });
  threads.emplace_back([&] {
    while (!stop.load()) {
      state->render_frames(kBlock);
    }
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  stop.store(true);
  for (auto &thread : threads) {
    thread.join();
  }

  state->set_device(kFakeDevice);
  state->fire_devices_changed();
  mic->reset();
  ASSERT_TRUE(state->running());
  state->render_frames(kTarget);
  expect_audio_renders(0.0f);
}

namespace {
  /**
   * @brief Create and destroy a private aggregate device, which changes the process's device list.
   */
  bool toggle_aggregate_device() {
    CFMutableDictionaryRef description = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(description, CFSTR(kAudioAggregateDeviceUIDKey), CFSTR("dev.lizardbyte.app.Sunshine.VirtualMic.Test.Aggregate"));
    CFDictionarySetValue(description, CFSTR(kAudioAggregateDeviceNameKey), CFSTR("Sunshine Virtual Mic Test"));
    int is_private = 1;
    CFNumberRef private_value = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &is_private);
    CFDictionarySetValue(description, CFSTR(kAudioAggregateDeviceIsPrivateKey), private_value);
    CFRelease(private_value);

    AudioObjectID aggregate = kAudioObjectUnknown;
    const OSStatus status = AudioHardwareCreateAggregateDevice(description, &aggregate);
    CFRelease(description);
    if (status != noErr) {
      return false;
    }
    return AudioHardwareDestroyAggregateDevice(aggregate) == noErr;
  }
}  // namespace

TEST_F(VirtualMic, CoreAudioListenerRemovalIsSafeWhileCallbacksFire) {
  auto ops = platf::vmic::coreaudio_feed_ops();
  ASSERT_NE(ops, nullptr);

  std::atomic<int> callbacks {0};
  std::atomic<bool> removed {false};
  std::atomic<bool> called_after_removal {false};
  ops->on_devices_changed([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    if (removed.load()) {
      called_after_removal.store(true);
    }
    callbacks.fetch_add(1);
  });

  std::atomic<bool> stop {false};
  std::atomic<bool> toggle_failed {false};
  std::thread toggler([&] {
    while (!stop.load()) {
      if (!toggle_aggregate_device()) {
        toggle_failed.store(true);
        return;
      }
    }
  });

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (callbacks.load() < 3 && !toggle_failed.load() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ops->on_devices_changed({});
  removed.store(true);
  ops.reset();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  stop.store(true);
  toggler.join();

  if (toggle_failed.load() || callbacks.load() == 0) {
    GTEST_SKIP() << "could not trigger device-list notifications with an aggregate device";
  }
  EXPECT_FALSE(called_after_removal.load());
}

TEST_F(VirtualMic, StatusReflectsInstallState) {
  if (!driver_installed()) {
    EXPECT_EQ(platf::virtual_mic_status(), platf::virtual_mic_status_e::not_installed);
    EXPECT_EQ(platf::virtual_mic(), nullptr);
    GTEST_SKIP() << SUNSHINE_VMIC_BUNDLE_NAME << " is not installed in " << SUNSHINE_VMIC_INSTALL_DIR;
  }
  EXPECT_EQ(platf::virtual_mic_status(), platf::virtual_mic_status_e::ready);
}

namespace {
  constexpr double kToneHz = 1000.0;
  constexpr double kReferenceHz = 3000.0;
  constexpr float kToneAmplitude = 0.5f;
  constexpr float kOnsetThreshold = 0.1f;
  constexpr auto kToneDuration = std::chrono::seconds(1);
  constexpr std::size_t kAnalysisFrames = SUNSHINE_VMIC_SAMPLE_RATE / 2;
  constexpr std::int64_t kMaxFirstAudioLatencyNs = 40'000'000;

  struct capture_state_t {
    double ticks_per_frame = host_ticks_per_frame();
    std::vector<float> captured = std::vector<float>(SUNSHINE_VMIC_SAMPLE_RATE * 2);
    std::atomic<std::size_t> captured_frames {0};
    std::atomic<std::uint64_t> first_onset_host_time {0};
  };

  OSStatus capture_io_proc(AudioObjectID, const AudioTimeStamp *, const AudioBufferList *input, const AudioTimeStamp *input_time, AudioBufferList *, const AudioTimeStamp *, void *user_data) {
    auto *state = static_cast<capture_state_t *>(user_data);
    if (input == nullptr || input->mNumberBuffers == 0) {
      return noErr;
    }
    const AudioBuffer &buffer = input->mBuffers[0];
    const UInt32 channels = std::max<UInt32>(buffer.mNumberChannels, 1);
    const UInt32 frames = buffer.mDataByteSize / (sizeof(float) * channels);
    const auto *samples = static_cast<const float *>(buffer.mData);
    std::size_t count = state->captured_frames.load(std::memory_order_relaxed);
    for (UInt32 frame = 0; frame < frames && count < state->captured.size(); ++frame) {
      const float sample = samples[frame * channels];
      state->captured[count++] = sample;
      if (std::fabs(sample) > kOnsetThreshold && state->first_onset_host_time.load(std::memory_order_relaxed) == 0) {
        state->first_onset_host_time.store(frame_host_time(input_time, frame, state->ticks_per_frame), std::memory_order_relaxed);
      }
    }
    state->captured_frames.store(count, std::memory_order_release);
    return noErr;
  }
}  // namespace

TEST_F(VirtualMic, EndToEndToneThroughPlatformApi) {
  if (!driver_installed()) {
    GTEST_SKIP() << SUNSHINE_VMIC_BUNDLE_NAME << " is not installed in " << SUNSHINE_VMIC_INSTALL_DIR;
  }
  const AudioObjectID mic_device = device_for_uid(SUNSHINE_VMIC_DEVICE_UID);
  ASSERT_NE(mic_device, kAudioObjectUnknown);

  auto mic = platf::virtual_mic();
  ASSERT_NE(mic, nullptr);

  capture_state_t state;
  AudioDeviceIOProcID capture_proc = nullptr;
  ASSERT_EQ(AudioDeviceCreateIOProcID(mic_device, capture_io_proc, &state, &capture_proc), noErr);
  const OSStatus capture_started = AudioDeviceStart(mic_device, capture_proc);

  std::uint64_t first_submit_host_time = 0;
  if (capture_started == noErr) {
    // Let both devices settle so the measurement covers the platform path, not device start-up.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    std::vector<float> block(kBlock);
    std::int64_t tone_frame = 0;
    const auto blocks = static_cast<int>(kToneDuration / std::chrono::milliseconds(10));
    auto next = std::chrono::steady_clock::now();
    for (int b = 0; b < blocks; ++b) {
      for (auto &sample : block) {
        const double phase = 2.0 * std::numbers::pi * kToneHz * static_cast<double>(tone_frame++) / SUNSHINE_VMIC_SAMPLE_RATE;
        sample = kToneAmplitude * static_cast<float>(std::sin(phase));
      }
      if (b == 0) {
        first_submit_host_time = mach_absolute_time();
      }
      mic->submit(block);
      next += std::chrono::milliseconds(10);
      std::this_thread::sleep_until(next);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    AudioDeviceStop(mic_device, capture_proc);
  }
  AudioDeviceDestroyIOProcID(mic_device, capture_proc);
  mic.reset();
  ASSERT_EQ(capture_started, noErr);

  const std::size_t captured = state.captured_frames.load(std::memory_order_acquire);
  ASSERT_GE(captured, kAnalysisFrames);
  const auto onset = std::ranges::find_if(state.captured.begin(), state.captured.begin() + captured, [](float sample) {
    return std::fabs(sample) > kOnsetThreshold;
  });
  ASSERT_NE(onset, state.captured.begin() + captured);
  const auto onset_index = static_cast<std::size_t>(onset - state.captured.begin());
  ASSERT_GE(captured - onset_index, kAnalysisFrames);
  const float *window = state.captured.data() + onset_index;
  const double tone_power = goertzel_power(window, kAnalysisFrames, kToneHz);
  const double reference_power = goertzel_power(window, kAnalysisFrames, kReferenceHz);
  EXPECT_GT(tone_power, 100.0 * reference_power);

  const std::uint64_t onset_host = state.first_onset_host_time.load();
  ASSERT_NE(onset_host, 0U);
  const std::int64_t latency_ns = host_ticks_to_ns(static_cast<std::int64_t>(onset_host) - static_cast<std::int64_t>(first_submit_host_time));
  RecordProperty("first_audio_latency_us", static_cast<int>(latency_ns / 1000));
  EXPECT_GE(latency_ns, 0);
  EXPECT_LE(latency_ns, kMaxFirstAudioLatencyNs);
}
#endif
