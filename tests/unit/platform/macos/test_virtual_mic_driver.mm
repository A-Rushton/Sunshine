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
   * @brief State shared between the feed and microphone IOProcs.
   */
  struct loopback_state_t {
    double ticks_per_frame = host_ticks_per_frame();
    std::uint64_t tone_frame = 0;  ///< Next tone frame index; only touched by the feed IOProc.
    std::atomic<std::uint64_t> first_tone_host_time {0};
    std::vector<float> captured;
    std::atomic<std::size_t> captured_frames {0};
    std::atomic<std::uint64_t> first_onset_host_time {0};
  };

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
    for (UInt32 frame = 0; frame < frames; ++frame) {
      const double phase = 2.0 * std::numbers::pi * kToneHz * static_cast<double>(state->tone_frame++) / SUNSHINE_VMIC_SAMPLE_RATE;
      const float sample = kToneAmplitude * static_cast<float>(std::sin(phase));
      std::fill_n(samples + frame * channels, channels, sample);
      if (sample != 0.0f && state->first_tone_host_time.load(std::memory_order_relaxed) == 0) {
        state->first_tone_host_time.store(frame_host_time(output_time, frame, state->ticks_per_frame), std::memory_order_relaxed);
      }
    }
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

  AudioDeviceIOProcID mic_proc = nullptr;
  AudioDeviceIOProcID feed_proc = nullptr;
  ASSERT_EQ(AudioDeviceCreateIOProcID(mic, mic_io_proc, &state, &mic_proc), noErr);
  ASSERT_EQ(AudioDeviceCreateIOProcID(feed, feed_io_proc, &state, &feed_proc), noErr);

  // Capture starts first so the onset measurement is not hidden by stale buffered feed audio.
  const OSStatus mic_started = AudioDeviceStart(mic, mic_proc);
  const OSStatus feed_started = mic_started == noErr ? AudioDeviceStart(feed, feed_proc) : mic_started;
  if (feed_started == noErr) {
    std::this_thread::sleep_for(kRunDuration);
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

  const std::uint64_t tone_start = state.first_tone_host_time.load();
  const std::uint64_t onset = state.first_onset_host_time.load();
  ASSERT_NE(tone_start, 0U);
  ASSERT_NE(onset, 0U);
  const std::int64_t latency_ns = host_ticks_to_ns(static_cast<std::int64_t>(onset) - static_cast<std::int64_t>(tone_start));
  EXPECT_LE(latency_ns, kMaxLoopbackLatencyNs);
}
#endif
