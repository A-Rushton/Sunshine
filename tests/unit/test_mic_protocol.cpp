/**
 * @file tests/unit/test_mic_protocol.cpp
 * @brief Test src/mic_protocol.*.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <memory>
#include <string_view>
#include <vector>

// lib includes
#include <openssl/evp.h>

// local includes
#include <src/mic_protocol.h>

namespace {
  using bytes_t = std::vector<std::uint8_t>;

  crypto::aes_t test_key() {
    crypto::aes_t key(16);
    for (std::size_t i = 0; i < key.size(); i++) {
      key[i] = (std::uint8_t) i;
    }
    return key;
  }

  bytes_t test_payload() {
    constexpr std::string_view text = "mic-test-frame";
    return {text.begin(), text.end()};
  }

  bytes_t seal_packet(const crypto::aes_t &key, std::uint16_t seq, std::uint32_t ts, std::uint64_t counter, const bytes_t &opus) {
    bytes_t out(mic::header_size + opus.size());
    EXPECT_EQ(mic::seal(key, seq, ts, counter, opus, out), (int) out.size());
    return out;
  }

  std::string to_hex(const bytes_t &data) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string hex;
    for (auto b : data) {
      hex += digits[b >> 4];
      hex += digits[b & 0xf];
    }
    return hex;
  }

  bytes_t reference_seal(const crypto::aes_t &key, const bytes_t &rtp, const bytes_t &nonce, const bytes_t &plaintext) {
    bytes_t out = rtp;
    out.insert(out.end(), nonce.begin(), nonce.end());
    out.resize(mic::header_size + plaintext.size());

    std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx {EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free};
    int len = 0;
    EXPECT_EQ(EVP_EncryptInit_ex(ctx.get(), EVP_aes_128_gcm(), nullptr, nullptr, nullptr), 1);
    EXPECT_EQ(EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, 12, nullptr), 1);
    EXPECT_EQ(EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr, key.data(), nonce.data()), 1);
    EXPECT_EQ(EVP_EncryptUpdate(ctx.get(), nullptr, &len, rtp.data(), (int) rtp.size()), 1);
    EXPECT_EQ(EVP_EncryptUpdate(ctx.get(), out.data() + mic::header_size, &len, plaintext.data(), (int) plaintext.size()), 1);
    EXPECT_EQ(EVP_EncryptFinal_ex(ctx.get(), out.data() + mic::header_size + len, &len), 1);
    EXPECT_EQ(EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, 16, out.data() + 24), 1);
    return out;
  }
}  // namespace

TEST(MicProtocol, SealOpenRoundTrip) {
  const auto key = test_key();
  const auto opus = test_payload();
  bytes_t packet(mic::header_size + opus.size());

  ASSERT_EQ(mic::seal(key, 1, 480, 0, opus, packet), 54);

  mic::opener_t opener {key};
  auto opened = opener.open(packet);
  ASSERT_TRUE(opened.has_value());
  EXPECT_EQ(opened->sequence, 1);
  EXPECT_EQ(opened->timestamp, 480u);
  EXPECT_EQ(opened->counter, 0u);
  EXPECT_TRUE(std::equal(opened->opus.begin(), opened->opus.end(), opus.begin(), opus.end()));
  EXPECT_EQ(opener.rejected(), 0u);
}

TEST(MicProtocol, SealRejectsInvalidArguments) {
  const auto key = test_key();
  bytes_t out(mic::header_size + mic::max_opus_frame_bytes + 1);
  bytes_t empty;
  bytes_t oversized(mic::max_opus_frame_bytes + 1);
  bytes_t maximal(mic::max_opus_frame_bytes);
  const auto opus = test_payload();

  EXPECT_EQ(mic::seal(key, 0, 0, 0, empty, out), -1);
  EXPECT_EQ(mic::seal(key, 0, 0, 0, oversized, out), -1);
  EXPECT_EQ(mic::seal(key, 0, 0, 0, maximal, out), (int) (mic::header_size + maximal.size()));
  EXPECT_EQ(mic::seal(key, 0, 0, 0, opus, std::span<std::uint8_t> {out.data(), mic::header_size + opus.size() - 1}), -1);
}

TEST(MicProtocol, KnownAnswerVector) {
  const auto key = test_key();
  const auto opus = test_payload();
  const auto packet = seal_packet(key, 1, 480, 0, opus);

  constexpr std::string_view expected = "80610001000001e00000000000000000000000000000434da0ea76d5f446ba937922556c1f865f653d05412420917410618857488f45";
  EXPECT_EQ(to_hex(packet), expected);

  const bytes_t rtp {0x80, 97, 0x00, 0x01, 0x00, 0x00, 0x01, 0xe0, 0, 0, 0, 0};
  const bytes_t nonce {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 'C', 'M'};
  EXPECT_EQ(packet, reference_seal(key, rtp, nonce, opus));
}

TEST(MicProtocol, NonceLayout) {
  const auto packet = seal_packet(test_key(), 7, 960, 0x0102030405060708ull, test_payload());
  const bytes_t expected {0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, 0x00, 0x00, 0x43, 0x4D};
  EXPECT_TRUE(std::equal(expected.begin(), expected.end(), packet.begin() + 12));
}

TEST(MicProtocol, RejectsMalformedPackets) {
  const auto key = test_key();
  const auto opus = test_payload();
  const auto valid = seal_packet(key, 1, 480, 0, opus);

  mic::opener_t opener {key};
  std::uint64_t expected_rejections = 0;
  auto expect_rejected = [&](const bytes_t &datagram, const char *what) {
    SCOPED_TRACE(what);
    EXPECT_FALSE(opener.open(datagram).has_value());
    EXPECT_EQ(opener.rejected(), ++expected_rejections);
  };
  auto mutated = [&](std::size_t index, std::uint8_t xor_mask) {
    auto copy = valid;
    copy[index] ^= xor_mask;
    return copy;
  };

  expect_rejected(bytes_t(mic::header_size, 0x80), "length 40");
  expect_rejected(bytes_t {}, "empty");
  expect_rejected(bytes_t(mic::header_size + mic::max_opus_frame_bytes + 1, 0x80), "oversized");
  expect_rejected(mutated(0, 0x01), "version byte");
  expect_rejected(mutated(1, 0x01), "payload type");
  expect_rejected(mutated(mic::header_size, 0x01), "ciphertext bit");
  expect_rejected(mutated(24, 0x01), "tag bit");
  expect_rejected(mutated(2, 0x01), "RTP header bit");
  expect_rejected(mutated(22, 'H' ^ 'C'), "nonce byte 10");
  expect_rejected(mutated(20, 0x01), "nonce byte 8");

  auto wrong_key = key;
  wrong_key[0] ^= 0xff;
  mic::opener_t other {wrong_key};
  EXPECT_FALSE(other.open(valid).has_value());
  EXPECT_EQ(other.rejected(), 1u);

  auto opened = opener.open(valid);
  ASSERT_TRUE(opened.has_value());
  EXPECT_EQ(opened->counter, 0u);
  EXPECT_EQ(opener.rejected(), expected_rejections);
}

TEST(MicProtocol, RejectsReplayAndOldCounters) {
  const auto key = test_key();
  const auto opus = test_payload();
  mic::opener_t opener {key};

  EXPECT_TRUE(opener.open(seal_packet(key, 1, 480, 5, opus)).has_value());
  EXPECT_FALSE(opener.open(seal_packet(key, 1, 480, 5, opus)).has_value());
  EXPECT_FALSE(opener.open(seal_packet(key, 2, 960, 3, opus)).has_value());
  EXPECT_EQ(opener.rejected(), 2u);
  EXPECT_TRUE(opener.open(seal_packet(key, 3, 1440, 6, opus)).has_value());
  EXPECT_EQ(opener.rejected(), 2u);
}
