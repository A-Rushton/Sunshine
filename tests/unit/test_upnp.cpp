/**
 * @file tests/unit/test_upnp.cpp
 * @brief Test src/upnp.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

// local includes
#include <src/config.h>
#include <src/mic_stream.h>
#include <src/network.h>
#include <src/rtsp.h>
#include <src/stream.h>
#include <src/upnp.h>

TEST(UpnpIsValidIgdTest, RejectsNoIgd) {
  ASSERT_FALSE(upnp::is_valid_igd(upnp::igd_status_e::none));
}

TEST(UpnpIsValidIgdTest, AcceptsConnectedIgd) {
  ASSERT_TRUE(upnp::is_valid_igd(upnp::igd_status_e::connected));
}

#if (MINIUPNPC_API_VERSION >= 18)
TEST(UpnpIsValidIgdTest, AcceptsPrivateIpIgd) {
  // MiniUPnPc 2.2.8+ reports a valid connected IGD with a private IP address as igd_status_e::private_ip.
  ASSERT_TRUE(upnp::is_valid_igd(upnp::igd_status_e::private_ip));
}
#endif

TEST(UpnpIsValidIgdTest, AcceptsDisconnectedIgd) {
  // Regression test for #5462: MiniUPnPc 2.2.8+ reports a valid but disconnected IGD as
  // igd_status_e::disconnected. The old check (status == 1 || status == 2) rejected it, so UPnP port
  // mapping silently failed for routers advertising a valid IGD with NewConnectionStatus=Disconnected.
  ASSERT_TRUE(upnp::is_valid_igd(upnp::igd_status_e::disconnected));
}

TEST(UpnpIsValidIgdTest, RejectsUnknownDevice) {
  ASSERT_FALSE(upnp::is_valid_igd(upnp::igd_status_e::unknown_device));
}

TEST(UpnpIsValidIgdTest, RejectsOutOfRange) {
  ASSERT_FALSE(upnp::is_valid_igd(static_cast<upnp::igd_status_e>(-1)));
  ASSERT_FALSE(upnp::is_valid_igd(static_cast<upnp::igd_status_e>(5)));
  ASSERT_FALSE(upnp::is_valid_igd(static_cast<upnp::igd_status_e>(100)));
}

namespace {
  bool has_udp_mapping(const std::vector<upnp::mapping_t> &mappings, std::string_view port) {
    return std::ranges::any_of(mappings, [&](const upnp::mapping_t &mapping) {
      return mapping.port.proto == "UDP" && mapping.port.wan == port && mapping.port.lan == port && mapping.description == "Sunshine - Microphone";
    });
  }

  class UpnpMicMappingTest: public ::testing::Test {
  protected:
    void SetUp() override {
      _setting = config::audio.mic_passthrough;
      mic::set_status_provider_for_tests([this] {
        return status;
      });
    }

    void TearDown() override {
      mic::set_status_provider_for_tests({});
      config::audio.mic_passthrough = _setting;
    }

    platf::virtual_mic_status_e status = platf::virtual_mic_status_e::ready;

  private:
    bool _setting = true;
  };
}  // namespace

TEST_F(UpnpMicMappingTest, MapsMicPortWhenEnabled) {
  config::audio.mic_passthrough = true;
  const auto port = std::to_string(net::map_port(stream::MIC_STREAM_PORT));
  EXPECT_TRUE(has_udp_mapping(upnp::make_mappings(), port));
}

TEST_F(UpnpMicMappingTest, OmitsMicPortWhenSettingOff) {
  config::audio.mic_passthrough = false;
  const auto port = std::to_string(net::map_port(stream::MIC_STREAM_PORT));
  EXPECT_FALSE(has_udp_mapping(upnp::make_mappings(), port));
}

TEST_F(UpnpMicMappingTest, OmitsMicPortWhenUnsupported) {
  config::audio.mic_passthrough = true;
  status = platf::virtual_mic_status_e::unsupported;
  const auto port = std::to_string(net::map_port(stream::MIC_STREAM_PORT));
  EXPECT_FALSE(has_udp_mapping(upnp::make_mappings(), port));
}
