/**
 * @file tests/unit/platform/macos/test_virtual_mic_driver.mm
 * @brief Loopback tests for the installed virtual microphone audio plugin.
 */
#ifdef __APPLE__
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <algorithm>
  #include <atomic>
  #include <chrono>
  #include <climits>
  #include <cmath>
  #include <cstdint>
  #include <filesystem>
  #include <numbers>
  #include <thread>
  #include <vector>

  // platform includes
  #include <CoreAudio/CoreAudio.h>
  #include <CoreFoundation/CoreFoundation.h>
  #include <mach/mach_time.h>

  // local includes
  #include <src/platform/macos/virtual_mic_ids.h>

namespace {
  constexpr double kToneHz = 1000.0;
  constexpr double kReferenceHz = 3000.0;
  constexpr float kToneAmplitude = 0.5f;
  constexpr float kOnsetThreshold = 0.1f;
  constexpr auto kRunDuration = std::chrono::seconds(1);
  constexpr std::size_t kAnalysisFrames = SUNSHINE_VMIC_SAMPLE_RATE / 2;
  constexpr std::int64_t kMaxLoopbackLatencyNs = 20'000'000;
  constexpr std::int64_t kMaxLoopbackLatencyFrames = SUNSHINE_VMIC_SAMPLE_RATE / 50;
  constexpr float kSampleTolerance = 1e-4f;
  constexpr float kNearZero = 1e-3f;
  constexpr std::size_t kMaxNearZeroRun = 2;
  constexpr std::int64_t kNoSampleTime = INT64_MIN;

  bool driver_installed() {
    return std::filesystem::exists(std::filesystem::path(SUNSHINE_VMIC_INSTALL_DIR) / SUNSHINE_VMIC_BUNDLE_NAME);
  }

  AudioObjectPropertyAddress global_address(AudioObjectPropertySelector selector, AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
    return {selector, scope, kAudioObjectPropertyElementMain};
  }

  AudioObjectID device_for_uid(const char *uid) {
    CFStringRef cf_uid = CFStringCreateWithCString(kCFAllocatorDefault, uid, kCFStringEncodingUTF8);
    AudioObjectID device = kAudioObjectUnknown;
    UInt32 size = sizeof(device);
    const auto address = global_address(kAudioHardwarePropertyTranslateUIDToDevice);
    const OSStatus status = AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, sizeof(cf_uid), &cf_uid, &size, &device);
    CFRelease(cf_uid);
    return status == noErr ? device : kAudioObjectUnknown;
  }

  template<typename T>
  OSStatus get_scalar(AudioObjectID object, const AudioObjectPropertyAddress &address, T &value) {
    UInt32 size = sizeof(T);
    return AudioObjectGetPropertyData(object, &address, 0, nullptr, &size, &value);
  }

  std::vector<AudioObjectID> get_object_list(AudioObjectID object, const AudioObjectPropertyAddress &address) {
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(object, &address, 0, nullptr, &size) != noErr) {
      return {};
    }
    std::vector<AudioObjectID> objects(size / sizeof(AudioObjectID));
    if (AudioObjectGetPropertyData(object, &address, 0, nullptr, &size, objects.data()) != noErr) {
      return {};
    }
    objects.resize(size / sizeof(AudioObjectID));
    return objects;
  }

  double host_ticks_per_frame() {
    mach_timebase_info_data_t timebase {};
    mach_timebase_info(&timebase);
    const double ticks_per_second = 1e9 * timebase.denom / timebase.numer;
    return ticks_per_second / SUNSHINE_VMIC_SAMPLE_RATE;
  }

  std::int64_t host_ticks_to_ns(std::int64_t ticks) {
    mach_timebase_info_data_t timebase {};
    mach_timebase_info(&timebase);
    return ticks * timebase.numer / timebase.denom;
  }

  double goertzel_power(const float *samples, std::size_t count, double frequency) {
    const double coefficient = 2.0 * std::cos(2.0 * std::numbers::pi * frequency / SUNSHINE_VMIC_SAMPLE_RATE);
    double previous = 0.0;
    double previous2 = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
      const double current = samples[i] + coefficient * previous - previous2;
      previous2 = previous;
      previous = current;
    }
    return previous * previous + previous2 * previous2 - coefficient * previous * previous2;
  }

  /**
   * @brief Tone sample for a frame index counted from the start of the tone.
   */
  float tone_sample(std::int64_t tone_frame) {
    const double phase = 2.0 * std::numbers::pi * kToneHz * static_cast<double>(tone_frame) / SUNSHINE_VMIC_SAMPLE_RATE;
    return kToneAmplitude * static_cast<float>(std::sin(phase));
  }

  /**
   * @brief State shared between the feed and microphone IOProcs.
   *
   * The tone is a pure function of device sample time, so every captured frame has exactly one expected value.
   */
  struct loopback_state_t {
    double ticks_per_frame = host_ticks_per_frame();
    std::atomic<std::int64_t> tone_start_sample {kNoSampleTime};  ///< Sample time of tone frame 0.
    std::atomic<std::int64_t> tone_end_sample {kNoSampleTime};  ///< Sample time just past the last tone frame written.
    std::atomic<std::uint64_t> first_tone_host_time {0};
    std::vector<float> captured;
    std::vector<std::int64_t> captured_sample_times;
    std::atomic<std::size_t> captured_frames {0};
    std::atomic<std::uint64_t> first_onset_host_time {0};
    std::atomic<bool> feed_stopping {false};
    std::atomic<std::size_t> frames_captured_before_feed_stop {0};  ///< Frames the mic read while the feed still ran.
  };

  bool sample_time_valid(const AudioTimeStamp *time) {
    return time != nullptr && (time->mFlags & kAudioTimeStampSampleTimeValid) != 0;
  }

  std::uint64_t frame_host_time(const AudioTimeStamp *time, UInt32 frame, double ticks_per_frame) {
    if (time == nullptr || (time->mFlags & kAudioTimeStampHostTimeValid) == 0) {
      return 0;
    }
    return time->mHostTime + static_cast<std::uint64_t>(std::llround(frame * ticks_per_frame));
  }

  OSStatus feed_io_proc(AudioObjectID, const AudioTimeStamp *, const AudioBufferList *, const AudioTimeStamp *, AudioBufferList *output, const AudioTimeStamp *output_time, void *user_data) {
    auto *state = static_cast<loopback_state_t *>(user_data);
    if (output == nullptr || output->mNumberBuffers == 0) {
      return noErr;
    }
    for (UInt32 b = 1; b < output->mNumberBuffers; ++b) {
      std::fill_n(static_cast<std::uint8_t *>(output->mBuffers[b].mData), output->mBuffers[b].mDataByteSize, 0);
    }

    AudioBuffer &buffer = output->mBuffers[0];
    const UInt32 channels = std::max<UInt32>(buffer.mNumberChannels, 1);
    const UInt32 frames = buffer.mDataByteSize / (sizeof(float) * channels);
    auto *samples = static_cast<float *>(buffer.mData);
    if (!sample_time_valid(output_time)) {
      std::fill_n(samples, frames * channels, 0.0f);
      return noErr;
    }
    const auto first_sample = static_cast<std::int64_t>(output_time->mSampleTime);
    std::int64_t tone_start = state->tone_start_sample.load(std::memory_order_relaxed);
    if (tone_start == kNoSampleTime) {
      tone_start = first_sample;
      state->tone_start_sample.store(tone_start, std::memory_order_relaxed);
    }
    for (UInt32 frame = 0; frame < frames; ++frame) {
      const float sample = tone_sample(first_sample + frame - tone_start);
      std::fill_n(samples + frame * channels, channels, sample);
      if (sample != 0.0f && state->first_tone_host_time.load(std::memory_order_relaxed) == 0) {
        state->first_tone_host_time.store(frame_host_time(output_time, frame, state->ticks_per_frame), std::memory_order_relaxed);
      }
    }
    state->tone_end_sample.store(first_sample + frames, std::memory_order_release);
    return noErr;
  }

  OSStatus mic_io_proc(AudioObjectID, const AudioTimeStamp *, const AudioBufferList *input, const AudioTimeStamp *input_time, AudioBufferList *, const AudioTimeStamp *, void *user_data) {
    auto *state = static_cast<loopback_state_t *>(user_data);
    if (input == nullptr || input->mNumberBuffers == 0) {
      return noErr;
    }

    const AudioBuffer &buffer = input->mBuffers[0];
    const UInt32 channels = std::max<UInt32>(buffer.mNumberChannels, 1);
    const UInt32 frames = buffer.mDataByteSize / (sizeof(float) * channels);
    const auto *samples = static_cast<const float *>(buffer.mData);
    if (!sample_time_valid(input_time)) {
      return noErr;
    }
    const auto first_sample = static_cast<std::int64_t>(input_time->mSampleTime);
    // The input for this callback was read from the plugin before the callback ran, so if the feed has not yet
    // been asked to stop, its StopIO cannot have cleared the loopback ring under this buffer.
    const bool feed_running = !state->feed_stopping.load(std::memory_order_acquire);
    std::size_t count = state->captured_frames.load(std::memory_order_relaxed);
    for (UInt32 frame = 0; frame < frames && count < state->captured.size(); ++frame) {
      const float sample = samples[frame * channels];
      state->captured_sample_times[count] = first_sample + frame;
      state->captured[count++] = sample;
      if (std::fabs(sample) > kOnsetThreshold && state->first_onset_host_time.load(std::memory_order_relaxed) == 0) {
        state->first_onset_host_time.store(frame_host_time(input_time, frame, state->ticks_per_frame), std::memory_order_relaxed);
      }
    }
    state->captured_frames.store(count, std::memory_order_release);
    if (feed_running) {
      state->frames_captured_before_feed_stop.store(count, std::memory_order_relaxed);
    }
    return noErr;
  }
}  // namespace

TEST(VirtualMicDriver, FeedIsHiddenAndResolvableByUid) {
  if (!driver_installed()) {
    GTEST_SKIP() << SUNSHINE_VMIC_BUNDLE_NAME << " is not installed in " << SUNSHINE_VMIC_INSTALL_DIR;
  }

  const AudioObjectID mic = device_for_uid(SUNSHINE_VMIC_DEVICE_UID);
  const AudioObjectID feed = device_for_uid(SUNSHINE_VMIC_FEED_UID);
  ASSERT_NE(mic, kAudioObjectUnknown);
  ASSERT_NE(feed, kAudioObjectUnknown);

  UInt32 hidden = 0;
  ASSERT_EQ(get_scalar(feed, global_address(kAudioDevicePropertyIsHidden), hidden), noErr);
  EXPECT_EQ(hidden, 1U);

  const auto devices = get_object_list(kAudioObjectSystemObject, global_address(kAudioHardwarePropertyDevices));
  EXPECT_EQ(std::ranges::find(devices, feed), devices.end());
  EXPECT_NE(std::ranges::find(devices, mic), devices.end());

  Float64 rate = 0;
  ASSERT_EQ(get_scalar(mic, global_address(kAudioDevicePropertyNominalSampleRate), rate), noErr);
  EXPECT_EQ(rate, 48000.0);

  const auto streams = get_object_list(mic, global_address(kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput));
  ASSERT_EQ(streams.size(), 1U);
  AudioStreamBasicDescription format {};
  ASSERT_EQ(get_scalar(streams[0], global_address(kAudioStreamPropertyVirtualFormat), format), noErr);
  EXPECT_EQ(format.mFormatID, kAudioFormatLinearPCM);
  EXPECT_EQ(format.mChannelsPerFrame, 1U);
  EXPECT_EQ(format.mBitsPerChannel, 32U);
  EXPECT_NE(format.mFormatFlags & kAudioFormatFlagIsFloat, 0U);
}

TEST(VirtualMicDriver, ToneWrittenToFeedArrivesOnMic) {
  if (!driver_installed()) {
    GTEST_SKIP() << SUNSHINE_VMIC_BUNDLE_NAME << " is not installed in " << SUNSHINE_VMIC_INSTALL_DIR;
  }

  const AudioObjectID mic = device_for_uid(SUNSHINE_VMIC_DEVICE_UID);
  const AudioObjectID feed = device_for_uid(SUNSHINE_VMIC_FEED_UID);
  ASSERT_NE(mic, kAudioObjectUnknown);
  ASSERT_NE(feed, kAudioObjectUnknown);

  loopback_state_t state;
  state.captured.resize(SUNSHINE_VMIC_SAMPLE_RATE * 2);
  state.captured_sample_times.resize(state.captured.size());

  AudioDeviceIOProcID mic_proc = nullptr;
  AudioDeviceIOProcID feed_proc = nullptr;
  ASSERT_EQ(AudioDeviceCreateIOProcID(mic, mic_io_proc, &state, &mic_proc), noErr);
  ASSERT_EQ(AudioDeviceCreateIOProcID(feed, feed_io_proc, &state, &feed_proc), noErr);

  // Capture starts first so the onset measurement is not hidden by stale buffered feed audio.
  const OSStatus mic_started = AudioDeviceStart(mic, mic_proc);
  const OSStatus feed_started = mic_started == noErr ? AudioDeviceStart(feed, feed_proc) : mic_started;
  if (feed_started == noErr) {
    std::this_thread::sleep_for(kRunDuration);
    state.feed_stopping.store(true, std::memory_order_release);
    AudioDeviceStop(feed, feed_proc);
  }
  if (mic_started == noErr) {
    AudioDeviceStop(mic, mic_proc);
  }
  AudioDeviceDestroyIOProcID(feed, feed_proc);
  AudioDeviceDestroyIOProcID(mic, mic_proc);
  ASSERT_EQ(mic_started, noErr);
  ASSERT_EQ(feed_started, noErr);

  const std::size_t captured = state.captured_frames.load(std::memory_order_acquire);
  ASSERT_GE(captured, kAnalysisFrames);
  const float *window = state.captured.data() + captured - kAnalysisFrames;
  const double tone_power = goertzel_power(window, kAnalysisFrames, kToneHz);
  const double reference_power = goertzel_power(window, kAnalysisFrames, kReferenceHz);
  EXPECT_GT(tone_power, 100.0 * reference_power);

  const std::uint64_t tone_start_host = state.first_tone_host_time.load();
  const std::uint64_t onset_host = state.first_onset_host_time.load();
  ASSERT_NE(tone_start_host, 0U);
  ASSERT_NE(onset_host, 0U);
  const std::int64_t latency_ns = host_ticks_to_ns(static_cast<std::int64_t>(onset_host) - static_cast<std::int64_t>(tone_start_host));
  EXPECT_GE(latency_ns, 0);
  EXPECT_LE(latency_ns, kMaxLoopbackLatencyNs);

  // Locate the delay by sample time: the first captured frame above the onset threshold must be the first tone frame
  // above it, so the difference in their sample times is the loopback delay.
  const std::int64_t tone_start = state.tone_start_sample.load();
  const std::int64_t tone_end = state.tone_end_sample.load(std::memory_order_acquire);
  ASSERT_NE(tone_start, kNoSampleTime);
  std::int64_t tone_onset_frame = 0;
  while (std::fabs(tone_sample(tone_onset_frame)) <= kOnsetThreshold) {
    ++tone_onset_frame;
  }
  const auto onset = std::ranges::find_if(state.captured.begin(), state.captured.begin() + captured, [](float sample) {
    return std::fabs(sample) > kOnsetThreshold;
  });
  ASSERT_NE(onset, state.captured.begin() + captured);
  const auto onset_index = static_cast<std::size_t>(onset - state.captured.begin());
  const std::int64_t delay = state.captured_sample_times[onset_index] - tone_start - tone_onset_frame;
  EXPECT_GE(delay, 0);
  EXPECT_LE(delay, kMaxLoopbackLatencyFrames);

  // Every frame read from onset until the feed was asked to stop must carry the tone at that same delay: no dropped,
  // repeated or zero-filled frames and no drift in the delay. Frames after that are excluded because the feed's StopIO
  // deliberately clears the ring, discarding the final frames still within the loopback lag.
  const std::size_t continuity_end = state.frames_captured_before_feed_stop.load();
  std::size_t checked = 0;
  std::size_t mismatched = 0;
  std::size_t near_zero_run = 0;
  std::size_t longest_near_zero_run = 0;
  std::int64_t first_mismatch = kNoSampleTime;
  for (std::size_t i = onset_index; i < continuity_end; ++i) {
    const std::int64_t tone_frame = state.captured_sample_times[i] - delay - tone_start;
    if (tone_frame + tone_start >= tone_end) {
      break;
    }
    ++checked;
    const float sample = state.captured[i];
    if (std::fabs(sample - tone_sample(tone_frame)) > kSampleTolerance) {
      if (mismatched++ == 0) {
        first_mismatch = state.captured_sample_times[i];
      }
    }
    near_zero_run = std::fabs(sample) < kNearZero ? near_zero_run + 1 : 0;
    longest_near_zero_run = std::max(longest_near_zero_run, near_zero_run);
  }
  EXPECT_GE(checked, kAnalysisFrames);
  EXPECT_EQ(mismatched, 0U) << "first mismatch at sample time " << first_mismatch << ", delay " << delay << " frames";
  EXPECT_LE(longest_near_zero_run, kMaxNearZeroRun);
  RecordProperty("loopback_delay_frames", static_cast<int>(delay));
  RecordProperty("continuity_frames_checked", static_cast<int>(checked));
  RecordProperty("longest_near_zero_run", static_cast<int>(longest_near_zero_run));
}
#endif
