#pragma once
#include <nlohmann/json.hpp>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

namespace nl::cli {

// Profiling runs as ordinary script execution in the game, so it works with any installed
// app. The official ModSDK flame graph interfaces exist only on PC; on the phone this uses
// Python's cProfile, separately for the client and the server thread.
[[nodiscard]] std::string profileStartScript(const std::string& side, int autoStopSeconds);
[[nodiscard]] std::string profileStopScript(const std::string& side, int top, bool everything, const std::string& sort);
[[nodiscard]] std::string fpsScript();

// One report from samples of several sides: every row says which side it ran on.
[[nodiscard]] nlohmann::json mergeProfiles(
    const std::vector<std::pair<std::string, nlohmann::json>>& results, const std::string& sort
);

void humanProfile(const nlohmann::json& data, std::ostream& out);
void humanFps(const nlohmann::json& data, std::ostream& out);

} // namespace nl::cli
