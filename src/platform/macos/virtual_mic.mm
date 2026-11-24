/**
 * @file src/platform/macos/virtual_mic.mm
 * @brief Definitions for the macOS host virtual microphone.
 */
// standard includes
#include <algorithm>
#include <array>
#include <filesystem>
#include <mutex>
#include <optional>
#include <system_error>
#include <utility>

// platform includes
#include <Block.h>
#include <dispatch/dispatch.h>

// local includes
#include "src/logging.h"
#include "src/mic_jitter_buffer.h"
#include "src/platform/macos/coreaudio_helpers.h"
#include "src/platform/macos/virtual_mic_feed.h"
#include "src/platform/macos/virtual_mic_ids.h"

namespace platf::vmic {
  using namespace std::literals;

  namespace {
    constexpr AudioObjectPropertyAddress kDevicesAddress {
      kAudioHardwarePropertyDevices,
      kAudioObjectPropertyScopeGlobal,
      kAudioObjectPropertyElementMain,
    };

    std::optional<AudioObjectID> device_for_uid(const char *uid) {
      CFStringRef cf_uid = CFStringCreateWithCString(kCFAllocatorDefault, uid, kCFStringEncodingUTF8);
      if (cf_uid == nullptr) {
        BOOST_LOG(error) << "Virtual microphone: failed to create UID string"sv;
        return std::nullopt;
      }
      const AudioObjectPropertyAddress address {
        kAudioHardwarePropertyTranslateUIDToDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
      };
      AudioObjectID device = kAudioObjectUnknown;
      UInt32 size = sizeof(device);
      const OSStatus status = AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, sizeof(cf_uid), &cf_uid, &size, &device);
      CFRelease(cf_uid);
      if (status != noErr) {
        BOOST_LOG(warning) << "Virtual microphone: failed to look up device "sv << uid << ": "sv << ca::Status(status);
        return std::nullopt;
      }
      if (device == kAudioObjectUnknown) {
        return std::nullopt;
      }
      return device;
    }

    /**
     * @brief Check that the feed device takes the mono 48 kHz float audio the render callback produces.
     */
    bool feed_format_supported(AudioObjectID dev) {
      AudioObjectPropertyAddress address {
        kAudioDevicePropertyNominalSampleRate,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
      };
      Float64 rate = 0;
      UInt32 size = sizeof(rate);
      OSStatus status = AudioObjectGetPropertyData(dev, &address, 0, nullptr, &size, &rate);
      if (status != noErr) {
        BOOST_LOG(error) << "Virtual microphone: failed to read feed sample rate: "sv << ca::Status(status);
        return false;
      }
      if (rate != SUNSHINE_VMIC_SAMPLE_RATE) {
        BOOST_LOG(error) << "Virtual microphone: feed runs at "sv << rate << " Hz, expected "sv << SUNSHINE_VMIC_SAMPLE_RATE;
        return false;
      }

      address = {kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain};
      AudioObjectID stream = kAudioObjectUnknown;
      size = sizeof(stream);
      status = AudioObjectGetPropertyData(dev, &address, 0, nullptr, &size, &stream);
      if (status != noErr || size < sizeof(stream)) {
        BOOST_LOG(error) << "Virtual microphone: failed to read feed streams: "sv << ca::Status(status);
        return false;
      }

      address = {kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
      AudioStreamBasicDescription format {};
      size = sizeof(format);
      status = AudioObjectGetPropertyData(stream, &address, 0, nullptr, &size, &format);
      if (status != noErr) {
        BOOST_LOG(error) << "Virtual microphone: failed to read feed format: "sv << ca::Status(status);
        return false;
      }
      if (format.mFormatID != kAudioFormatLinearPCM || (format.mFormatFlags & kAudioFormatFlagIsFloat) == 0 || format.mBitsPerChannel != 32) {
        BOOST_LOG(error) << "Virtual microphone: feed format is not 32-bit float PCM"sv;
        return false;
      }
      return true;
    }

    /**
     * @brief Devices-changed callback shared with the CoreAudio listener block, which can outlive its owner.
     *
     * The callback runs with `mutex` held, so clearing it under the mutex waits out any invocation in flight.
     */
    struct listener_state_t {
      std::mutex mutex;
      std::function<void()> callback;

      void invoke() {
        std::lock_guard lock {mutex};
        if (callback) {
          callback();
        }
      }
    };

    class coreaudio_feed_ops_t: public feed_device_ops {
    public:
      coreaudio_feed_ops_t():
          listener_ {std::make_shared<listener_state_t>()},
          queue_ {dispatch_queue_create("dev.lizardbyte.sunshine.virtual-mic", DISPATCH_QUEUE_SERIAL)} {
      }

      coreaudio_feed_ops_t(const coreaudio_feed_ops_t &) = delete;
      coreaudio_feed_ops_t &operator=(const coreaudio_feed_ops_t &) = delete;

      ~coreaudio_feed_ops_t() override {
        on_devices_changed({});
        stop();
        dispatch_release(queue_);
      }

      std::optional<AudioObjectID> resolve_feed() override {
        return device_for_uid(SUNSHINE_VMIC_FEED_UID);
      }

      bool start(AudioObjectID dev, std::function<void(std::span<float>)> render) override {
        stop();
        if (!feed_format_supported(dev)) {
          return false;
        }

        render_ = std::move(render);
        OSStatus status = AudioDeviceCreateIOProcID(dev, io_proc, this, &proc_);
        if (status != noErr) {
          BOOST_LOG(error) << "Virtual microphone: failed to create feed IOProc: "sv << ca::Status(status);
          proc_ = nullptr;
          render_ = nullptr;
          return false;
        }
        status = AudioDeviceStart(dev, proc_);
        if (status != noErr) {
          BOOST_LOG(error) << "Virtual microphone: failed to start feed device: "sv << ca::Status(status);
          destroy_proc(dev);
          return false;
        }
        device_ = dev;
        return true;
      }

      void stop() override {
        if (proc_ == nullptr) {
          return;
        }
        // A feed that has already disappeared reports a bad device; its IO has stopped regardless.
        const OSStatus status = AudioDeviceStop(device_, proc_);
        if (status != noErr) {
          BOOST_LOG(debug) << "Virtual microphone: feed device stop returned "sv << ca::Status(status);
        }
        destroy_proc(device_);
        device_ = kAudioObjectUnknown;
      }

      void on_devices_changed(std::function<void()> cb) override {
        if (!cb) {
          if (block_ != nullptr) {
            const OSStatus status = AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &kDevicesAddress, queue_, block_);
            if (status != noErr) {
              BOOST_LOG(warning) << "Virtual microphone: failed to remove device listener: "sv << ca::Status(status);
            }
            Block_release(block_);
            block_ = nullptr;
          }
          // Must be done after removal and without other locks held: it waits for an in-flight callback.
          std::lock_guard lock {listener_->mutex};
          listener_->callback = nullptr;
          return;
        }

        {
          std::lock_guard lock {listener_->mutex};
          listener_->callback = std::move(cb);
        }
        if (block_ != nullptr) {
          return;
        }
        auto listener = listener_;
        AudioObjectPropertyListenerBlock block = Block_copy(^(UInt32, const AudioObjectPropertyAddress *) {
          listener->invoke();
        });
        const OSStatus status = AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &kDevicesAddress, queue_, block);
        if (status != noErr) {
          BOOST_LOG(error) << "Virtual microphone: failed to add device listener, feed reconnection disabled: "sv << ca::Status(status);
          Block_release(block);
          return;
        }
        block_ = block;
      }

    private:
      static constexpr std::size_t kScratchFrames = 1024;

      void destroy_proc(AudioObjectID dev) {
        const OSStatus status = AudioDeviceDestroyIOProcID(dev, proc_);
        if (status != noErr) {
          BOOST_LOG(debug) << "Virtual microphone: feed IOProc destroy returned "sv << ca::Status(status);
        }
        proc_ = nullptr;
        render_ = nullptr;
      }

      static OSStatus io_proc(AudioObjectID, const AudioTimeStamp *, const AudioBufferList *, const AudioTimeStamp *, AudioBufferList *output, const AudioTimeStamp *, void *user_data) {
        auto *self = static_cast<coreaudio_feed_ops_t *>(user_data);
        if (output == nullptr) {
          return noErr;
        }
        for (UInt32 b = 0; b < output->mNumberBuffers; ++b) {
          AudioBuffer &buffer = output->mBuffers[b];
          auto *samples = static_cast<float *>(buffer.mData);
          if (samples == nullptr) {
            continue;
          }
          const UInt32 channels = std::max<UInt32>(buffer.mNumberChannels, 1);
          const std::size_t frames = buffer.mDataByteSize / (sizeof(float) * channels);
          if (b != 0) {
            std::fill_n(samples, frames * channels, 0.0f);
          } else if (channels == 1) {
            self->render_(std::span<float>(samples, frames));
          } else {
            self->render_interleaved(samples, frames, channels);
          }
        }
        return noErr;
      }

      void render_interleaved(float *samples, std::size_t frames, UInt32 channels) noexcept {
        for (std::size_t offset = 0; offset < frames; offset += kScratchFrames) {
          const std::size_t count = std::min(kScratchFrames, frames - offset);
          render_(std::span<float>(scratch_.data(), count));
          for (std::size_t frame = 0; frame < count; ++frame) {
            std::fill_n(samples + (offset + frame) * channels, channels, scratch_[frame]);
          }
        }
      }

      std::shared_ptr<listener_state_t> listener_;
      dispatch_queue_t queue_;
      AudioObjectPropertyListenerBlock block_ = nullptr;

      AudioObjectID device_ = kAudioObjectUnknown;
      AudioDeviceIOProcID proc_ = nullptr;
      std::function<void(std::span<float>)> render_;  ///< Read by the IOProc; changed only while it is stopped.
      std::array<float, kScratchFrames> scratch_ {};  ///< IOProc-only.
    };

    /**
     * @brief Virtual microphone that keeps the feed device running and plays queued audio into it.
     *
     * Threading: the jitter buffer has one producer, so every producer-side call (submit, reset and the reset on
     * feed start) is serialised by `buffer_mutex_`. `device_mutex_` serialises feed start and stop between the
     * constructor, the devices-changed callback and the destructor, and is taken before `buffer_mutex_`. The
     * IOProc only calls the buffer's lock-free pull().
     */
    class virtual_mic_impl_t: public virtual_mic_t {
    public:
      explicit virtual_mic_impl_t(std::unique_ptr<feed_device_ops> ops):
          ops_ {std::move(ops)} {
        // Registered before the first look-up so a device arriving in between is not missed.
        ops_->on_devices_changed([this]() {
          reconcile();
        });
        reconcile();
      }

      virtual_mic_impl_t(const virtual_mic_impl_t &) = delete;
      virtual_mic_impl_t &operator=(const virtual_mic_impl_t &) = delete;

      ~virtual_mic_impl_t() override {
        // Unregistering waits for an in-flight callback, which takes device_mutex_, so it must happen unlocked.
        ops_->on_devices_changed({});
        std::lock_guard lock {device_mutex_};
        stop_feed();
      }

      void submit(std::span<const float> pcm_48k_mono) override {
        std::lock_guard lock {buffer_mutex_};
        if (accepting_) {
          buffer_.push(pcm_48k_mono);
        }
      }

      void reset() override {
        std::lock_guard lock {buffer_mutex_};
        buffer_.reset();
      }

    private:
      void reconcile() {
        std::lock_guard lock {device_mutex_};
        const auto feed = ops_->resolve_feed();
        // An unchanged ID does not prove the running IOProc is alive: after a coreaudiod restart the feed can return
        // under the same ID with our proc registered on the dead server, and the notifications may never show it
        // missing. The ops cannot report liveness, so any device-list change restarts the feed.
        if (feed && feed == running_device_) {
          BOOST_LOG(info) << "Virtual microphone: device list changed, restarting feed device"sv;
        }

        const bool was_running = running_device_.has_value();
        stop_feed();
        if (!feed) {
          if (was_running) {
            BOOST_LOG(warning) << "Virtual microphone: feed device disappeared"sv;
          }
          return;
        }

        {
          // Audio queued before a reconnect is stale.
          std::lock_guard buffer_lock {buffer_mutex_};
          buffer_.reset();
          accepting_ = true;
        }
        if (ops_->start(*feed, [this](std::span<float> out) {
              buffer_.pull(out);
            })) {
          running_device_ = feed;
          BOOST_LOG(info) << "Virtual microphone: feed device started"sv;
          return;
        }
        std::lock_guard buffer_lock {buffer_mutex_};
        accepting_ = false;
      }

      void stop_feed() {
        if (!running_device_) {
          return;
        }
        ops_->stop();
        running_device_.reset();
        std::lock_guard buffer_lock {buffer_mutex_};
        accepting_ = false;
      }

      audio::mic_jitter_buffer_t buffer_;

      std::mutex device_mutex_;
      std::optional<AudioObjectID> running_device_;  ///< Guarded by device_mutex_.

      std::mutex buffer_mutex_;
      bool accepting_ = false;  ///< Guarded by buffer_mutex_; false while no feed is running, so audio is dropped.

      // Declared last so its destructor unregisters the listener before the members callbacks touch are destroyed.
      std::unique_ptr<feed_device_ops> ops_;
    };
  }  // namespace

  std::unique_ptr<feed_device_ops> coreaudio_feed_ops() {
    return std::make_unique<coreaudio_feed_ops_t>();
  }

  std::unique_ptr<virtual_mic_t> make_virtual_mic(std::unique_ptr<feed_device_ops> ops) {
    return std::make_unique<virtual_mic_impl_t>(std::move(ops));
  }
}  // namespace platf::vmic

namespace platf {
  using namespace std::literals;

  virtual_mic_status_e virtual_mic_status() {
    std::error_code ec;
    if (!std::filesystem::exists(std::filesystem::path(SUNSHINE_VMIC_INSTALL_DIR) / SUNSHINE_VMIC_BUNDLE_NAME, ec)) {
      return virtual_mic_status_e::not_installed;
    }
    return vmic::device_for_uid(SUNSHINE_VMIC_FEED_UID) ? virtual_mic_status_e::ready : virtual_mic_status_e::installed_not_loaded;
  }

  std::unique_ptr<virtual_mic_t> virtual_mic() {
    const auto status = virtual_mic_status();
    if (status != virtual_mic_status_e::ready) {
      BOOST_LOG(info) << "Virtual microphone unavailable: driver "sv << (status == virtual_mic_status_e::not_installed ? "is not installed"sv : "is installed but not loaded"sv);
      return nullptr;
    }
    return vmic::make_virtual_mic(vmic::coreaudio_feed_ops());
  }
}  // namespace platf
