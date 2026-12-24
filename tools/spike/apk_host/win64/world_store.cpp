// Small Win64 driver for the same store methods used by the Android agent.
// No JVM, network service or access to the guest process.
#include "netherlink/agent/mod_store.hpp"

#include <iostream>
#include <string>
#include <string_view>
#include <utility>

int wmain(int argc, wchar_t** argv) {
    if (argc != 3 || !*argv[1]) {
        std::cerr << "usage: nl_spike_world_store FILES_DIR world.list|world.create|world.configure\n";
        return 2;
    }
    const std::wstring_view command(argv[2]);
    std::string method;
    if (command == L"world.list") {
        method = "world.list";
    } else if (command == L"world.create") {
        method = "world.create";
    } else if (command == L"world.configure") {
        method = "world.configure";
    } else {
        std::cerr << "unsupported store method\n";
        return 2;
    }

    using json = nlohmann::json;
    auto params = json::object();
    if (method != "world.list") {
        params = json::parse(std::cin, nullptr, false);
        if (!params.is_object()) {
            std::cerr << "expected one UTF-8 JSON object on stdin\n";
            return 2;
        }
    }

    nl::agent::StoreOptions options;
    options.filesDir   = argv[1];
    options.worldRoots = {options.filesDir};
    nl::link::RpcMethodTable methods;
    [[maybe_unused]] auto channels = nl::agent::addStoreMethods(methods, std::move(options));
    // Store RPCs complete synchronously. Never expose arbitrary methods here.
    int code = 1;
    methods.at(method)(params, [&](nl::Result<json> result) {
        if (!result) {
            std::cerr << result.error().message << '\n';
            return;
        }
        std::cout << result.value().dump() << '\n';
        code = 0;
    });
    return code;
}
