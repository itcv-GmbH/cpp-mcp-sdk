#include <algorithm>
#include <stdexcept>
#include <utility>

#include "mcp/mrtr/round.hpp"

namespace mcp::mrtr
{

MrtrRoundTrip::MrtrRoundTrip(std::string method,
                             jsonrpc::JsonValue baseParams,
                             const jsonrpc::RequestId &initialWireId,
                             std::optional<jsonrpc::RequestId> logicalId,
                             InputFetcher inputFetcher,
                             WireIdProvider wireIdProvider)
  : method_(std::move(method))
  , baseParams_(std::move(baseParams))
  , initialWireId_(initialWireId)
  , logicalId_(logicalId.has_value() ? std::move(*logicalId) : initialWireId_)
  , inputFetcher_(std::move(inputFetcher))
  , wireIdProvider_(std::move(wireIdProvider))
  , currentWireId_(initialWireId)
{
}

auto MrtrRoundTrip::isAwaitingSend() const noexcept -> bool
{
  return !finished_ && !cancelled_ && !sent_;
}

auto MrtrRoundTrip::isAwaitingResponse() const noexcept -> bool
{
  return !finished_ && !cancelled_ && sent_;
}

auto MrtrRoundTrip::isFinished() const noexcept -> bool
{
  return finished_;
}

auto MrtrRoundTrip::cancelled() const noexcept -> bool
{
  return cancelled_;
}

auto MrtrRoundTrip::logicalId() const noexcept -> const jsonrpc::RequestId &
{
  return logicalId_;
}

auto MrtrRoundTrip::wireId() const noexcept -> const jsonrpc::RequestId &
{
  return currentWireId_;
}

auto MrtrRoundTrip::attempts() const noexcept -> std::size_t
{
  return attempts_;
}

auto MrtrRoundTrip::method() const noexcept -> const std::string &
{
  return method_;
}

static auto fallbackWireId(const jsonrpc::RequestId &base, std::size_t attempt) -> jsonrpc::RequestId
{
  if (const auto *numeric = std::get_if<std::int64_t>(&base))
  {
    return {*numeric + static_cast<std::int64_t>(attempt)};
  }
  return {std::get<std::string>(base) + "-retry-" + std::to_string(attempt)};
}

static auto setProblem(std::string *problem, std::string message) -> void
{
  if (problem != nullptr)
  {
    *problem = std::move(message);
  }
}

auto MrtrRoundTrip::buildNextRequest() -> jsonrpc::Request
{
  if (cancelled_)
  {
    throw std::logic_error("MrtrRoundTrip::buildNextRequest called on a cancelled round");
  }
  if (finished_)
  {
    throw std::logic_error("MrtrRoundTrip::buildNextRequest called on a finished round");
  }
  if (sent_)
  {
    throw std::logic_error("MrtrRoundTrip::buildNextRequest called while a request is still in flight");
  }

  jsonrpc::Request request;
  request.method = method_;
  request.params = baseParams_;
  if (retryPending_)
  {
    jsonrpc::JsonValue retryParams = baseParams_;
    std::string stageError;
    const std::optional<std::string_view> requestState = requestState_.has_value() ? std::optional<std::string_view>(*requestState_) : std::nullopt;
    if (!addRetryInputs(retryParams, pendingResponses_, requestState, &stageError))
    {
      throw std::logic_error("MrtrRoundTrip staging retry inputs failed: " + stageError);
    }
    request.params = std::move(retryParams);
  }

  jsonrpc::RequestId id;
  if (wireIdProvider_)
  {
    id = wireIdProvider_();
  }
  else if (attempts_ == 0)
  {
    id = initialWireId_;
  }
  else
  {
    id = fallbackWireId(initialWireId_, attempts_);
  }

  const auto alreadyUsed = std::find(usedWireIds_.begin(), usedWireIds_.end(), id);
  if (alreadyUsed != usedWireIds_.end())
  {
    throw std::logic_error("MrtrRoundTrip: wire id provider reused an id already used by this round");
  }
  usedWireIds_.push_back(id);

  request.id = id;
  currentWireId_ = id;
  ++attempts_;
  sent_ = true;
  retryPending_ = false;
  return request;
}

auto MrtrRoundTrip::accept(const jsonrpc::Response &response, std::string *problem) -> Outcome
{
  if (cancelled_)
  {
    setProblem(problem, "round cancelled");
    return Outcome::kRejected;
  }
  if (finished_)
  {
    setProblem(problem, "round already finished");
    return Outcome::kRejected;
  }
  if (!sent_)
  {
    // Duplicate/stale response delivery (no request in flight): the round
    // cannot advance further, so it terminates.
    finished_ = true;
    setProblem(problem, "no request in flight for this round");
    return Outcome::kRejected;
  }

  if (const auto *success = std::get_if<jsonrpc::SuccessResponse>(&response))
  {
    if (success->id != currentWireId_)
    {
      finished_ = true;
      setProblem(problem, "response id does not match the in-flight request of this round");
      return Outcome::kRejected;
    }

    ResultKind kind = ResultKind::kComplete;
    std::string classifyError;
    if (!classifyResultType(success->result, &kind, &classifyError))
    {
      finished_ = true;
      setProblem(problem, classifyError);
      return Outcome::kRejected;
    }

    if (kind == ResultKind::kInputRequired)
    {
      sent_ = false;
      return handleInputRequired(success->result, problem);
    }

    // "complete" (and extension result types such as "task") terminate.
    sent_ = false;
    finished_ = true;
    return Outcome::kComplete;
  }

  if (const auto *error = std::get_if<jsonrpc::ErrorResponse>(&response))
  {
    if (!error->hasUnknownId && error->id.has_value() && *error->id != currentWireId_)
    {
      finished_ = true;
      setProblem(problem, "error response id does not match the in-flight request of this round");
      return Outcome::kRejected;
    }
    sent_ = false;
    finished_ = true;
    return Outcome::kComplete;
  }

  finished_ = true;
  setProblem(problem, "unrecognized response kind");
  return Outcome::kRejected;
}

auto MrtrRoundTrip::handleInputRequired(const jsonrpc::JsonValue &result, std::string *problem) -> Outcome
{
  InputRequiredResult inputRequired;
  std::string parseError;
  if (!parseInputRequiredResult(result, inputRequired, &parseError))
  {
    finished_ = true;
    setProblem(problem, "malformed input_required result: " + parseError);
    return Outcome::kRejected;
  }

  if (inputRequired.inputRequests.has_value())
  {
    const InputRequests &requests = *inputRequired.inputRequests;
    if (!inputFetcher_)
    {
      finished_ = true;
      setProblem(problem, "server requested input via inputRequests but no input fetcher is registered for this request");
      return Outcome::kRejected;
    }

    std::optional<InputResponses> responses;
    try
    {
      responses = inputFetcher_(inputRequired);
    }
    catch (const std::exception &error)
    {
      finished_ = true;
      setProblem(problem, std::string("input collection failed: ") + error.what());
      return Outcome::kRejected;
    }

    if (!responses.has_value())
    {
      finished_ = true;
      setProblem(problem, "client declined to fulfill the server's inputRequests");
      return Outcome::kRejected;
    }

    std::vector<std::string> missing;
    std::vector<std::string> unknown;
    std::string checkError;
    if (!checkInputResponseKeys(*responses, requests, missing, unknown, &checkError))
    {
      finished_ = true;
      setProblem(problem, checkError);
      return Outcome::kRejected;
    }
    if (!missing.empty())
    {
      std::string detail;
      for (std::size_t i = 0; i < missing.size(); ++i)
      {
        if (i > 0)
        {
          detail += ", ";
        }
        detail += "'" + missing[i] + "'";
      }
      finished_ = true;
      setProblem(problem, "input responses missing entries for inputRequests: " + detail);
      return Outcome::kRejected;
    }

    pendingResponses_ = std::move(*responses);
  }
  else
  {
    // No inputRequests in this round: the retry must not carry responses
    // from an earlier round (they belong to that round only).
    pendingResponses_.clear();
  }

  if (inputRequired.requestState.has_value())
  {
    requestState_ = inputRequired.requestState;
  }
  else
  {
    // The client MUST NOT echo requestState the server omitted.
    requestState_.reset();
  }

  retryPending_ = true;
  return Outcome::kRetry;
}

auto MrtrRoundTrip::cancel() -> void
{
  cancelled_ = true;
  sent_ = false;
  retryPending_ = false;
  finished_ = true;
}

}  // namespace mcp::mrtr
