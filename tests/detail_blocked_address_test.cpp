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
TEST_CASE("CRD-07: isBlockedAddress blocks IPv6 transition, special-purpose, site-local, scoped and 6to4-relay addresses", "[detail][blocked_address][CRD-N-310]")
{
  for (const std::string address : {
         // NAT64 well-known (64:ff9b::/96) and local-use (64:ff9b:1::/48)
         "64:ff9b::127.0.0.1",
         "64:ff9b::169.254.169.254",
         "64:ff9b::8.8.8.8",
         "64:ff9b:1::10.0.0.1",
         "64:ff9b:1:ffff::1",
         // 6to4 (2002::/16)
         "2002:7f00:0001::",
         "2002:a9fe:a9fe::1",
         "2002:0808:0808::1",
         // Teredo (2001::/32) and IETF Protocol Assignments (2001::/23)
         "2001::1",
         "2001:0:4136:e378:8000:63bf:3fff:fdd2",
         "2001:2::1",
         "2001:10::1",
         "2001:1ff:ffff::1",
         // IPv4-compatible (::/96)
         "::127.0.0.1",
         "::10.0.0.1",
         "::8.8.8.8",
         // SIIT IPv4-translated (::ffff:0:0:0/96)
         "::ffff:0:127.0.0.1",
         "::ffff:0:169.254.169.254",
         "::ffff:0:8.8.8.8",
         // Deprecated site-local (fec0::/10)
         "fec0::1",
         "feff:ffff::1",
         // Discard-only (100::/64) and dummy prefix (100:0:0:1::/64)
         "100::1",
         "100:0:0:1::1",
         // Documentation (3fff::/20) and SRv6 SIDs (5f00::/16)
         "3fff::1",
         "3fff:fff:ffff::1",
         "5f00::1",
         "5f00:ffff::1",
         // ISATAP (RFC 5214) embedding blocked IPv4
         "2606:4700::5efe:127.0.0.1",
         "2606:4700::200:5efe:169.254.169.254",
         "2606:4700::5efe:10.0.0.1",
         // IPv4 6to4 / 6a44 relay anycast (192.88.99.0/24)
         "192.88.99.1",
         "192.88.99.2",
       })
  {
    INFO(address);
    CHECK(blocked(address));
  }

  boost::asio::ip::address_v6 scopedPublic = boost::asio::ip::make_address_v6("2606:4700:4700::1111");
  scopedPublic.scope_id(1U);
  CHECK(mcp::detail::isBlockedIpv6(scopedPublic));
  CHECK(mcp::detail::isBlockedAddress(scopedPublic));
}

TEST_CASE("CRD-07: isBlockedAddress allows public IPv6 and IPv4 neighbours outside the blocked prefixes", "[detail][blocked_address][CRD-P-310]")
{
  for (const std::string address : {
         "2001:200::1",
         "2003::1",
         "3fff:1000::1",
         "5f01::1",
         "64:ff9b:2::1",
         "64:ff9b:0:1::1",
         "100:0:0:2::1",
         "::ffff:8.8.8.8",
         "2606:4700::5efe:8.8.8.8",
         "2620:4f:8000::1",
         "192.88.98.255",
         "192.88.100.0",
         "192.31.196.1",
         "192.52.193.1",
         "192.175.48.1",
       })
  {
    INFO(address);
    CHECK_FALSE(blocked(address));
  }
}
