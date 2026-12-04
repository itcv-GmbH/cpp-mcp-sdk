#pragma once

#include <exception>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <typeinfo>
#include <utility>
#include <variant>

#include <mcp/auth/authorization_discovery_error.hpp>
#include <mcp/auth/client_registration_error.hpp>
#include <mcp/auth/enterprise_authorization_error.hpp>
#include <mcp/auth/jose/jose_error.hpp>
#include <mcp/auth/oauth_client_error.hpp>
#include <mcp/auth/oauth_token_endpoint_error.hpp>
#include <mcp/transport/http/http_client_address_blocked_error.hpp>

namespace mcp::auth::detail
{

/// Captures the active exception so concurrent waiters coalescing on one operation each receive
/// an independent exception instance of the same exact type and payload instead of sharing one
/// std::exception_ptr across threads (which triggers libstdc++/libsupc++ uninstrumented
/// reference-count reports under ThreadSanitizer). Falls back to std::exception_ptr only for
/// foreign or derived exception types not listed here. Copy and move are noexcept and allocate
/// nothing, keeping leader commit paths non-throwing.
class CapturedException
{
public:
  CapturedException() noexcept = default;

  [[nodiscard]] static auto captureCurrent() noexcept -> CapturedException
  {
    return captureCurrentWith(
      [](const auto &value) -> auto
      {
        using Value = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Value, const char *>)
        {
          return std::string(value);
        }
        else
        {
          return Value(value);
        }
      });
  }

  template<typename Cloner>
  [[nodiscard]] static auto captureCurrentWith(const Cloner &cloner) noexcept -> CapturedException
  {
    const std::exception_ptr original = std::current_exception();
    if (original == nullptr)
    {
      return {};
    }

    if (CapturedException captured = captureSdkException(original, cloner); captured.hasError())
    {
      return captured;
    }

    if (CapturedException captured = captureStandardException(original, cloner); captured.hasError())
    {
      return captured;
    }

    return CapturedException(Storage(original));
  }

  [[nodiscard]] auto hasError() const noexcept -> bool { return !std::holds_alternative<std::monostate>(storage_); }
  [[nodiscard]] auto usesExceptionPtrFallback() const noexcept -> bool { return std::holds_alternative<std::exception_ptr>(storage_); }

  [[noreturn]] auto rethrow() const -> void
  {
    if (const auto *snapshot = std::get_if<std::shared_ptr<const Snapshot>>(&storage_); snapshot != nullptr && *snapshot != nullptr)
    {
      std::visit(
        [](const auto &payload) -> void
        {
          using Payload = std::decay_t<decltype(payload)>;
          if constexpr (std::is_same_v<Payload, EnterpriseErrorCopy>)
          {
            throw EnterpriseAuthorizationError(payload.reason, payload.response);
          }
          else if constexpr (std::is_same_v<Payload, TokenEndpointErrorCopy>)
          {
            throw OAuthTokenEndpointError(payload.response);
          }
          else if constexpr (std::is_same_v<Payload, OAuthClientErrorCopy>)
          {
            throw OAuthClientError(payload.code, payload.message);
          }
          else if constexpr (std::is_same_v<Payload, DiscoveryErrorCopy>)
          {
            throw AuthorizationDiscoveryError(payload.code, payload.message);
          }
          else if constexpr (std::is_same_v<Payload, ClientRegistrationErrorCopy>)
          {
            throw ClientRegistrationError(payload.code, payload.message);
          }
          else if constexpr (std::is_same_v<Payload, JoseErrorCopy>)
          {
            throw jose::JoseError(payload.code, payload.message);
          }
          else if constexpr (std::is_same_v<Payload, AddressBlockedErrorCopy>)
          {
            throw transport::http::HttpClientAddressBlockedError(payload.blockedAddress, payload.message);
          }
          else if constexpr (std::is_same_v<Payload, InvalidArgumentCopy>)
          {
            throw std::invalid_argument(payload.message);
          }
          else if constexpr (std::is_same_v<Payload, LogicErrorCopy>)
          {
            throw std::logic_error(payload.message);
          }
          else if constexpr (std::is_same_v<Payload, RuntimeErrorCopy>)
          {
            throw std::runtime_error(payload.message);
          }
        },
        **snapshot);
    }

    if (std::holds_alternative<BadAllocTag>(storage_))
    {
      throw std::bad_alloc();
    }

    if (const auto *foreign = std::get_if<std::exception_ptr>(&storage_); foreign != nullptr && *foreign != nullptr)
    {
      std::rethrow_exception(*foreign);
    }

    throw std::logic_error("CapturedException::rethrow called without a captured exception");
  }

private:
  struct EnterpriseErrorCopy
  {
    EnterpriseAuthorizationErrorCode reason;
    std::optional<OAuthTokenErrorResponse> response;
  };

  struct TokenEndpointErrorCopy
  {
    OAuthTokenErrorResponse response;
  };

  struct OAuthClientErrorCopy
  {
    OAuthClientErrorCode code;
    std::string message;
  };

  struct DiscoveryErrorCopy
  {
    AuthorizationDiscoveryErrorCode code;
    std::string message;
  };

  struct ClientRegistrationErrorCopy
  {
    ClientRegistrationErrorCode code;
    std::string message;
  };

  struct JoseErrorCopy
  {
    jose::JoseErrorCode code;
    std::string message;
  };

  struct AddressBlockedErrorCopy
  {
    std::string blockedAddress;
    std::string message;
  };

  struct InvalidArgumentCopy
  {
    std::string message;
  };

  struct LogicErrorCopy
  {
    std::string message;
  };

  struct RuntimeErrorCopy
  {
    std::string message;
  };

  struct BadAllocTag
  {
  };

  using Snapshot = std::variant<EnterpriseErrorCopy,
                                TokenEndpointErrorCopy,
                                OAuthClientErrorCopy,
                                DiscoveryErrorCopy,
                                ClientRegistrationErrorCopy,
                                JoseErrorCopy,
                                AddressBlockedErrorCopy,
                                InvalidArgumentCopy,
                                LogicErrorCopy,
                                RuntimeErrorCopy>;

  using Storage = std::variant<std::monostate, std::shared_ptr<const Snapshot>, BadAllocTag, std::exception_ptr>;

  template<typename Cloner>
  [[nodiscard]] static auto captureSdkException(const std::exception_ptr &original, const Cloner &cloner) noexcept -> CapturedException
  {
    try
    {
      try
      {
        std::rethrow_exception(original);
      }
      catch (const EnterpriseAuthorizationError &error)
      {
        if (typeid(error) == typeid(EnterpriseAuthorizationError))
        {
          return makeSnapshot(EnterpriseErrorCopy {error.reason(), cloner(error.response())}, original);
        }
      }
      catch (const OAuthTokenEndpointError &error)
      {
        if (typeid(error) == typeid(OAuthTokenEndpointError))
        {
          return makeSnapshot(TokenEndpointErrorCopy {cloner(error.response())}, original);
        }
      }
      catch (const OAuthClientError &error)
      {
        if (typeid(error) == typeid(OAuthClientError))
        {
          return makeSnapshot(OAuthClientErrorCopy {error.code(), cloner(error.what())}, original);
        }
      }
      catch (const AuthorizationDiscoveryError &error)
      {
        if (typeid(error) == typeid(AuthorizationDiscoveryError))
        {
          return makeSnapshot(DiscoveryErrorCopy {error.code(), cloner(error.what())}, original);
        }
      }
      catch (const ClientRegistrationError &error)
      {
        if (typeid(error) == typeid(ClientRegistrationError))
        {
          return makeSnapshot(ClientRegistrationErrorCopy {error.code(), cloner(error.what())}, original);
        }
      }
      catch (const jose::JoseError &error)
      {
        if (typeid(error) == typeid(jose::JoseError))
        {
          return makeSnapshot(JoseErrorCopy {error.code(), cloner(error.what())}, original);
        }
      }
      catch (const transport::http::HttpClientAddressBlockedError &error)
      {
        if (typeid(error) == typeid(transport::http::HttpClientAddressBlockedError))
        {
          return makeSnapshot(AddressBlockedErrorCopy {cloner(error.blockedAddress()), cloner(error.what())}, original);
        }
      }
      catch (...)
      {
      }
    }
    catch (...)
    {
      return CapturedException(Storage(original));
    }

    return {};
  }

  template<typename Cloner>
  [[nodiscard]] static auto captureStandardException(const std::exception_ptr &original, const Cloner &cloner) noexcept -> CapturedException
  {
    try
    {
      try
      {
        std::rethrow_exception(original);
      }
      catch (const std::invalid_argument &error)
      {
        if (typeid(error) == typeid(std::invalid_argument))
        {
          return makeSnapshot(InvalidArgumentCopy {cloner(error.what())}, original);
        }
      }
      catch (const std::logic_error &error)
      {
        if (typeid(error) == typeid(std::logic_error))
        {
          return makeSnapshot(LogicErrorCopy {cloner(error.what())}, original);
        }
      }
      catch (const std::runtime_error &error)
      {
        if (typeid(error) == typeid(std::runtime_error))
        {
          return makeSnapshot(RuntimeErrorCopy {cloner(error.what())}, original);
        }
      }
      catch (const std::bad_alloc &error)
      {
        if (typeid(error) == typeid(std::bad_alloc))
        {
          return CapturedException(Storage(BadAllocTag {}));
        }
      }
      catch (...)
      {
      }
    }
    catch (...)
    {
      return CapturedException(Storage(original));
    }

    return {};
  }

  explicit CapturedException(Storage storage) noexcept
    : storage_(std::move(storage))
  {
  }

  template<typename Payload>
  [[nodiscard]] static auto makeSnapshot(Payload payload, const std::exception_ptr &fallback) noexcept -> CapturedException
  {
    try
    {
      return CapturedException(Storage(std::make_shared<const Snapshot>(std::move(payload))));
    }
    catch (...)
    {
      return CapturedException(Storage(fallback));
    }
  }

  Storage storage_;
};

}  // namespace mcp::auth::detail
