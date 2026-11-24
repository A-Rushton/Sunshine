/**
 * @file tests/unit/platform/macos/coreaudio_test_helpers.h
 * @brief CoreAudio helpers shared by the virtual microphone tests.
 */
#pragma once

#ifdef __APPLE__
  // standard includes
  #include <cmath>
  #include <cstdint>
  #include <filesystem>
  #include <numbers>
  #include <vector>

  // platform includes
  #include <CoreAudio/CoreAudio.h>
  #include <CoreFoundation/CoreFoundation.h>
  #include <mach/mach_time.h>

  // local includes
  #include <src/platform/macos/virtual_mic_ids.h>

namespace vmic_test {
  inline bool driver_installed() {
    return std::filesystem::exists(std::filesystem::path(SUNSHINE_VMIC_INSTALL_DIR) / SUNSHINE_VMIC_BUNDLE_NAME);
  }

  inline AudioObjectPropertyAddress global_address(AudioObjectPropertySelector selector, AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
    return {selector, scope, kAudioObjectPropertyElementMain};
  }

  inline AudioObjectID device_for_uid(const char *uid) {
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

  inline std::vector<AudioObjectID> get_object_list(AudioObjectID object, const AudioObjectPropertyAddress &address) {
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

  inline double host_ticks_per_frame() {
    mach_timebase_info_data_t timebase {};
    mach_timebase_info(&timebase);
    const double ticks_per_second = 1e9 * timebase.denom / timebase.numer;
    return ticks_per_second / SUNSHINE_VMIC_SAMPLE_RATE;
  }

  inline std::int64_t host_ticks_to_ns(std::int64_t ticks) {
    mach_timebase_info_data_t timebase {};
    mach_timebase_info(&timebase);
    return ticks * timebase.numer / timebase.denom;
  }

  inline double goertzel_power(const float *samples, std::size_t count, double frequency) {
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

  inline bool sample_time_valid(const AudioTimeStamp *time) {
    return time != nullptr && (time->mFlags & kAudioTimeStampSampleTimeValid) != 0;
  }

  /**
   * @brief Host time of a frame within an IOProc buffer, or zero when the timestamp has no host time.
   */
  inline std::uint64_t frame_host_time(const AudioTimeStamp *time, UInt32 frame, double ticks_per_frame) {
    if (time == nullptr || (time->mFlags & kAudioTimeStampHostTimeValid) == 0) {
      return 0;
    }
    return time->mHostTime + static_cast<std::uint64_t>(std::llround(frame * ticks_per_frame));
  }
}  // namespace vmic_test
#endif
