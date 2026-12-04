#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#endif

#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/address_v6.hpp>
#include <mcp/detail/url.hpp>

namespace mcp::detail
{

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers, readability-redundant-casting)

inline constexpr std::uint32_t kIpv4FirstOctetMask = 0xFF000000U;
inline constexpr std::uint32_t kIpv4SecondOctetMask = 0x00FF0000U;
inline constexpr std::uint32_t kIpv4ThirdOctetMask = 0x0000FF00U;
inline constexpr std::uint32_t kIpv4SecondOctetShift = 16U;
inline constexpr std::uint32_t kIpv4ThirdOctetShift = 8U;

/// True for IPv4 addresses (host byte order) that discovery fetches must not
/// contact: "this network", private, loopback, shared (CGNAT), link-local,
/// IETF protocol assignments, documentation, benchmarking, multicast and
/// reserved ranges.
inline auto isBlockedIpv4(std::uint32_t value) -> bool
{
  const auto octet0 = static_cast<std::uint32_t>((value & kIpv4FirstOctetMask) >> 24U);
  const auto octet1 = static_cast<std::uint32_t>((value & kIpv4SecondOctetMask) >> kIpv4SecondOctetShift);
  const auto octet2 = static_cast<std::uint32_t>((value & kIpv4ThirdOctetMask) >> kIpv4ThirdOctetShift);

  if (octet0 == 0U || octet0 == 10U || octet0 == 127U)
  {
    return true;
  }

  if (octet0 == 100U && octet1 >= 64U && octet1 <= 127U)
  {
    return true;
  }

  if (octet0 == 169U && octet1 == 254U)
  {
    return true;
  }

  if (octet0 == 172U && octet1 >= 16U && octet1 <= 31U)
  {
    return true;
  }

  if (octet0 == 192U && octet1 == 168U)
  {
    return true;
  }

  if (octet0 == 192U && octet1 == 0U && (octet2 == 0U || octet2 == 2U))
  {
    return true;
  }

  // Deprecated 6to4 relay anycast (RFC 7526) and 6a44-relay anycast (RFC 6751).
  if (octet0 == 192U && octet1 == 88U && octet2 == 99U)
  {
    return true;
  }

  if (octet0 == 198U && (octet1 == 18U || octet1 == 19U || (octet1 == 51U && octet2 == 100U)))
  {
    return true;
  }

  if (octet0 == 203U && octet1 == 0U && octet2 == 113U)
  {
    return true;
  }

  return octet0 >= 224U;
}

/// True when bytes[begin..end) are all zero.
inline auto hasZeroBytes(const boost::asio::ip::address_v6::bytes_type &bytes, std::size_t begin, std::size_t end) -> bool
{
  for (std::size_t i = begin; i < end; ++i)
  {
    if (bytes.at(i) != 0U)
    {
      return false;
    }
  }
  return true;
}

/// True for IPv6 addresses that outbound requests must not contact:
/// scoped addresses, loopback, unspecified, multicast, IPv4-compatible (::/96),
/// IPv4-mapped (::ffff:0:0/96) embedding a blocked IPv4, SIIT (::ffff:0:0:0/96),
/// NAT64 (64:ff9b::/96, 64:ff9b:1::/48), discard/dummy (100::/64, 100:0:0:1::/64),
/// IETF protocol assignments (2001::/23, including Teredo 2001::/32, benchmarking
/// 2001:2::/48 and deprecated ORCHID 2001:10::/28), documentation (2001:db8::/32,
/// 3fff::/20), 6to4 (2002::/16), SRv6 SIDs (5f00::/16), unique local (fc00::/7),
/// link-local (fe80::/10), deprecated site-local (fec0::/10), and RFC 5214 ISATAP
/// interface identifiers embedding a blocked IPv4.
inline auto isBlockedIpv6(const boost::asio::ip::address_v6 &address) -> bool  // NOLINT(readability-function-cognitive-complexity)
{
  if (address.scope_id() != 0U || address.is_loopback() || address.is_unspecified() || address.is_multicast())
  {
    return true;
  }

  const auto bytes = address.to_bytes();
  const std::uint32_t lowIpv4 = (static_cast<std::uint32_t>(bytes[12]) << 24U) | (static_cast<std::uint32_t>(bytes[13]) << kIpv4SecondOctetShift)
    | (static_cast<std::uint32_t>(bytes[14]) << kIpv4ThirdOctetShift) | static_cast<std::uint32_t>(bytes[15]);

  // ::ffff:0:0/96 (IPv4-mapped): permit dual-stack public IPv4, block non-public IPv4.
  if (address.is_v4_mapped())
  {
    return isBlockedIpv4(lowIpv4);
  }

  // ::/96 (deprecated IPv4-compatible IPv6, RFC 4291 section 2.5.5.1).
  if (hasZeroBytes(bytes, 0U, 12U))
  {
    return true;
  }

  // ::ffff:0:0:0/96 (SIIT IPv4-translated, RFC 2765).
  if (hasZeroBytes(bytes, 0U, 8U) && bytes[8] == 0xFFU && bytes[9] == 0xFFU && bytes[10] == 0x00U && bytes[11] == 0x00U)
  {
    return true;
  }

  // 64:ff9b::/96 (NAT64 well-known, RFC 6052) and 64:ff9b:1::/48 (NAT64 local-use, RFC 8215).
  if (bytes[0] == 0x00U && bytes[1] == 0x64U && bytes[2] == 0xFFU && bytes[3] == 0x9BU && (hasZeroBytes(bytes, 4U, 12U) || (bytes[4] == 0x00U && bytes[5] == 0x01U)))
  {
    return true;
  }

  // 100::/64 (Discard-Only, RFC 6666) and 100:0:0:1::/64 (Dummy IPv6 Prefix, RFC 9780).
  if (bytes[0] == 0x01U && bytes[1] == 0x00U && hasZeroBytes(bytes, 2U, 7U) && (bytes[7] == 0x00U || bytes[7] == 0x01U))
  {
    return true;
  }

  // 2001::/23 (IETF Protocol Assignments, RFC 2928: Teredo 2001::/32, Benchmarking 2001:2::/48, ORCHID, etc.)
  // and 2001:db8::/32 (Documentation, RFC 3849).
  if (bytes[0] == 0x20U && bytes[1] == 0x01U && ((bytes[2] & 0xFEU) == 0x00U || (bytes[2] == 0x0DU && bytes[3] == 0xB8U)))
  {
    return true;
  }

  // 2002::/16 (6to4, RFC 3056).
  if (bytes[0] == 0x20U && bytes[1] == 0x02U)
  {
    return true;
  }

  // 3fff::/20 (Documentation, RFC 9637).
  if (bytes[0] == 0x3FU && bytes[1] == 0xFFU && (bytes[2] & 0xF0U) == 0x00U)
  {
    return true;
  }

  // 5f00::/16 (Segment Routing SRv6 SIDs, RFC 9602).
  if (bytes[0] == 0x5FU && bytes[1] == 0x00U)
  {
    return true;
  }

  // fc00::/7 (Unique-Local, RFC 4193).
  if ((bytes[0] & 0xFEU) == 0xFCU)
  {
    return true;
  }

  // fe80::/10 (Link-Local, RFC 4291) and fec0::/10 (Deprecated Site-Local, RFC 3879).
  if (bytes[0] == 0xFEU && ((bytes[1] & 0xC0U) == 0x80U || (bytes[1] & 0xC0U) == 0xC0U))
  {
    return true;
  }

  // RFC 5214 ISATAP interface identifier (0000:5efe:a.b.c.d or 0200:5efe:a.b.c.d) with a blocked IPv4.
  return (bytes[8] & 0xFDU) == 0x00U && bytes[9] == 0x00U && bytes[10] == 0x5EU && bytes[11] == 0xFEU && isBlockedIpv4(lowIpv4);
}

/// True when @p address is a private, local or otherwise non-public address
/// (see isBlockedIpv4 and isBlockedIpv6).
inline auto isBlockedAddress(const boost::asio::ip::address &address) -> bool
{
  if (address.is_v4())
  {
    return isBlockedIpv4(address.to_v4().to_uint());
  }

  return isBlockedIpv6(address.to_v6());
}

/// True when @p address is a loopback IP (127.0.0.0/8, ::1, or unscoped ::ffff:127.0.0.0/104).
inline auto isLoopbackAddress(const boost::asio::ip::address &address) -> bool
{
  if (address.is_v4())
  {
    return ((address.to_v4().to_uint() & kIpv4FirstOctetMask) >> 24U) == 127U;
  }

  const boost::asio::ip::address_v6 ipv6Address = address.to_v6();
  if (ipv6Address.scope_id() != 0U)
  {
    return false;
  }

  if (ipv6Address.is_loopback())
  {
    return true;
  }

  if (ipv6Address.is_v4_mapped())
  {
    return ipv6Address.to_bytes()[12] == 127U;
  }

  return false;
}

/// True when an outbound connection for @p requestHost may connect to @p address
/// under @p allowPrivateAndLocalAddresses and @p allowLoopbackHttp.
inline auto isAllowedOutboundAddress(const boost::asio::ip::address &address, std::string_view requestHost, bool allowPrivateAndLocalAddresses, bool allowLoopbackHttp) -> bool
{
  if (allowPrivateAndLocalAddresses)
  {
    return true;
  }

  if (allowLoopbackHttp && isLoopbackHost(requestHost))
  {
    return isLoopbackAddress(address);
  }

  return !isBlockedAddress(address);
}

/// Text overload of isAllowedOutboundAddress() for HttpClientOptions::addressFilter.
/// Fails closed when @p addressText is not a valid IP literal.
inline auto isAllowedOutboundAddressText(std::string_view addressText, std::string_view requestHost, bool allowPrivateAndLocalAddresses, bool allowLoopbackHttp) -> bool
{
  if (allowPrivateAndLocalAddresses)
  {
    return true;
  }

  boost::system::error_code parseError;
  const boost::asio::ip::address parsed = boost::asio::ip::make_address(std::string(addressText), parseError);
  if (parseError)
  {
    return false;
  }

  return isAllowedOutboundAddress(parsed, requestHost, allowPrivateAndLocalAddresses, allowLoopbackHttp);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers, readability-redundant-casting)

}  // namespace mcp::detail
