#pragma once

namespace mcp::schema::detail
{

/// Constructs the function-local static objects of jsoncons 1.7.0 known to be
/// read by compiling or evaluating a schema; the first call does the work, later
/// calls return. A static object is destroyed after every static object whose
/// construction completed after its own ([basic.start.term]): a static object
/// constructed after this call is destroyed while those statics still exist.
/// Last, it constructs a sentinel, destroyed just before those statics, that
/// refuses every compile that starts from then on with a diagnostic and, except
/// on Windows, waits for the compiles in progress. A jsoncons static object this
/// call misses, and that a compile constructs after it, is destroyed before the
/// sentinel, while compiles are still admitted.
///
/// Validating against a schema that the compiled-schema cache holds reads none
/// of those statics (the scan of a malformed URI in the schema uses the URI error
/// category by address only) and works at any time while the process exits. The
/// cache is bounded: a schema it has evicted, like one never compiled, needs a
/// compile, which is refused once the sentinel is destroyed.
auto constructJsonSchemaStatics() -> void;

}  // namespace mcp::schema::detail
