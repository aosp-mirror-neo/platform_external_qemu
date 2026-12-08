// Copyright 2026 Google LLC
//
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Unit tests for numeric host detection and getaddrinfo() flag selection in
// util/qemu-sockets.c (b/593114323).

#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <vector>

extern "C" {
#include "qemu/osdep.h"
#ifndef _WIN32
#include <net/if.h>
#endif
#include "qapi/error.h"
#include "qemu/sockets.h"
}

#ifndef AI_ADDRCONFIG
#define AI_ADDRCONFIG 0
#endif

#ifndef AI_V4MAPPED
#define AI_V4MAPPED 0
#endif

#ifndef AI_NUMERICSERV
#define AI_NUMERICSERV 0
#endif

namespace {

class QemuSocketsTest : public ::testing::Test {
 protected:
  static void SetUpTestSuite() { ASSERT_EQ(socket_init(), 0); }
};

TEST_F(QemuSocketsTest, DetectsNumericIPv4AndIPv6Hosts) {
  // Plain IPv4 literals.
  EXPECT_TRUE(inet_is_numeric_host("127.0.0.1"));
  EXPECT_TRUE(inet_is_numeric_host("0.0.0.0"));
  EXPECT_TRUE(inet_is_numeric_host("192.0.2.1"));
  EXPECT_TRUE(inet_is_numeric_host("255.255.255.255"));

  // Plain IPv6 literals.
  EXPECT_TRUE(inet_is_numeric_host("::1"));
  EXPECT_TRUE(inet_is_numeric_host("::"));
  EXPECT_TRUE(inet_is_numeric_host("2001:db8::1"));
  EXPECT_TRUE(inet_is_numeric_host("::ffff:127.0.0.1"));
  EXPECT_TRUE(inet_is_numeric_host("fe80::1"));

  // Scoped IPv6 literals with zone IDs (interface names and numeric indices).
  EXPECT_TRUE(inet_is_numeric_host("fe80::1%eth0"));
  EXPECT_TRUE(inet_is_numeric_host("::1%lo"));
  EXPECT_TRUE(inet_is_numeric_host("fe80::1%2"));
  EXPECT_TRUE(inet_is_numeric_host("fe80::1%en0"));
}

TEST_F(QemuSocketsTest, RejectsHostnamesAndMalformedLiterals) {
  EXPECT_FALSE(inet_is_numeric_host(nullptr));
  EXPECT_FALSE(inet_is_numeric_host(""));
  EXPECT_FALSE(inet_is_numeric_host("localhost"));
  EXPECT_FALSE(inet_is_numeric_host("example.com"));
  EXPECT_FALSE(inet_is_numeric_host("127.0.0.1.example.com"));
  EXPECT_FALSE(inet_is_numeric_host("999.999.999.999"));
  EXPECT_FALSE(inet_is_numeric_host("127.0.0"));
  EXPECT_FALSE(inet_is_numeric_host("[::1]"));
  EXPECT_FALSE(inet_is_numeric_host(":::1"));

  // Malformed scoped literals.
  EXPECT_FALSE(inet_is_numeric_host("fe80::1%"));
  EXPECT_FALSE(inet_is_numeric_host("%eth0"));
  EXPECT_FALSE(inet_is_numeric_host("fe80::1%eth0%extra"));
  EXPECT_FALSE(inet_is_numeric_host("127.0.0.1%lo"));
  EXPECT_FALSE(inet_is_numeric_host("localhost%lo"));
  const std::string overlong = std::string(64, 'a') + "%eth0";
  EXPECT_FALSE(inet_is_numeric_host(overlong.c_str()));
}

TEST_F(QemuSocketsTest, ConnectAiFlagsHonorNumericOption) {
  InetSocketAddress saddr = {};
  saddr.has_numeric = true;
  saddr.numeric = true;

  EXPECT_EQ(inet_connect_ai_flags(&saddr, "localhost", false),
            AI_NUMERICHOST | AI_NUMERICSERV);
  EXPECT_EQ(inet_connect_ai_flags(&saddr, "localhost", true),
            AI_NUMERICHOST | AI_NUMERICSERV | AI_V4MAPPED);
  EXPECT_EQ(inet_connect_ai_flags(&saddr, "127.0.0.1", true),
            AI_NUMERICHOST | AI_NUMERICSERV | AI_V4MAPPED);
}

TEST_F(QemuSocketsTest, ConnectAiFlagsBypassAddrConfigForNumericLiterals) {
  InetSocketAddress saddr = {};

  for (const char* host : {"127.0.0.1", "::1", "fe80::1%eth0", "::1%lo"}) {
    EXPECT_EQ(inet_connect_ai_flags(&saddr, host, false), AI_NUMERICHOST)
        << "host=" << host;
    EXPECT_EQ(inet_connect_ai_flags(&saddr, host, true),
              AI_NUMERICHOST | AI_V4MAPPED)
        << "host=" << host;
  }

  // Explicit numeric=false still bypasses AI_ADDRCONFIG for numeric IPs
  // without setting AI_NUMERICSERV.
  saddr.has_numeric = true;
  saddr.numeric = false;
  EXPECT_EQ(inet_connect_ai_flags(&saddr, "127.0.0.1", false), AI_NUMERICHOST);
}

TEST_F(QemuSocketsTest, ConnectAiFlagsPreserveAddrConfigForHostnames) {
  InetSocketAddress saddr = {};

  EXPECT_EQ(inet_connect_ai_flags(&saddr, "localhost", false),
            AI_CANONNAME | AI_ADDRCONFIG);
  EXPECT_EQ(inet_connect_ai_flags(&saddr, "localhost", true),
            AI_CANONNAME | AI_ADDRCONFIG | AI_V4MAPPED);

  saddr.has_numeric = true;
  saddr.numeric = false;
  EXPECT_EQ(inet_connect_ai_flags(&saddr, "example.com", true),
            AI_CANONNAME | AI_ADDRCONFIG | AI_V4MAPPED);
}

TEST_F(QemuSocketsTest, InetConnectSaddrHonorsNumericFlag) {
  char host[] = "localhost";
  char port[] = "1";
  InetSocketAddress saddr = {};
  saddr.host = host;
  saddr.port = port;
  saddr.has_numeric = true;
  saddr.numeric = true;

  Error* err = nullptr;
  EXPECT_EQ(inet_connect_saddr(&saddr, &err), -1);
  ASSERT_NE(err, nullptr);
  EXPECT_NE(
      std::string(error_get_pretty(err)).find("address resolution failed"),
      std::string::npos)
      << error_get_pretty(err);
  error_free(err);

#if AI_NUMERICSERV != 0
  char num_host[] = "127.0.0.1";
  char service_port[] = "http";
  saddr.host = num_host;
  saddr.port = service_port;
  err = nullptr;
  EXPECT_EQ(inet_connect_saddr(&saddr, &err), -1);
  ASSERT_NE(err, nullptr);
  EXPECT_NE(
      std::string(error_get_pretty(err)).find("address resolution failed"),
      std::string::npos)
      << error_get_pretty(err);
  error_free(err);
#endif
}

TEST_F(QemuSocketsTest, InetConnectSaddrConnectsToLoopbackNumericIPv4) {
  char listen_host[] = "127.0.0.1";
  char listen_port[] = "0";
  SocketAddress listen_addr = {};
  listen_addr.type = SOCKET_ADDRESS_TYPE_INET;
  listen_addr.u.inet.host = listen_host;
  listen_addr.u.inet.port = listen_port;
  listen_addr.u.inet.has_ipv4 = true;
  listen_addr.u.inet.ipv4 = true;

  Error* err = nullptr;
  const int server_fd = socket_listen(&listen_addr, 2, &err);
  ASSERT_GE(server_fd, 0) << (err ? error_get_pretty(err) : "unknown error");

  SocketAddress* bound = socket_local_address(server_fd, &err);
  ASSERT_NE(bound, nullptr) << (err ? error_get_pretty(err) : "unknown error");
  ASSERT_EQ(bound->type, SOCKET_ADDRESS_TYPE_INET);
  std::string port_str = bound->u.inet.port;
  qapi_free_SocketAddress(bound);

  for (bool explicit_numeric : {false, true}) {
    InetSocketAddress client = {};
    client.host = listen_host;
    client.port = port_str.data();
    client.has_ipv4 = true;
    client.ipv4 = true;
    client.has_numeric = explicit_numeric;
    client.numeric = explicit_numeric;

    err = nullptr;
    const int client_fd = inet_connect_saddr(&client, &err);
    ASSERT_GE(client_fd, 0) << "explicit_numeric=" << explicit_numeric << ": "
                            << (err ? error_get_pretty(err) : "unknown error");

    const int accepted_fd = accept(server_fd, nullptr, nullptr);
    EXPECT_GE(accepted_fd, 0);
    if (accepted_fd >= 0) {
      close(accepted_fd);
    }
    close(client_fd);
  }

  close(server_fd);
}

TEST_F(QemuSocketsTest, InetConnectSaddrConnectsToLoopbackIPv6AndScopedIPv6) {
  char listen_host[] = "::1";
  char listen_port[] = "0";
  SocketAddress listen_addr = {};
  listen_addr.type = SOCKET_ADDRESS_TYPE_INET;
  listen_addr.u.inet.host = listen_host;
  listen_addr.u.inet.port = listen_port;
  listen_addr.u.inet.has_ipv6 = true;
  listen_addr.u.inet.ipv6 = true;

  Error* err = nullptr;
  const int server_fd = socket_listen(&listen_addr, 4, &err);
  if (server_fd < 0) {
    error_free(err);
    GTEST_SKIP() << "IPv6 loopback unavailable on test host";
  }

  SocketAddress* bound = socket_local_address(server_fd, &err);
  ASSERT_NE(bound, nullptr) << (err ? error_get_pretty(err) : "unknown error");
  ASSERT_EQ(bound->type, SOCKET_ADDRESS_TYPE_INET);
  std::string port_str = bound->u.inet.port;
  qapi_free_SocketAddress(bound);

  std::vector<std::string> hosts = {"::1"};
#ifndef _WIN32
  for (const char* iface : {"lo", "lo0"}) {
    const unsigned int idx = if_nametoindex(iface);
    if (idx != 0) {
      hosts.push_back("::1%" + std::to_string(idx));
      break;
    }
  }
#endif

  for (std::string& target_host : hosts) {
    InetSocketAddress client = {};
    client.host = target_host.data();
    client.port = port_str.data();
    client.has_ipv6 = true;
    client.ipv6 = true;

    err = nullptr;
    const int client_fd = inet_connect_saddr(&client, &err);
    ASSERT_GE(client_fd, 0) << "host=" << target_host << ": "
                            << (err ? error_get_pretty(err) : "unknown error");

    const int accepted_fd = accept(server_fd, nullptr, nullptr);
    EXPECT_GE(accepted_fd, 0);
    if (accepted_fd >= 0) {
      close(accepted_fd);
    }
    close(client_fd);
  }

  close(server_fd);
}

TEST_F(QemuSocketsTest, SocketDgramHonorsNumericFlagAndNumericHost) {
  char hostname[] = "localhost";
  char port[] = "9";
  SocketAddress remote = {};
  remote.type = SOCKET_ADDRESS_TYPE_INET;
  remote.u.inet.host = hostname;
  remote.u.inet.port = port;
  remote.u.inet.has_numeric = true;
  remote.u.inet.numeric = true;

  Error* err = nullptr;
  EXPECT_EQ(socket_dgram(&remote, nullptr, &err), -1);
  ASSERT_NE(err, nullptr);
  EXPECT_NE(
      std::string(error_get_pretty(err)).find("address resolution failed"),
      std::string::npos)
      << error_get_pretty(err);
  error_free(err);

  char ip[] = "127.0.0.1";
  remote.u.inet.host = ip;
  remote.u.inet.has_ipv4 = true;
  remote.u.inet.ipv4 = true;
  remote.u.inet.has_numeric = false;
  remote.u.inet.numeric = false;

  err = nullptr;
  const int dgram_fd = socket_dgram(&remote, nullptr, &err);
  ASSERT_GE(dgram_fd, 0) << (err ? error_get_pretty(err) : "unknown error");
  close(dgram_fd);
}

}  // namespace
