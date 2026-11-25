/**
 * @file tests/unit/test_mic_stream.cpp
 * @brief Test src/mic_stream.*.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <memory>
#include <mutex>
#include <numbers>
#include <thread>
#include <vector>

// lib includes
#include <boost/asio.hpp>
#include <opus/opus.h>

// local includes
#include <src/config.h>
#include <src/mic_stream.h>

using namespace std::literals;

namespace {
  using bytes_t = std::vector<std::uint8_t>;
  using boost::asio::ip::udp;

  crypto::aes_t test_key() {
    crypto::aes_t key(16);
    for (std::size_t i = 0; i < key.size(); i++) {
      key[i] = (std::uint8_t) (0x30 + i);
    }
    return key;
  }

  struct sink_state_t {
    std::atomic<std::size_t> created = 0;
    std::atomic<std::size_t> destroyed = 0;
    std::atomic<std::size_t> samples = 0;
  };

  struct counting_sink_t: platf::virtual_mic_t {
    explicit counting_sink_t(std::shared_ptr<sink_state_t> state):
        _state {std::move(state)} {
      _state->created++;
    }

    ~counting_sink_t() override {
      _state->destroyed++;
    }

    void submit(std::span<const float> pcm) override {
      _state->samples += pcm.size();
    }

    void reset() override {
    }

  private:
    std::shared_ptr<sink_state_t> _state;
  };

  class packet_source_t {
  public:
    packet_source_t() {
      int error = 0;
      _encoder.reset(opus_encoder_create(48000, 1, OPUS_APPLICATION_VOIP, &error));
      EXPECT_EQ(error, OPUS_OK);
    }

    bytes_t packet(std::uint32_t n) {
      std::vector<float> pcm(mic::samples_per_frame);
      for (std::size_t i = 0; i < pcm.size(); i++) {
        pcm[i] = 0.3f * std::sin(2.0f * std::numbers::pi_v<float> * 440.0f * (float) (n * mic::samples_per_frame + i) / 48000.0f);
      }
      bytes_t opus(mic::max_opus_frame_bytes);
      const auto size = opus_encode_float(_encoder.get(), pcm.data(), (int) pcm.size(), opus.data(), (opus_int32) opus.size());
      EXPECT_GT(size, 0);
      opus.resize(size);

      bytes_t out(mic::header_size + opus.size());
      EXPECT_EQ(mic::seal(test_key(), (std::uint16_t) n, n * mic::samples_per_frame, n, opus, out), (int) out.size());
      return out;
    }

  private:
    std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> _encoder {nullptr, opus_encoder_destroy};
  };

  template<class F>
  bool wait_for(F &&predicate) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline) {
      if (predicate()) {
        return true;
      }
      std::this_thread::sleep_for(1ms);
    }
    return predicate();
  }

  class MicStream: public ::testing::Test {
  protected:
    void SetUp() override {
      _setting = config::audio.mic_passthrough;
      config::audio.mic_passthrough = true;
      mic::set_status_provider_for_tests([] {
        return platf::virtual_mic_status_e::ready;
      });
      mic::set_sink_factory_for_tests([state = sinks] {
        return std::make_unique<counting_sink_t>(state);
      });
    }

    void TearDown() override {
      for (std::uint32_t id = 0; id < 16; id++) {
        mic::release(id);
      }
      mic::set_status_provider_for_tests({});
      mic::set_sink_factory_for_tests({});
      config::audio.mic_passthrough = _setting;
    }

    std::shared_ptr<sink_state_t> sinks = std::make_shared<sink_state_t>();

  private:
    bool _setting = true;
  };

  class running_socket_t {
  public:
    running_socket_t():
        _work {boost::asio::make_work_guard(_io)},
        socket {std::make_unique<mic::socket_t>(_io, 0, boost::asio::ip::address_v4::loopback())},
        _thread {[this] {
          _io.run();
        }} {
    }

    ~running_socket_t() {
      _io.stop();
      _thread.join();
      socket.reset();
    }

    udp::endpoint endpoint() const {
      return {boost::asio::ip::address_v4::loopback(), socket->local_port()};
    }

  private:
    boost::asio::io_context _io;
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type> _work;

  public:
    std::unique_ptr<mic::socket_t> socket;

  private:
    std::thread _thread;
  };

  class client_t {
  public:
    explicit client_t(const udp::endpoint &target):
        _socket {_io, udp::endpoint {boost::asio::ip::address_v4::loopback(), 0}},
        _target {target} {
    }

    void send(const bytes_t &datagram) {
      _socket.send_to(boost::asio::buffer(datagram), _target);
    }

  private:
    boost::asio::io_context _io;
    udp::socket _socket;
    udp::endpoint _target;
  };
}  // namespace

TEST_F(MicStream, ClaimIsExclusive) {
  EXPECT_FALSE(mic::owned());
  EXPECT_TRUE(mic::try_claim(1));
  EXPECT_TRUE(mic::owned());
  EXPECT_FALSE(mic::try_claim(2));
  mic::release(2);
  EXPECT_TRUE(mic::owned());
  EXPECT_FALSE(mic::try_claim(2));
  mic::release(1);
  EXPECT_FALSE(mic::owned());
  EXPECT_TRUE(mic::try_claim(2));
}

TEST_F(MicStream, AvailableRequiresSettingStatusAndNoOwner) {
  using enum platf::virtual_mic_status_e;
  for (const bool setting : {false, true}) {
    for (const auto status : {unsupported, not_installed, installed_not_loaded, ready}) {
      for (const bool owned : {false, true}) {
        SCOPED_TRACE(testing::Message() << "setting " << setting << " status " << (int) status << " owned " << owned);
        config::audio.mic_passthrough = setting;
        mic::set_status_provider_for_tests([status] {
          return status;
        });
        if (owned) {
          ASSERT_TRUE(mic::try_claim(1));
        }
        EXPECT_EQ(mic::available(), setting && status == ready && !owned);
        mic::release(1);
      }
    }
  }
}

TEST_F(MicStream, UnavailableWhileSocketFailedToBind) {
  boost::asio::io_context io;
  udp::socket occupant {io, udp::endpoint {boost::asio::ip::address_v4::loopback(), 0}};
  {
    mic::socket_t socket {io, occupant.local_endpoint().port(), boost::asio::ip::address_v4::loopback()};
    EXPECT_FALSE(socket.bound());
    EXPECT_EQ(socket.local_port(), 0);
    EXPECT_FALSE(mic::available());
    EXPECT_FALSE(socket.attach(1, test_key()));
  }
  EXPECT_TRUE(mic::available());
  {
    running_socket_t running;
    EXPECT_TRUE(running.socket->bound());
    EXPECT_NE(running.socket->local_port(), 0);
    EXPECT_TRUE(mic::available());
  }
}

TEST_F(MicStream, DeliversToAttachedSession) {
  running_socket_t running;
  ASSERT_TRUE(running.socket->attach(1, test_key()));
  EXPECT_EQ(sinks->created, 1);

  packet_source_t source;
  client_t client {running.endpoint()};
  for (std::uint32_t n = 0; n < 20; n++) {
    client.send(source.packet(n));
  }

  EXPECT_TRUE(wait_for([&] {
    return sinks->samples == 20 * mic::samples_per_frame;
  })) << sinks->samples;
}

TEST_F(MicStream, ForeignSourceIgnoredAfterLock) {
  running_socket_t running;
  ASSERT_TRUE(running.socket->attach(1, test_key()));

  packet_source_t source;
  client_t a {running.endpoint()};
  client_t b {running.endpoint()};

  for (std::uint32_t n = 0; n < 5; n++) {
    a.send(source.packet(n));
  }
  ASSERT_TRUE(wait_for([&] {
    return sinks->samples == 5 * mic::samples_per_frame;
  })) << sinks->samples;

  for (std::uint32_t n = 5; n < 25; n++) {
    b.send(source.packet(n));
  }
  ASSERT_TRUE(wait_for([&] {
    return running.socket->stats().foreign == 20;
  })) << running.socket->stats().foreign;
  EXPECT_EQ(sinks->samples, 5 * mic::samples_per_frame);

  packet_source_t continued;
  for (std::uint32_t n = 0; n < 5; n++) {
    continued.packet(n);
  }
  for (std::uint32_t n = 5; n < 10; n++) {
    a.send(continued.packet(n));
  }
  EXPECT_TRUE(wait_for([&] {
    return sinks->samples == 10 * mic::samples_per_frame;
  })) << sinks->samples;
}

TEST_F(MicStream, DetachedSocketDropsEverything) {
  running_socket_t running;
  packet_source_t source;
  client_t client {running.endpoint()};
  for (std::uint32_t n = 0; n < 10; n++) {
    client.send(source.packet(n));
  }

  EXPECT_TRUE(wait_for([&] {
    return running.socket->stats().unattached == 10;
  })) << running.socket->stats().unattached;
  EXPECT_EQ(sinks->created, 0);
  EXPECT_EQ(sinks->samples, 0);
}

TEST_F(MicStream, OwnershipReleasedOnSessionStop) {
  running_socket_t running;
  mic::on_announce(mic::client_feature_flag, true, 7, test_key());
  ASSERT_TRUE(mic::owned());
  ASSERT_EQ(sinks->created, 1);
  EXPECT_FALSE(mic::available());

  mic::on_session_stop(*running.socket, 8);
  EXPECT_TRUE(mic::owned());
  EXPECT_EQ(sinks->destroyed, 0);

  mic::on_session_stop(*running.socket, 7);
  EXPECT_FALSE(mic::owned());
  EXPECT_EQ(sinks->destroyed, 1);
  EXPECT_TRUE(mic::available());

  packet_source_t source;
  client_t client {running.endpoint()};
  client.send(source.packet(0));
  EXPECT_TRUE(wait_for([&] {
    return running.socket->stats().unattached == 1;
  }));
  EXPECT_EQ(sinks->samples, 0);
}

TEST_F(MicStream, AnnounceWithoutBoundSocketDoesNotKeepClaim) {
  mic::on_announce(mic::client_feature_flag, true, 3, test_key());
  EXPECT_FALSE(mic::owned());
  EXPECT_EQ(sinks->created, 0);
}

TEST_F(MicStream, AnnounceSurvivesMissingVirtualMic) {
  running_socket_t running;
  mic::set_sink_factory_for_tests([] {
    return std::unique_ptr<platf::virtual_mic_t> {};
  });
  mic::on_announce(mic::client_feature_flag, true, 4, test_key());
  EXPECT_FALSE(mic::owned());
  EXPECT_TRUE(mic::available());
}
