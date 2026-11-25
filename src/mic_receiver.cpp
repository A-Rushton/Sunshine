/**
 * @file src/mic_receiver.cpp
 * @brief Definitions for the client microphone receiver.
 */
// standard includes
#include <cstddef>

// local includes
#include "logging.h"
#include "mic_receiver.h"

using namespace std::literals;

namespace mic {
  namespace {
    constexpr int sample_rate = 48000;
    constexpr int channels = 1;
    constexpr std::int16_t max_concealed_frames = 5;  // 50 ms
  }  // namespace

  void receiver_t::decoder_deleter_t::operator()(OpusDecoder *decoder) const {
    opus_decoder_destroy(decoder);
  }

  receiver_t::receiver_t(const crypto::aes_t &key, platf::virtual_mic_t &sink):
      _opener {key},
      _sink {sink} {
    int status = OPUS_OK;
    _decoder.reset(opus_decoder_create(sample_rate, channels, &status));
    if (!_decoder) {
      BOOST_LOG(error) << "Failed to create microphone Opus decoder: "sv << opus_strerror(status);
    }
  }

  receiver_stats_t receiver_t::stats() const {
    auto stats = _stats;
    stats.rejected = _opener.rejected();
    return stats;
  }

  bool receiver_t::decode(std::span<const std::uint8_t> opus, bool fec) {
    const auto *data = opus.empty() ? nullptr : opus.data();
    const auto samples = opus_decode_float(_decoder.get(), data, (opus_int32) opus.size(), _pcm.data(), (int) samples_per_frame, fec ? 1 : 0);
    return samples == (int) samples_per_frame;
  }

  void receiver_t::submit_frame() {
    _sink.submit(_pcm);
  }

  void receiver_t::conceal() {
    if (decode({}, false)) {
      _stats.concealed++;
      submit_frame();
    }
  }

  void receiver_t::resync() {
    _sink.reset();
    opus_decoder_ctl(_decoder.get(), OPUS_RESET_STATE);
    _stats.resyncs++;
  }

  void receiver_t::on_datagram(std::span<const std::uint8_t> datagram) {
    if (!_decoder) {
      return;
    }

    auto packet = _opener.open(datagram);
    if (!packet) {
      return;
    }

    if (_expected) {
      const auto gap = (std::int16_t) (packet->sequence - *_expected);
      if (gap < 0) {
        _stats.late++;
        return;
      }

      if (gap > max_concealed_frames) {
        _stats.lost += gap;
        resync();
      } else if (gap > 0) {
        _stats.lost += gap;
        for (std::int16_t i = 1; i < gap; i++) {
          conceal();
        }

        if (decode(packet->opus, true)) {
          _stats.fec_recovered++;
          submit_frame();
        } else {
          conceal();
        }
      }
    }

    _expected = (std::uint16_t) (packet->sequence + 1);

    if (decode(packet->opus, false)) {
      _stats.packets++;
      submit_frame();
    } else {
      _stats.lost++;
      conceal();
    }
  }
}  // namespace mic
