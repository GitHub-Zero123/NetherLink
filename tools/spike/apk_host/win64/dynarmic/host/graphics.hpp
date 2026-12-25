#pragma once
#include "apk.hpp"
#include <memory>

namespace apk {
    class Host;
    class Graphics {
        struct Driver;
        std::unique_ptr<Driver> driver;

    public:
        explicit Graphics(const std::filesystem::path&);
        ~Graphics();
        unsigned swaps{}, draws{};
        Bytes    rgba;
        Addr     dispatch(Host&, const string& name);
    };
} // namespace apk
