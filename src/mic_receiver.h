/**
 * @file src/mic_receiver.h
 * @brief Declarations for the client microphone receiver.
 */
#pragma once

// standard includes
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

// lib includes
#include <opus/opus.h>

// local includes
#include "mic_protocol.h"
#include "platform/common.h"

namespace mic {
  /**
   * @brief Receiver counters.
   */
  struct receiver_stats_t {
    std::uint64_t packets;  ///< Packets decoded.
    std::uint64_t rejected;  ///< Datagrams rejected by the packet opener.
    std::uint64_t late;  ///< Packets older than the expected sequence number.
    std::uint64_t lost;  ///< Frames lost to gaps or decoder errors.
    std::uint64_t fec_recovered;  ///< Frames recovered from in-band FEC.
    std::uint64_t concealed;  ///< Frames synthesised by packet loss concealment.
    std::uint64_t resyncs;  ///< Gaps too long to conceal, after which the stream restarted.
  };

  /**
   * @brief Decodes client microphone datagrams, conceals loss and feeds the virtual microphone.
   *
   * Not thread safe: call from the microphone socket thread only.
   */
  class receiver_t {
  public:
    /**
     * @brief Construct a receiver.
     *
     * @param key AES-128 session key.
     * @param sink Virtual microphone receiving the decoded audio.
     */
    receiver_t(const crypto::aes_t &key, platf::virtual_mic_t &sink);

    /**
     * @brief Process one UDP payload.
     *
     * @param datagram Raw UDP payload.
     */
    void on_datagram(std::span<const std::uint8_t> datagram);

    /**
     * @brief Get a snapshot of the counters.
     */
    receiver_stats_t stats() const;

  private:
    struct decoder_deleter_t {
      void operator()(OpusDecoder *decoder) const;
    };

    bool decode(std::span<const std::uint8_t> opus, bool fec);
    void conceal();
    void submit_frame();
    void resync();

    opener_t _opener;
    platf::virtual_mic_t &_sink;
    std::unique_ptr<OpusDecoder, decoder_deleter_t> _decoder;
    std::array<float, samples_per_frame> _pcm;
    std::optional<std::uint16_t> _expected;
    receiver_stats_t _stats {};
  };
}  // namespace mic
