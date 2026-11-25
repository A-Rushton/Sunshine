/**
 * @file src/mic_stream.cpp
 * @brief Definitions for client microphone negotiation, ownership and the receive socket.
 */
// standard includes
#include <exception>
#include <utility>

// local includes
#include "config.h"
#include "logging.h"
#include "mic_stream.h"

using namespace std::literals;

namespace mic {
  namespace {
    using boost::asio::ip::udp;

    struct registry_t {
      std::mutex mutex;
      std::optional<std::uint32_t> owner;
      socket_t *socket = nullptr;
    };

    registry_t &registry() {
      static registry_t instance;
      return instance;
    }

#ifdef SUNSHINE_TESTS
    struct seams_t {
      std::mutex mutex;
      std::function<platf::virtual_mic_status_e()> status;
      std::function<std::unique_ptr<platf::virtual_mic_t>()> sink;
    };

    seams_t &seams() {
      static seams_t instance;
      return instance;
    }
#endif

    platf::virtual_mic_status_e current_status() {
#ifdef SUNSHINE_TESTS
      std::function<platf::virtual_mic_status_e()> provider;
      {
        std::lock_guard lg {seams().mutex};
        provider = seams().status;
      }
      if (provider) {
        return provider();
      }
#endif
      return platf::virtual_mic_status();
    }

    std::unique_ptr<platf::virtual_mic_t> open_sink() {
#ifdef SUNSHINE_TESTS
      std::function<std::unique_ptr<platf::virtual_mic_t>()> factory;
      {
        std::lock_guard lg {seams().mutex};
        factory = seams().sink;
      }
      if (factory) {
        return factory();
      }
#endif
      return platf::virtual_mic();
    }
  }  // namespace

  bool available() {
    if (!config::audio.mic_passthrough || current_status() != platf::virtual_mic_status_e::ready) {
      return false;
    }

    auto &reg = registry();
    std::lock_guard lg {reg.mutex};
    return !reg.owner && (!reg.socket || reg.socket->bound());
  }

  bool enabled() {
    return config::audio.mic_passthrough && current_status() != platf::virtual_mic_status_e::unsupported;
  }

  bool try_claim(std::uint32_t launch_session_id) {
    auto &reg = registry();
    std::lock_guard lg {reg.mutex};
    if (reg.owner) {
      return false;
    }
    reg.owner = launch_session_id;
    return true;
  }

  void release(std::uint32_t launch_session_id) {
    auto &reg = registry();
    std::lock_guard lg {reg.mutex};
    if (reg.owner == launch_session_id) {
      reg.owner.reset();
    }
  }

  bool owned() {
    auto &reg = registry();
    std::lock_guard lg {reg.mutex};
    return reg.owner.has_value();
  }

  bool should_claim(std::uint32_t ml_feature_flags, bool mic_setup) {
    return (ml_feature_flags & client_feature_flag) && mic_setup;
  }

  socket_t::socket_t(boost::asio::io_context &io, std::uint16_t port, const boost::asio::ip::address &bind_addr):
      _socket {io} {
    boost::system::error_code ec;
    _socket.open(bind_addr.is_v4() ? udp::v4() : udp::v6(), ec);
    if (!ec) {
      _socket.bind(udp::endpoint {bind_addr, port}, ec);
    }
    if (!ec) {
      _port = _socket.local_endpoint(ec).port();
    }

    if (ec) {
      BOOST_LOG(error) << "Couldn't bind microphone socket to port ["sv << port << "]: "sv << ec.message();
      boost::system::error_code ignored;
      _socket.close(ignored);
      _port = 0;
    } else {
      receive();
    }

    auto &reg = registry();
    std::lock_guard lg {reg.mutex};
    reg.socket = this;
  }

  socket_t::~socket_t() {
    {
      auto &reg = registry();
      std::lock_guard lg {reg.mutex};
      if (reg.socket == this) {
        reg.socket = nullptr;
      }
    }

    boost::system::error_code ignored;
    _socket.close(ignored);

    std::unique_ptr<session_t> session;
    {
      std::lock_guard lg {_mutex};
      session = std::move(_session);
    }
    end_session(std::move(session));
  }

  bool socket_t::attach(std::uint32_t launch_session_id, const crypto::aes_t &key) {
    if (!bound()) {
      return false;
    }

    std::lock_guard lg {_mutex};
    if (_session) {
      BOOST_LOG(warning) << "Microphone already attached to session "sv << _session->id;
      return false;
    }

    std::unique_ptr<platf::virtual_mic_t> sink;
    try {
      sink = open_sink();
    } catch (const std::exception &e) {
      BOOST_LOG(error) << "Couldn't open the virtual microphone: "sv << e.what();
    }
    if (!sink) {
      BOOST_LOG(warning) << "Virtual microphone unavailable, microphone passthrough disabled for this session"sv;
      return false;
    }
    sink->reset();

    auto session = std::make_unique<session_t>();
    session->id = launch_session_id;
    session->receiver = std::make_unique<receiver_t>(key, *sink);
    session->sink = std::move(sink);
    session->lock_opener.emplace(key);
    _session = std::move(session);

    BOOST_LOG(info) << "Microphone attached to session "sv << launch_session_id;
    return true;
  }

  void socket_t::detach(std::uint32_t launch_session_id) {
    std::unique_ptr<session_t> session;
    {
      std::lock_guard lg {_mutex};
      if (!_session || _session->id != launch_session_id) {
        return;
      }
      session = std::move(_session);
    }
    end_session(std::move(session));
  }

  std::uint16_t socket_t::local_port() const {
    return _port;
  }

  bool socket_t::bound() const {
    return _port != 0;
  }

  socket_stats_t socket_t::stats() const {
    std::lock_guard lg {_mutex};
    return _stats;
  }

  void socket_t::receive() {
    _socket.async_receive_from(boost::asio::buffer(_buffer), _sender, [this](const boost::system::error_code &ec, std::size_t bytes) {
      on_receive(ec, bytes);
    });
  }

  void socket_t::on_receive(const boost::system::error_code &ec, std::size_t bytes) {
    if (ec == boost::asio::error::operation_aborted || !_socket.is_open()) {
      return;
    }

    if (!ec && bytes) {
      route(std::span<const std::uint8_t> {_buffer.data(), bytes});
    }

    receive();
  }

  void socket_t::route(std::span<const std::uint8_t> datagram) {
    std::lock_guard lg {_mutex};
    if (!_session) {
      _stats.unattached++;
      return;
    }

    auto &session = *_session;
    if (session.source) {
      if (_sender != *session.source) {
        if (!session.foreign++) {
          BOOST_LOG(warning) << "Dropping microphone datagrams from "sv << _sender.address().to_string() << ':' << _sender.port()
                             << ", stream is locked to "sv << session.source->address().to_string() << ':' << session.source->port();
        }
        _stats.foreign++;
        return;
      }
      session.receiver->on_datagram(datagram);
      return;
    }

    const bool accepted = session.lock_opener->open(datagram).has_value();
    session.receiver->on_datagram(datagram);
    if (accepted) {
      session.source = _sender;
      session.lock_opener.reset();
      BOOST_LOG(info) << "Receiving microphone stream from "sv << _sender.address().to_string() << ':' << _sender.port();
    }
  }

  void socket_t::end_session(std::unique_ptr<session_t> session) {
    if (!session) {
      return;
    }

    const auto stats = session->receiver->stats();
    BOOST_LOG(info) << "Microphone detached from session "sv << session->id
                    << ": packets "sv << stats.packets
                    << ", rejected "sv << stats.rejected
                    << ", foreign "sv << session->foreign
                    << ", late "sv << stats.late
                    << ", lost "sv << stats.lost
                    << ", fec recovered "sv << stats.fec_recovered
                    << ", concealed "sv << stats.concealed
                    << ", resyncs "sv << stats.resyncs;

    session->receiver.reset();
    session->sink->reset();
  }

  void on_announce(std::uint32_t ml_feature_flags, bool mic_setup, std::uint32_t launch_session_id, const crypto::aes_t &key, const std::function<bool()> &still_running) {
    if (!should_claim(ml_feature_flags, mic_setup)) {
      return;
    }

    auto &reg = registry();
    std::lock_guard lg {reg.mutex};
    if (!still_running()) {
      BOOST_LOG(debug) << "Session "sv << launch_session_id << " stopped before it could claim the microphone"sv;
      return;
    }
    if (reg.owner) {
      BOOST_LOG(info) << "mic already owned by another session"sv;
      return;
    }
    if (!reg.socket || !reg.socket->attach(launch_session_id, key)) {
      BOOST_LOG(warning) << "Microphone could not be attached to session "sv << launch_session_id;
      return;
    }
    reg.owner = launch_session_id;
  }

  void on_session_stop(socket_t &socket, std::uint32_t launch_session_id) {
    socket.detach(launch_session_id);
    release(launch_session_id);
  }

#ifdef SUNSHINE_TESTS
  void set_status_provider_for_tests(std::function<platf::virtual_mic_status_e()> provider) {
    std::lock_guard lg {seams().mutex};
    seams().status = std::move(provider);
  }

  void set_sink_factory_for_tests(std::function<std::unique_ptr<platf::virtual_mic_t>()> factory) {
    std::lock_guard lg {seams().mutex};
    seams().sink = std::move(factory);
  }
#endif
}  // namespace mic
