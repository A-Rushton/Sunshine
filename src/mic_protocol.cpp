/**
 * @file src/mic_protocol.cpp
 * @brief Definitions for the client microphone packet format.
 */
// standard includes
#include <algorithm>

// local includes
#include "mic_protocol.h"

namespace mic {
  namespace {
    constexpr std::size_t rtp_size = 12;
    constexpr std::size_t nonce_size = 12;
    constexpr std::size_t nonce_offset = rtp_size;
    constexpr std::size_t tag_offset = nonce_offset + nonce_size;
    constexpr std::uint8_t rtp_version_byte = 0x80;
    constexpr std::uint8_t nonce_origin = 'C';
    constexpr std::uint8_t nonce_stream = 'M';

    static_assert(tag_offset + crypto::cipher::tag_size == header_size);

    void store_nonce(std::uint64_t counter, std::uint8_t *nonce) {
      for (int i = 0; i < 8; i++) {
        nonce[i] = (std::uint8_t) (counter >> (8 * i));
      }
      nonce[8] = 0;
      nonce[9] = 0;
      nonce[10] = nonce_origin;
      nonce[11] = nonce_stream;
    }
  }  // namespace

  opener_t::opener_t(const crypto::aes_t &key):
      _cipher {key, false},
      _iv(nonce_size) {
    _plaintext.reserve(max_opus_frame_bytes);
  }

  std::uint64_t opener_t::rejected() const {
    return _rejected;
  }

  std::optional<packet_t> opener_t::open(std::span<const std::uint8_t> datagram) {
    auto reject = [this]() -> std::optional<packet_t> {
      _rejected++;
      return std::nullopt;
    };

    if (datagram.size() <= header_size || datagram.size() > header_size + max_opus_frame_bytes) {
      return reject();
    }

    const auto *data = datagram.data();
    if (data[0] != rtp_version_byte || data[1] != rtp_payload_type) {
      return reject();
    }

    const auto *nonce = data + nonce_offset;
    if (nonce[8] != 0 || nonce[9] != 0 || nonce[10] != nonce_origin || nonce[11] != nonce_stream) {
      return reject();
    }

    std::uint64_t counter = 0;
    for (int i = 0; i < 8; i++) {
      counter |= (std::uint64_t) nonce[i] << (8 * i);
    }

    if (_highest && counter <= *_highest) {
      return reject();
    }

    std::copy_n(nonce, nonce_size, _iv.begin());
    std::string_view ciphertext {(const char *) data + header_size, datagram.size() - header_size};
    if (_cipher.decrypt(ciphertext, datagram.first(rtp_size), data + tag_offset, _plaintext, &_iv) != 0 || _plaintext.empty()) {
      return reject();
    }

    _highest = counter;

    return packet_t {
      (std::uint16_t) ((data[2] << 8) | data[3]),
      ((std::uint32_t) data[4] << 24) | ((std::uint32_t) data[5] << 16) | ((std::uint32_t) data[6] << 8) | data[7],
      counter,
      std::span<const std::uint8_t> {_plaintext},
    };
  }

  int seal(const crypto::aes_t &key, std::uint16_t sequence, std::uint32_t timestamp, std::uint64_t counter, std::span<const std::uint8_t> opus, std::span<std::uint8_t> out) {
    if (opus.empty() || opus.size() > max_opus_frame_bytes || out.size() < header_size + opus.size()) {
      return -1;
    }

    auto *data = out.data();
    std::fill_n(data, rtp_size, std::uint8_t {0});
    data[0] = rtp_version_byte;
    data[1] = rtp_payload_type;
    data[2] = (std::uint8_t) (sequence >> 8);
    data[3] = (std::uint8_t) sequence;
    data[4] = (std::uint8_t) (timestamp >> 24);
    data[5] = (std::uint8_t) (timestamp >> 16);
    data[6] = (std::uint8_t) (timestamp >> 8);
    data[7] = (std::uint8_t) timestamp;

    crypto::aes_t iv(nonce_size);
    store_nonce(counter, iv.data());
    std::copy(iv.begin(), iv.end(), data + nonce_offset);

    crypto::cipher::gcm_t cipher {key, false};
    const std::string_view plaintext {(const char *) opus.data(), opus.size()};
    if (cipher.encrypt(plaintext, std::span<const std::uint8_t> {data, rtp_size}, data + tag_offset, data + header_size, &iv) < 0) {
      return -1;
    }

    return (int) (header_size + opus.size());
  }
}  // namespace mic
