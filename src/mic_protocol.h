/**
 * @file src/mic_protocol.h
 * @brief Declarations for the client microphone packet format.
 */
#pragma once

// standard includes
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

// local includes
#include "crypto.h"

namespace mic {
  constexpr std::uint32_t host_feature_flag = 0x80000000;  ///< Host feature bit advertised in DESCRIBE.
  constexpr std::uint32_t client_feature_flag = 0x80000000;  ///< Client feature bit sent in ANNOUNCE.
  constexpr std::string_view stream_type = "mic";  ///< RTSP stream type token.
  constexpr std::uint8_t rtp_payload_type = 97;  ///< RTP payload type of mic packets.
  constexpr std::size_t header_size = 40;  ///< RTP header, nonce and GCM tag.
  constexpr std::size_t max_opus_frame_bytes = 1000;  ///< Largest accepted Opus frame.
  constexpr std::uint32_t samples_per_frame = 480;  ///< 10 ms at 48 kHz.

  /**
   * @brief Decrypted microphone packet.
   */
  struct packet_t {
    std::uint16_t sequence;  ///< RTP sequence number.
    std::uint32_t timestamp;  ///< RTP timestamp in 48 kHz samples.
    std::uint64_t counter;  ///< Per-session packet counter carried in the nonce.
    std::span<const std::uint8_t> opus;  ///< Opus frame, valid until the next `open` call.
  };

  /**
   * @brief Validates, authenticates and decrypts microphone datagrams, rejecting replays.
   */
  class opener_t {
  public:
    /**
     * @brief Construct an opener for the session key.
     *
     * @param key AES-128 session key.
     */
    explicit opener_t(const crypto::aes_t &key);

    /**
     * @brief Open a datagram.
     *
     * @param datagram Raw UDP payload.
     * @return The packet, or `std::nullopt` if malformed, unauthenticated or not newer than the highest accepted counter.
     */
    std::optional<packet_t> open(std::span<const std::uint8_t> datagram);

    /**
     * @brief Number of datagrams rejected so far.
     */
    std::uint64_t rejected() const;

  private:
    crypto::cipher::gcm_t _cipher;
    crypto::aes_t _iv;
    std::vector<std::uint8_t> _plaintext;
    std::optional<std::uint64_t> _highest;
    std::uint64_t _rejected = 0;
  };

  /**
   * @brief Encrypt one Opus frame into a microphone datagram.
   *
   * @param key AES-128 session key.
   * @param sequence RTP sequence number.
   * @param timestamp RTP timestamp in 48 kHz samples.
   * @param counter Packet counter, starting at 0 and incrementing per packet.
   * @param opus Opus frame of 1 to `max_opus_frame_bytes` bytes.
   * @param out Output buffer of at least `header_size + opus.size()` bytes.
   * @return Bytes written, or -1 on invalid arguments or failure.
   */
  int seal(const crypto::aes_t &key, std::uint16_t sequence, std::uint32_t timestamp, std::uint64_t counter, std::span<const std::uint8_t> opus, std::span<std::uint8_t> out);
}  // namespace mic
