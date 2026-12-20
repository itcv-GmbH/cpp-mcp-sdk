// Sanitizer suppressions that every test executable carries: ThreadSanitizer race patterns
// and LeakSanitizer frames for OpenSSL-internal exit state. They take effect in the matching
// sanitizer build only; elsewhere nothing calls the hooks.
//
// The reference count of an exception object lives in the C++ ABI library, which is not
// instrumented. When a std::exception_ptr crosses threads (an operation fails on a thread of the
// runtime and its caller rethrows the failure), ThreadSanitizer does not see that the last
// reference is released only after every reader has let go of the object. It then reports the
// destructor, run by the thread that released last, against an earlier read on the other thread.
//
// OpenSSL frees its global locks from an atexit handler at process exit. A thread of the
// runtime that still releases an SSL object at that moment takes one of those locks a moment
// before the handler destroys it. Both sides of the race are inside OpenSSL; the SDK frames
// only hand the object over for release (seen in mcp_sdk_test_conformance_streamable_http_transport
// and mcp_sdk_test_transport_http_tls under the thread sanitizer).
//
// Boost.Asio counts the references of an executor held in an any_executor (its
// shared_target_executor) with fetch_sub(memory_order_release) followed, on the thread that
// releases last, by atomic_thread_fence(memory_order_acquire) (asio detail/atomic_count.hpp).
// The fence is what orders the delete after the other thread's decrement; ThreadSanitizer does
// not model fences and reports the delete against that atomic decrement. Both stacks are inside
// the destructor named below (seen in mcp_sdk_test_concurrency_gap_http_runner, where two I/O
// threads let go of copies of one connection strand's executor).
#if !defined(_WIN32)

// The hook name is fixed by the sanitizer runtime.
// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,readability-identifier-naming)
extern "C" auto __tsan_default_suppressions() -> const char *
{
  // libc++abi, then libstdc++.
  // OpenSSL: the atexit registrar, the lock it frees, and the lock a releasing thread reads.
  return "race:__cxa_decrement_exception_refcount\n"
         "race:std::__exception_ptr::exception_ptr::_M_release\n"
         "race:ossl_init_register_atexit_ossl_\n"
         "race:CRYPTO_THREAD_lock_free\n"
         "race:CRYPTO_THREAD_read_lock\n"
         "race:boost::asio::execution::detail::shared_target_executor::~shared_target_executor\n";
}
// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,readability-identifier-naming)

// LeakSanitizer (Linux address-sanitizer builds): OpenSSL keeps global and per-thread state
// that only its own atexit path frees; a run that ends while that state is live reports
// allocations whose stacks are OpenSSL frames only. The SDK is not the holder of those
// objects, so they must not fail the leak check.
#  if defined(__linux__)
// The hook name is fixed by the sanitizer runtime.
// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,readability-identifier-naming)
extern "C" auto __lsan_default_suppressions() -> const char *
{
  // LeakSanitizer suppressions carry the leak: prefix; the fun: syntax belongs to the
  // other sanitizer runtimes and gcc's libasan rejects it, failing the run on its first
  // leak.
  return "leak:CRYPTO_malloc\n"
         "leak:ERR_vset_error\n"
         "leak:ossl_provider_set_operation_bit\n";
}
// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,readability-identifier-naming)
#  endif
#endif
