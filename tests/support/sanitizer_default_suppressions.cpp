// ThreadSanitizer suppressions that every test executable carries. They take effect in a
// thread-sanitizer build only; elsewhere nothing calls the hook.
//
// The reference count of an exception object lives in the C++ ABI library, which is not
// instrumented. When a std::exception_ptr crosses threads (an operation fails on a thread of the
// runtime and its caller rethrows the failure), ThreadSanitizer does not see that the last
// reference is released only after every reader has let go of the object. It then reports the
// destructor, run by the thread that released last, against an earlier read on the other thread.
#if !defined(_WIN32)

// The hook name is fixed by the sanitizer runtime.
// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,readability-identifier-naming)
extern "C" auto __tsan_default_suppressions() -> const char *
{
  // libc++abi, then libstdc++.
  return "race:__cxa_decrement_exception_refcount\n"
         "race:std::__exception_ptr::exception_ptr::_M_release\n";
}
// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,readability-identifier-naming)

#endif
