#include <functional>
#include <thread>
#include <utility>

#include "runtime/reader_thread.hpp"

#include "mcp/detail/thread_boundary.hpp"
#include "mcp/sdk/error_reporter.hpp"

namespace mcp::runtime::detail
{

ReaderThread::ReaderThread(std::function<void()> body, std::function<void()> interrupt, ErrorReporter errorReporter)
  : interrupt_(std::move(interrupt))
  , thread_(::mcp::detail::threadBoundary(std::move(body), std::move(errorReporter), "Runtime::reader"))
{
}

ReaderThread::~ReaderThread() noexcept
{
  stop();
}

auto ReaderThread::stop() noexcept -> void
{
  if (!thread_.joinable())
  {
    return;
  }

  try
  {
    if (interrupt_)
    {
      interrupt_();
    }
  }
  catch (...)
  {
    // The join below still waits for the body.
  }

  try
  {
    thread_.join();
  }
  catch (...)
  {
    // Nothing to wait for.
  }
}

}  // namespace mcp::runtime::detail
