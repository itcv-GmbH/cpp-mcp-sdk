#include <algorithm>
#include <chrono>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "auth/bounded_exchange.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/strand.hpp>
#include <boost/beast/core/error.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/system_error.hpp>

#include "mcp/detail/cancel_source.hpp"
#include "mcp/runtime/runtime.hpp"
#include "mcp/transport/http/http_client_options.hpp"
#include "mcp/transport/http/http_client_runtime.hpp"
#include "mcp/transport/http/request_cancellation.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"
#include "runtime/runtime_io_access.hpp"

namespace mcp::auth::detail
{

static auto failure(BoundedFailure reason, const std::string &message) -> std::exception_ptr
{
  return std::make_exception_ptr(BoundedOperationError(reason, message));
}

template<typename T>
static auto valueOrThrow(typename Answer<T>::Outcome outcome) -> T
{
  if (const std::exception_ptr *const error = std::get_if<std::exception_ptr>(&outcome); error != nullptr)
  {
    std::rethrow_exception(*error);
  }
  return std::get<T>(std::move(outcome));
}

namespace
{

using Addresses = std::vector<std::string>;
using Deadline = std::optional<std::chrono::steady_clock::time_point>;

}  // namespace

/// The system resolver's addresses of @p host, looked up on the calling thread. A synchronous
/// resolve starts no thread of the context, which nothing runs.
static auto systemLookup(const std::string &host) -> Addresses
{
  boost::asio::io_context context;
  boost::asio::ip::tcp::resolver resolver(context);
  boost::system::error_code error;
  const boost::asio::ip::tcp::resolver::results_type results = resolver.resolve(host, std::string_view {}, error);
  if (error)
  {
    throw BoundedOperationError(BoundedFailure::kFailed, error.message());
  }

  Addresses addresses;
  for (const auto &entry : results)
  {
    addresses.push_back(entry.endpoint().address().to_string());
  }
  return addresses;
}

/// @p addresses without their duplicates, in their order.
static auto distinct(Addresses addresses) -> Addresses
{
  Addresses kept;
  kept.reserve(addresses.size());
  for (std::string &address : addresses)
  {
    if (std::find(kept.begin(), kept.end(), address) == kept.end())
    {
      kept.push_back(std::move(address));
    }
  }
  return kept;
}

/// @p lookup, the system resolver when unset, for @p host on the calling thread.
static auto lookUp(const HostLookup &lookup, const std::string &host) -> Addresses
{
  try
  {
    return distinct(lookup ? lookup(host) : systemLookup(host));
  }
  catch (const BoundedOperationError &)
  {
    throw;
  }
  catch (const std::exception &error)
  {
    throw BoundedOperationError(BoundedFailure::kFailed, error.what());
  }
}

/// What is left of @p deadline, as the timeout of a resolveHost() call: none without a deadline.
static auto timeLeft(const Deadline &deadline) -> std::chrono::milliseconds
{
  if (!deadline.has_value())
  {
    return std::chrono::milliseconds {0};
  }

  const auto left = std::chrono::ceil<std::chrono::milliseconds>(*deadline - std::chrono::steady_clock::now());
  if (left.count() <= 0)
  {
    throw BoundedOperationError(BoundedFailure::kTimedOut, "the HTTP exchange timed out");
  }
  return left;
}

namespace
{

/// One lookup on a lookup thread, answering its caller. A lookup whose caller has its answer
/// already is not made; one destroyed before it ran (its runtime shut down) answers that it was
/// dropped.
class LookupJob
{
public:
  LookupJob(std::shared_ptr<Answer<Addresses>> answer, std::string host, HostLookup lookup)
    : answer_(std::move(answer))
    , host_(std::move(host))
    , lookup_(std::move(lookup))
  {
  }

  LookupJob(const LookupJob &) = delete;
  auto operator=(const LookupJob &) -> LookupJob & = delete;
  LookupJob(LookupJob &&) = delete;
  auto operator=(LookupJob &&) -> LookupJob & = delete;

  ~LookupJob()
  {
    if (!answer_->answered())
    {
      static_cast<void>(answer_->offer(failure(BoundedFailure::kFailed, "the name resolution was dropped")));
    }
  }

  auto operator()() -> void
  {
    if (answer_->answered())
    {
      return;
    }

    Answer<Addresses>::Outcome outcome;
    try
    {
      outcome = lookUp(lookup_, host_);
    }
    catch (...)
    {
      outcome = std::current_exception();
    }
    static_cast<void>(answer_->offer(std::move(outcome)));
  }

private:
  std::shared_ptr<Answer<Addresses>> answer_;
  std::string host_;
  HostLookup lookup_;
};

}  // namespace

BoundedOperationError::BoundedOperationError(BoundedFailure failure, const std::string &message)
  : std::runtime_error(message)
  , failure_(failure)
{
}

auto BoundedOperationError::failure() const noexcept -> BoundedFailure
{
  return failure_;
}

auto deadlineAfter(std::chrono::milliseconds timeout) -> std::optional<std::chrono::steady_clock::time_point>
{
  const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
  if (timeout.count() <= 0 || timeout >= std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::time_point::max() - now))
  {
    return std::nullopt;
  }
  return now + timeout;
}

auto resolveHost(std::string_view host, const HostResolution &how) -> std::vector<std::string>
{
  const Deadline deadline = deadlineAfter(how.timeout);
  if (how.stop.isCancelled())
  {
    throw BoundedOperationError(BoundedFailure::kStopped, "the name resolution was stopped");
  }

  // Only an executor is kept while the call waits: a shutdown answers it, whoever holds the runtime.
  const auto answer = std::make_shared<Answer<Addresses>>();
  boost::asio::any_io_executor stopDelivery;
  bool handedOver = false;
  if (const std::shared_ptr<runtime::Runtime> runtime = how.runtime != nullptr ? how.runtime : runtime::Runtime::shared(); runtime != nullptr)
  {
    // Every copy of the callable shares the job: it answers "dropped" only once the last copy
    // is gone without having run it.
    const auto job = std::make_shared<LookupJob>(answer, std::string(host), how.lookup);
    handedOver = runtime::RuntimeIoAccess::postLookup(*runtime, [job]() -> void { (*job)(); });
    stopDelivery = runtime->ioExecutor();
  }
  if (!handedOver)
  {
    // No idle lookup thread: the resolver alone bounds the lookup on this thread.
    return lookUp(how.lookup, std::string(host));
  }

  mcp::detail::CancelRegistration onStop;
  if (how.stop.canBeCancelled())
  {
    onStop = how.stop.subscribe(boost::asio::make_strand(stopDelivery),
                                [answer]() -> void { static_cast<void>(answer->offer(failure(BoundedFailure::kStopped, "the name resolution was stopped"))); });
  }

  Answer<Addresses>::Outcome outcome = answer->take(deadline, failure(BoundedFailure::kTimedOut, "the name resolution timed out"));
  onStop.release();
  return valueOrThrow<Addresses>(std::move(outcome));
}

auto exchangeHttp(transport::http::HttpClientOptions options, transport::http::ServerRequest request, const mcp::detail::CancelToken &stop) -> transport::http::ServerResponse
{
  const Deadline deadline = deadlineAfter(options.requestTimeout);
  if (stop.isCancelled())
  {
    throw BoundedOperationError(BoundedFailure::kStopped, "the HTTP exchange was stopped");
  }

  if (!options.dnsResolver)
  {
    // The system lookup, bounded by what is left of the deadline and ended by the stop.
    options.dnsResolver = [deadline, runtime = options.runtime, stop](std::string_view host) -> std::vector<std::string>
    {
      HostResolution resolution;
      resolution.timeout = timeLeft(deadline);
      resolution.runtime = runtime;
      resolution.stop = stop;
      return resolveHost(host, resolution);
    };
  }

  const auto abort = std::make_shared<transport::http::RequestCancellation>();
  request.cancellation = abort;
  mcp::detail::CancelRegistration onStop;
  if (stop.canBeCancelled())
  {
    if (const std::shared_ptr<runtime::Runtime> runtime = options.runtime != nullptr ? options.runtime : runtime::Runtime::shared(); runtime != nullptr)
    {
      onStop = stop.subscribe(boost::asio::make_strand(runtime->ioExecutor()), [abort]() -> void { abort->cancel(); });
    }
  }

  try
  {
    // A response read whole: this thread runs the exchange on a context of its own.
    const transport::http::HttpClientRuntime client(std::move(options));
    return client.execute(request);
  }
  catch (const boost::system::system_error &error)
  {
    // The deadline ended the exchange, also when a stop came that was not delivered before it.
    if (error.code() == boost::beast::error::timeout)
    {
      throw BoundedOperationError(BoundedFailure::kTimedOut, "the HTTP exchange timed out");
    }
    if (abort->isCancelled())
    {
      throw BoundedOperationError(BoundedFailure::kStopped, "the HTTP exchange was stopped");
    }
    throw;
  }
  catch (...)
  {
    if (abort->isCancelled())
    {
      throw BoundedOperationError(BoundedFailure::kStopped, "the HTTP exchange was stopped");
    }
    throw;
  }
}

}  // namespace mcp::auth::detail
