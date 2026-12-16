#pragma once

#include "netherlink/cli/spec.hpp"

namespace nl::cli {

// Build a data-only RPC request. No user text is interpolated into Python.
Result<nlohmann::json> automationParams(const ParsedArgs& args);

} // namespace nl::cli
