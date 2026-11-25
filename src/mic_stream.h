/**
 * @file src/mic_stream.h
 * @brief Declarations for client microphone negotiation, ownership and the receive socket.
 */
#pragma once

// standard includes
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>

// lib includes
#include <boost/asio.hpp>

// local includes
#include "crypto.h"
#include "mic_receiver.h"
#include "platform/common.h"

namespace mic {
  /**
   * @brief Datagrams the socket dropped before they reached a receiver.
   */
  struct socket_stats_t {
    std::uint64_t unattached;  ///< Datagrams received while no session was attached.
    std::uint64_t foreign;  ///< Datagrams from an endpoint other than the one the attached session locked to.
  };

  /**
   * @brief Whether the client microphone can be offered to a new session.
   *
   * @return True when the setting is on, the virtual microphone is ready, no session owns it and the
   * microphone socket of the running broadcast, if any, is bound.
   */
  bool available();

  /**
   * @brief Whether this host can accept a client microphone at all.
   *
   * @return True when the setting is on and the platform supports a virtual microphone.
   */
  bool enabled();

  /**
   * @brief Claim the microphone for a launch session.
   *
   * @param launch_session_id Launch session claiming the microphone.
   * @return True if the microphone was free and is now owned by `launch_session_id`.
   */
  bool try_claim(std::uint32_t launch_session_id);

  /**
   * @brief Release the microphone. A no-op unless `launch_session_id` owns it.
   *
   * @param launch_session_id Launch session releasing the microphone.
   */
  void release(std::uint32_t launch_session_id);

  /**
   * @brief Whether a session owns the microphone.
   */
  bool owned();

  /**
   * @brief Whether an ANNOUNCE should claim the microphone.
   *
   * @param ml_feature_flags Client feature flags from `x-ml-general.featureFlags`.
   * @param mic_setup Whether this RTSP session performed the microphone SETUP.
   */
  bool should_claim(std::uint32_t ml_feature_flags, bool mic_setup);

  /**
   * @brief UDP socket receiving the client microphone stream and routing it to the attached session.
   *
   * Receives on the caller's io_context. Destroy only once that io_context has stopped running.
   */
  class socket_t {
  public:
    /**
     * @brief Bind the socket and start receiving. A bind failure is logged and leaves the socket unbound.
     *
     * @param io Context running the receive loop.
     * @param port UDP port, or 0 for an ephemeral port.
     * @param bind_addr Local address to bind.
     */
    socket_t(boost::asio::io_context &io, std::uint16_t port, const boost::asio::ip::address &bind_addr);
    ~socket_t();

    socket_t(const socket_t &) = delete;
    socket_t &operator=(const socket_t &) = delete;

    /**
     * @brief Route datagrams to a new receiver feeding a new virtual microphone instance.
     *
     * @param launch_session_id Session to attach.
     * @param key Session AES-128 key.
     * @return False if the socket is unbound, another session is attached, or the virtual microphone could not be opened.
     */
    bool attach(std::uint32_t launch_session_id, const crypto::aes_t &key);

    /**
     * @brief Destroy the receiver and virtual microphone of the attached session. A no-op for any other session.
     *
     * @param launch_session_id Session to detach.
     */
    void detach(std::uint32_t launch_session_id);

    /**
     * @brief Bound local port, or 0 when unbound.
     */
    std::uint16_t local_port() const;

    /**
     * @brief Whether the socket bound successfully.
     */
    bool bound() const;

    /**
     * @brief Snapshot of the drop counters.
     */
    socket_stats_t stats() const;

  private:
    struct session_t {
      std::uint32_t id = 0;
      std::unique_ptr<platf::virtual_mic_t> sink;
      std::unique_ptr<receiver_t> receiver;
      std::optional<opener_t> lock_opener;
      std::optional<boost::asio::ip::udp::endpoint> source;
      std::uint64_t foreign = 0;
    };

    void receive();
    void on_receive(const boost::system::error_code &ec, std::size_t bytes);
    void route(std::span<const std::uint8_t> datagram);
    static void end_session(std::unique_ptr<session_t> session);

    boost::asio::ip::udp::socket _socket;
    std::uint16_t _port = 0;
    std::array<std::uint8_t, 1500> _buffer {};
    boost::asio::ip::udp::endpoint _sender;

    mutable std::mutex _mutex;
    std::unique_ptr<session_t> _session;
    socket_stats_t _stats {};
  };

  /**
   * @brief Claim the microphone for a just-started stream session and attach it to the broadcast socket.
   *
   * Never fails the caller: failures are logged and leave the microphone unowned.
   *
   * @param ml_feature_flags Client feature flags from `x-ml-general.featureFlags`.
   * @param mic_setup Whether this RTSP session performed the microphone SETUP.
   * @param launch_session_id Launch session of the stream.
   * @param key Session AES-128 key.
   * @param still_running Evaluated under the registry lock; the claim is skipped when it returns false, so a
   * session that already stopped, and whose release already ran, cannot leave a stale claim.
   */
  void on_announce(std::uint32_t ml_feature_flags, bool mic_setup, std::uint32_t launch_session_id, const crypto::aes_t &key, const std::function<bool()> &still_running);

  /**
   * @brief Detach a stopping stream session from the socket and release its ownership.
   *
   * @param socket Broadcast microphone socket.
   * @param launch_session_id Launch session of the stopping stream.
   */
  void on_session_stop(socket_t &socket, std::uint32_t launch_session_id);

#ifdef SUNSHINE_TESTS
  /**
   * @brief Replace `platf::virtual_mic_status()`; an empty function restores it.
   *
   * @param provider Status provider.
   */
  void set_status_provider_for_tests(std::function<platf::virtual_mic_status_e()> provider);

  /**
   * @brief Replace `platf::virtual_mic()`; an empty function restores it.
   *
   * @param factory Virtual microphone factory.
   */
  void set_sink_factory_for_tests(std::function<std::unique_ptr<platf::virtual_mic_t>()> factory);
#endif
}  // namespace mic
