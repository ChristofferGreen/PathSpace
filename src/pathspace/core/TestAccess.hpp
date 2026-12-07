#pragma once

namespace SP::Testing {

// Explicit, test-only access to private state.
//
// Classes whose internals are exercised directly by the doctest suites declare
// `template <typename Tag> friend struct ::SP::Testing::PrivateAccess;`. Each
// test translation unit specializes PrivateAccess with a tag type of its own
// (usually declared in an anonymous namespace) and exposes exactly the members
// it needs through static accessors. Production code never specializes it.
template <typename Tag>
struct PrivateAccess;

} // namespace SP::Testing
