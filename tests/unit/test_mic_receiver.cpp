/**
 * @file tests/unit/test_mic_receiver.cpp
 * @brief Test src/mic_receiver.*.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <cmath>
#include <memory>
#include <numbers>
#include <random>
#include <vector>

// lib includes
#include <opus/opus.h>

// local includes
#include <src/mic_receiver.h>

namespace {
  using bytes_t = std::vector<std::uint8_t>;

  struct sink_t: platf::virtual_mic_t {
    std::size_t samples = 0;
    std::size_t resets = 0;
    std::vector<std::size_t> samples_at_reset;
    std::vector<float> pcm;

    void submit(std::span<const float> frame) override {
      samples += frame.size();
      pcm.insert(pcm.end(), frame.begin(), frame.end());
    }

    void reset() override {
      resets++;
      samples_at_reset.push_back(samples);
    }
  };

  crypto::aes_t test_key() {
    crypto::aes_t key(16);
    for (std::size_t i = 0; i < key.size(); i++) {
      key[i] = (std::uint8_t) (0xa0 + i);
    }
    return key;
  }

  class stream_t {
  public:
    stream_t(std::uint16_t first_sequence = 0):
        _key {test_key()},
        _first_sequence {first_sequence} {
      int error = 0;
      _encoder.reset(opus_encoder_create(48000, 1, OPUS_APPLICATION_VOIP, &error));
      EXPECT_EQ(error, OPUS_OK);
      opus_encoder_ctl(_encoder.get(), OPUS_SET_BITRATE(64000));
      opus_encoder_ctl(_encoder.get(), OPUS_SET_INBAND_FEC(1));
      opus_encoder_ctl(_encoder.get(), OPUS_SET_DTX(0));
      opus_encoder_ctl(_encoder.get(), OPUS_SET_PACKET_LOSS_PERC(10));
    }

    const crypto::aes_t &key() const {
      return _key;
    }

    // Packet n of the stream; frames must be requested in increasing order.
    bytes_t packet(std::uint32_t n) {
      while (_encoded.size() <= n) {
        _encoded.push_back(encode_next());
      }
      return seal(n, n, _encoded[n]);
    }

    bytes_t seal(std::uint32_t sequence_index, std::uint64_t counter, const bytes_t &opus) const {
      bytes_t out(mic::header_size + opus.size());
      EXPECT_EQ(mic::seal(_key, (std::uint16_t) (_first_sequence + sequence_index), sequence_index * mic::samples_per_frame, counter, opus, out), (int) out.size());
      return out;
    }

    bytes_t opus_frame(std::uint32_t n) {
      packet(n);
      return _encoded[n];
    }

  private:
    bytes_t encode_next() {
      std::vector<float> pcm(mic::samples_per_frame);
      for (auto &sample : pcm) {
        sample = 0.5f * std::sin(2.0f * std::numbers::pi_v<float> * 440.0f * (float) _sample_index++ / 48000.0f);
      }
      bytes_t out(mic::max_opus_frame_bytes);
      const auto size = opus_encode_float(_encoder.get(), pcm.data(), (int) pcm.size(), out.data(), (opus_int32) out.size());
      EXPECT_GT(size, 0);
      out.resize(size);
      return out;
    }

    crypto::aes_t _key;
    std::uint16_t _first_sequence;
    std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> _encoder {nullptr, opus_encoder_destroy};
    std::vector<bytes_t> _encoded;
    std::uint64_t _sample_index = 0;
  };

  constexpr std::size_t frame = mic::samples_per_frame;

  class reference_decoder_t {
  public:
    reference_decoder_t() {
      int error = 0;
      _decoder.reset(opus_decoder_create(48000, 1, &error));
      EXPECT_EQ(error, OPUS_OK);
    }

    void decode(const bytes_t &opus) {
      run(opus.data(), (opus_int32) opus.size(), 0);
    }

    void fec(const bytes_t &opus) {
      run(opus.data(), (opus_int32) opus.size(), 1);
    }

    void conceal() {
      run(nullptr, 0, 0);
    }

    std::vector<float> pcm;

  private:
    void run(const std::uint8_t *data, opus_int32 size, int fec) {
      std::vector<float> out(frame);
      EXPECT_EQ(opus_decode_float(_decoder.get(), data, size, out.data(), (int) frame, fec), (int) frame);
      pcm.insert(pcm.end(), out.begin(), out.end());
    }

    std::unique_ptr<OpusDecoder, decltype(&opus_decoder_destroy)> _decoder {nullptr, opus_decoder_destroy};
  };
}  // namespace

TEST(MicReceiver, InOrderStreamSubmitsAllFrames) {
  stream_t stream;
  sink_t sink;
  mic::receiver_t receiver {stream.key(), sink};

  for (std::uint32_t i = 0; i < 50; i++) {
    receiver.on_datagram(stream.packet(i));
  }

  const auto stats = receiver.stats();
  EXPECT_EQ(sink.samples, 50 * frame);
  EXPECT_EQ(stats.packets, 50);
  EXPECT_EQ(stats.rejected, 0);
  EXPECT_EQ(stats.late, 0);
  EXPECT_EQ(stats.lost, 0);
  EXPECT_EQ(stats.fec_recovered, 0);
  EXPECT_EQ(stats.concealed, 0);
  EXPECT_EQ(stats.resyncs, 0);
  EXPECT_EQ(sink.resets, 0);
}

TEST(MicReceiver, SingleLossRecoveredWithFec) {
  stream_t stream;
  sink_t sink;
  mic::receiver_t receiver {stream.key(), sink};

  for (std::uint32_t i = 0; i < 50; i++) {
    if (i != 10) {
      receiver.on_datagram(stream.packet(i));
    } else {
      stream.packet(i);
    }
  }

  const auto stats = receiver.stats();
  EXPECT_EQ(sink.samples, 50 * frame);
  EXPECT_EQ(stats.fec_recovered, 1);
  EXPECT_EQ(stats.concealed, 0);
  EXPECT_EQ(stats.lost, 1);

  reference_decoder_t reference;
  for (std::uint32_t i = 0; i < 50; i++) {
    if (i == 11) {
      reference.fec(stream.opus_frame(i));
    }
    if (i != 10) {
      reference.decode(stream.opus_frame(i));
    }
  }
  EXPECT_EQ(sink.pcm, reference.pcm);
  const auto recovered = std::vector<float>(sink.pcm.begin() + 10 * frame, sink.pcm.begin() + 11 * frame);
  float energy = 0;
  for (auto sample : recovered) {
    energy += sample * sample;
  }
  EXPECT_GT(energy / frame, 0.01f);
  EXPECT_EQ(stats.packets, 49);
}

TEST(MicReceiver, ShortBurstConcealed) {
  stream_t stream;
  sink_t sink;
  mic::receiver_t receiver {stream.key(), sink};

  for (std::uint32_t i = 0; i < 50; i++) {
    if (i < 10 || i > 12) {
      receiver.on_datagram(stream.packet(i));
    } else {
      stream.packet(i);
    }
  }

  const auto stats = receiver.stats();
  EXPECT_EQ(sink.samples, 50 * frame);
  EXPECT_EQ(stats.concealed, 2);
  EXPECT_EQ(stats.fec_recovered, 1);
  EXPECT_EQ(stats.lost, 3);
  EXPECT_EQ(stats.resyncs, 0);

  reference_decoder_t reference;
  for (std::uint32_t i = 0; i < 50; i++) {
    if (i == 13) {
      reference.conceal();
      reference.conceal();
      reference.fec(stream.opus_frame(i));
    }
    if (i < 10 || i > 12) {
      reference.decode(stream.opus_frame(i));
    }
  }
  EXPECT_EQ(sink.pcm, reference.pcm);
}

TEST(MicReceiver, LongGapResyncsWithoutStaleAudio) {
  stream_t stream;
  sink_t sink;
  mic::receiver_t receiver {stream.key(), sink};

  for (std::uint32_t i = 0; i < 20; i++) {
    receiver.on_datagram(stream.packet(i));
  }
  for (std::uint32_t i = 20; i < 50; i++) {
    stream.packet(i);
  }
  for (std::uint32_t i = 50; i < 70; i++) {
    receiver.on_datagram(stream.packet(i));
  }

  const auto stats = receiver.stats();
  EXPECT_EQ(sink.samples, 40 * frame);
  EXPECT_EQ(stats.resyncs, 1);
  EXPECT_EQ(stats.concealed, 0);
  EXPECT_EQ(stats.fec_recovered, 0);
  ASSERT_EQ(sink.resets, 1);
  EXPECT_EQ(sink.samples_at_reset[0], 20 * frame);

  reference_decoder_t before;
  for (std::uint32_t i = 0; i < 20; i++) {
    before.decode(stream.opus_frame(i));
  }
  reference_decoder_t after;
  for (std::uint32_t i = 50; i < 70; i++) {
    after.decode(stream.opus_frame(i));
  }
  auto expected = before.pcm;
  expected.insert(expected.end(), after.pcm.begin(), after.pcm.end());
  EXPECT_EQ(sink.pcm, expected);
}

TEST(MicReceiver, GapOfSixFramesResyncsButFiveDoesNot) {
  {
    stream_t stream;
    sink_t sink;
    mic::receiver_t receiver {stream.key(), sink};
    receiver.on_datagram(stream.packet(0));
    receiver.on_datagram(stream.packet(6));
    EXPECT_EQ(receiver.stats().resyncs, 0);
    EXPECT_EQ(sink.samples, 6 * frame + frame);
  }
  {
    stream_t stream;
    sink_t sink;
    mic::receiver_t receiver {stream.key(), sink};
    receiver.on_datagram(stream.packet(0));
    receiver.on_datagram(stream.packet(7));
    EXPECT_EQ(receiver.stats().resyncs, 1);
    EXPECT_EQ(sink.samples, 2 * frame);
  }
}

TEST(MicReceiver, LateAndDuplicatePacketsDropped) {
  stream_t stream;
  sink_t sink;
  mic::receiver_t receiver {stream.key(), sink};

  for (std::uint32_t i : {0, 1, 3, 2, 3}) {
    receiver.on_datagram(stream.packet(i));
  }

  const auto stats = receiver.stats();
  EXPECT_EQ(sink.samples, 4 * frame);
  EXPECT_EQ(stats.rejected, 2);
  EXPECT_EQ(stats.late, 0);
  EXPECT_EQ(stats.fec_recovered, 1);
}

TEST(MicReceiver, OlderSequenceWithNewerCounterIsLate) {
  stream_t stream;
  sink_t sink;
  mic::receiver_t receiver {stream.key(), sink};

  for (std::uint32_t i = 0; i < 5; i++) {
    receiver.on_datagram(stream.packet(i));
  }

  receiver.on_datagram(stream.seal(2, 5, stream.opus_frame(2)));
  EXPECT_EQ(receiver.stats().late, 1);
  EXPECT_EQ(sink.samples, 5 * frame);

  receiver.on_datagram(stream.seal(5, 6, stream.opus_frame(5)));
  EXPECT_EQ(sink.samples, 6 * frame);
  EXPECT_EQ(receiver.stats().late, 1);
  EXPECT_EQ(receiver.stats().resyncs, 0);
}

TEST(MicReceiver, SequenceWrapAround) {
  stream_t stream {65530};
  sink_t sink;
  mic::receiver_t receiver {stream.key(), sink};

  for (std::uint32_t i = 0; i < 20; i++) {
    receiver.on_datagram(stream.packet(i));
  }

  const auto stats = receiver.stats();
  EXPECT_EQ(sink.samples, 20 * frame);
  EXPECT_EQ(stats.packets, 20);
  EXPECT_EQ(stats.resyncs, 0);
  EXPECT_EQ(stats.late, 0);
  EXPECT_EQ(stats.lost, 0);
}

TEST(MicReceiver, GarbageDoesNotDisturbStream) {
  stream_t stream;
  sink_t sink;
  mic::receiver_t receiver {stream.key(), sink};
  std::mt19937 rng {1234};

  for (std::uint32_t i = 0; i < 20; i++) {
    receiver.on_datagram(stream.packet(i));
    if (i % 2 == 0) {
      bytes_t garbage(mic::header_size + 20);
      for (auto &byte : garbage) {
        byte = (std::uint8_t) rng();
      }
      receiver.on_datagram(garbage);
    }
  }

  const auto stats = receiver.stats();
  EXPECT_EQ(sink.samples, 20 * frame);
  EXPECT_EQ(stats.rejected, 10);
  EXPECT_EQ(stats.packets, 20);
  EXPECT_EQ(stats.lost, 0);
}
