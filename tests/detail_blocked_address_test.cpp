#include <string>
#include <vector>

#include <boost/asio/ip/address.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/detail/blocked_address.hpp>

namespace
{

auto blocked(const std::string &text) -> bool
{
  return mcp::detail::isBlockedAddress(boost::asio::ip::make_address(text));
}

}  // namespace

TEST_CASE("isBlockedAddress blocks private, local, documentation and reserved IPv4 ranges", "[detail][blocked_address]")
{
  for (const std::string address : {"0.0.0.0",
                                    "10.0.0.1",
                                    "127.0.0.1",
                                    "100.64.0.1",
                                    "100.127.255.254",
                                    "169.254.169.254",
                                    "172.16.0.1",
                                    "172.31.255.255",
                                    "192.168.1.1",
                                    "192.0.0.8",
                                    "192.0.2.10",
                                    "198.18.0.1",
                                    "198.19.255.255",
                                    "198.51.100.7",
                                    "203.0.113.9",
                                    "224.0.0.1",
                                    "255.255.255.255"})
  {
    INFO(address);
    CHECK(blocked(address));
  }
}

TEST_CASE("isBlockedAddress lets public IPv4 addresses through, including neighbours of blocked ranges", "[detail][blocked_address]")
{
  for (const std::string address : {"8.8.8.8", "93.184.216.34", "100.63.255.255", "100.128.0.1", "172.15.255.255", "172.32.0.1", "192.0.1.1", "198.20.0.1", "223.255.255.254"})
  {
    INFO(address);
    CHECK_FALSE(blocked(address));
  }
}

TEST_CASE("isBlockedAddress classifies IPv6 addresses, mapped IPv4 included", "[detail][blocked_address]")
{
  for (const std::string address : {"::1", "::", "ff02::1", "fc00::1", "fd12:3456::1", "fe80::1", "2001:db8::1", "::ffff:10.0.0.1", "::ffff:127.0.0.1"})
  {
    INFO(address);
    CHECK(blocked(address));
  }

  for (const std::string address : {"2606:4700:4700::1111", "2a00:1450:4001:80b::200e", "::ffff:8.8.8.8"})
  {
    INFO(address);
    CHECK_FALSE(blocked(address));
  }

  CHECK(mcp::detail::isBlockedIpv4(0x0A000001U));
  CHECK_FALSE(mcp::detail::isBlockedIpv4(0x08080808U));
  CHECK(mcp::detail::isBlockedIpv6(boost::asio::ip::make_address_v6("fe80::1")));
}
