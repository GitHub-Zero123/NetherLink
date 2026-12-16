#include "output.hpp"

namespace nl::cli {

namespace {

std::string dump(const nlohmann::json& value, const int indent) {
    return value.dump(indent, ' ', false, nlohmann::json::error_handler_t::replace);
}

nlohmann::json commandField(const std::string_view command) {
    return command.empty() ? nlohmann::json(nullptr) : nlohmann::json(command);
}

} // namespace

nlohmann::json errorToJson(const Error& error, const FailureDetails& details) {
    nlohmann::json object{
        {"code", std::string(toString(error.code))},
        {"message", error.message},
        {"retryable", error.retryable},
        {"needs_user_action", error.needsUserAction},
    };
    if (!error.hint.empty()) {
        object["hint"] = error.hint;
    }
    if (!details.then.empty()) {
        object["then"] = details.then;
    }
    if (!details.userSteps.empty()) {
        object["user_steps"] = details.userSteps;
    }
    return object;
}

void writeSuccess(
    std::ostream& out, const std::string_view command, const nlohmann::json& data, const HumanFormatter& human,
    const OutputOptions& options
) {
    if (options.json) {
        const nlohmann::json envelope{
            {"ok", true},
            {"command", commandField(command)},
            {"data", data},
            {"elapsed_ms", options.elapsed.count()},
        };
        out << dump(envelope, -1) << '\n';
        out.flush();
        return;
    }
    if (human) {
        human(data, out);
    } else if (data.is_string()) {
        out << data.get<std::string>() << '\n';
    } else {
        out << dump(data, 2) << '\n';
    }
    out.flush();
}

void writeFailure(
    std::ostream& out, std::ostream& err, const std::string_view command, const Error& error,
    const OutputOptions& options, const FailureDetails& details
) {
    if (options.json) {
        nlohmann::json envelope{
            {"ok", false},
            {"command", commandField(command)},
            {"error", errorToJson(error, details)},
            {"elapsed_ms", options.elapsed.count()},
        };
        if (!details.data.is_null()) {
            envelope["data"] = details.data;
        }
        out << dump(envelope, -1) << '\n';
        out.flush();
        return;
    }
    err << "nlk: error[" << toString(error.code) << "]: " << error.message << '\n';
    if (!error.hint.empty()) {
        err << "  hint: " << error.hint << '\n';
    }
    for (std::size_t index = 0; index < details.userSteps.size(); ++index) {
        err << "  " << (index + 1) << ". " << details.userSteps[index] << '\n';
    }
    if (!details.then.empty()) {
        err << "  then: " << details.then << '\n';
    }
    if (error.needsUserAction) {
        err << "  this needs user action; automatic retries will not help\n";
    }
    err.flush();
}

} // namespace nl::cli
