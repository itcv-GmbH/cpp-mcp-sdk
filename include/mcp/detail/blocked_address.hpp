#pragma once

#include <cstdint>

#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/address_v6.hpp>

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

/// True for IPv6 addresses that discovery fetches must not contact:
/// loopback, unspecified, multicast, unique local, link-local, documentation,
/// and IPv4-mapped addresses whose IPv4 address is blocked.
inline auto isBlockedIpv6(const boost::asio::ip::address_v6 &address) -> bool
{
  if (address.is_loopback() || address.is_unspecified() || address.is_multicast())
  {
    return true;
  }

  if (address.is_v4_mapped())
  {
    const auto bytes = address.to_bytes();
    const std::uint32_t mappedAddress = (static_cast<std::uint32_t>(bytes[12]) << 24U) | (static_cast<std::uint32_t>(bytes[13]) << 16U)
      | (static_cast<std::uint32_t>(bytes[14]) << 8U) | static_cast<std::uint32_t>(bytes[15]);
    return isBlockedIpv4(mappedAddress);
  }

  const auto bytes = address.to_bytes();
  if ((bytes[0] & 0xFEU) == 0xFCU)
  {
    return true;
  }

  if (bytes[0] == 0xFEU && (bytes[1] & 0xC0U) == 0x80U)
  {
    return true;
  }

  return bytes[0] == 0x20U && bytes[1] == 0x01U && bytes[2] == 0x0DU && bytes[3] == 0xB8U;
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

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers, readability-redundant-casting)

}  // namespace mcp::detail
