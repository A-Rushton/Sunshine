/**
 * @file src/platform/macos/virtual_mic_feed.h
 * @brief Feed-device seam for the macOS virtual microphone.
 */
#pragma once

// standard includes
#include <functional>
#include <memory>
#include <optional>
#include <span>

// platform includes
#include <CoreAudio/CoreAudio.h>

// local includes
#include "src/platform/common.h"

namespace platf::vmic {
  /**
   * @brief Operations on the hidden feed device that the virtual microphone plays into.
   *
   * resolve_feed(), start() and stop() are called from non-real-time threads and never concurrently with each other.
   */
  struct feed_device_ops {
    virtual ~feed_device_ops() = default;

    /**
     * @brief Look up the feed device.
     *
     * @return Feed device, or std::nullopt when the driver is not loaded.
     */
    virtual std::optional<AudioObjectID> resolve_feed() = 0;

    /**
     * @brief Start rendering into the feed device.
     *
     * `render` is called on the device's real-time thread with a mono 48 kHz buffer to fill, until stop() returns.
     *
     * @param dev Feed device returned by resolve_feed().
     * @param render Real-time render callback.
     * @return True if the device started.
     */
    virtual bool start(AudioObjectID dev, std::function<void(std::span<float>)> render) = 0;

    /**
     * @brief Stop rendering. Once this returns `render` is no longer running and will not be called again.
     */
    virtual void stop() = 0;

    /**
     * @brief Set the callback invoked, on an arbitrary thread, when the system's device list changes.
     *
     * Replaces any earlier callback. An empty function unregisters; once that call returns, no callback is running
     * or will run. The callback may be invoked concurrently with the other operations.
     *
     * @param cb Callback, or an empty function to unregister.
     */
    virtual void on_devices_changed(std::function<void()> cb) = 0;
  };

  /**
   * @brief Create the CoreAudio implementation of the feed device operations.
   *
   * @return Feed device operations.
   */
  std::unique_ptr<feed_device_ops> coreaudio_feed_ops();

  /**
   * @brief Create a virtual microphone that renders through `ops`, following the feed device as it comes and goes.
   *
   * @param ops Feed device operations.
   * @return Virtual microphone.
   */
  std::unique_ptr<virtual_mic_t> make_virtual_mic(std::unique_ptr<feed_device_ops> ops);
}  // namespace platf::vmic
