#include "netherlink/host/local_machine.hpp"

#include "netherlink/common/bytes.hpp"

#include <algorithm>
#include <random>
#include <utility>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <unistd.h>
#endif

namespace nl::host {

namespace {

bool unusable(const std::uint32_t value) {
    const auto a = value >> 24;
    const auto b = (value >> 16) & 0xFF;
    return a == 127 || (a == 169 && b == 254) || (a == 198 && (b == 18 || b == 19));
}

bool privateRange(const std::uint32_t value) {
    const auto a = value >> 24;
    const auto b = (value >> 16) & 0xFF;
    return a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168);
}

} // namespace

std::vector<std::string> lanAddresses() {
    std::vector<std::pair<int, std::string>> ranked;
#ifdef _WIN32
    constexpr ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
    ULONG size = 16 * 1024;
    std::vector<unsigned char> buffer(size);
    auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    if (GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &size) == ERROR_BUFFER_OVERFLOW) {
        buffer.resize(size);
        adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    }
    if (GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &size) != NO_ERROR) {
        return {};
    }
    for (auto* adapter = adapters; adapter != nullptr; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK) {
            continue;
        }
        const bool physical = adapter->IfType == IF_TYPE_ETHERNET_CSMACD || adapter->IfType == IF_TYPE_IEEE80211;
        const bool gateway  = adapter->FirstGatewayAddress != nullptr;
        for (auto* unicast = adapter->FirstUnicastAddress; unicast != nullptr; unicast = unicast->Next) {
            const auto* address = reinterpret_cast<const sockaddr_in*>(unicast->Address.lpSockaddr);
            const auto  value   = ntohl(address->sin_addr.s_addr);
            if (unusable(value)) {
                continue;
            }
            char text[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &address->sin_addr, text, sizeof text);
            ranked.emplace_back((gateway ? 4 : 0) + (physical ? 2 : 0) + (privateRange(value) ? 1 : 0), text);
        }
    }
#else
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) {
        return {};
    }
    for (auto* item = list; item != nullptr; item = item->ifa_next) {
        if (item->ifa_addr == nullptr || item->ifa_addr->sa_family != AF_INET || (item->ifa_flags & IFF_UP) == 0 ||
            (item->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) != 0) {
            continue;
        }
        const auto* address = reinterpret_cast<const sockaddr_in*>(item->ifa_addr);
        const auto  value   = ntohl(address->sin_addr.s_addr);
        if (unusable(value)) {
            continue;
        }
        char text[INET_ADDRSTRLEN] = {};
        if (!inet_ntop(AF_INET, &address->sin_addr, text, sizeof text)) continue;
        const std::string_view name = item->ifa_name ? item->ifa_name : "";
        // Prefer Wi-Fi/Ethernet (en* on macOS) over VM and container bridges.
        const bool physical = name.starts_with("en") || name.starts_with("eth") || name.starts_with("wl");
        ranked.emplace_back((physical ? 2 : 0) + (privateRange(value) ? 1 : 0), text);
    }
    freeifaddrs(list);
#endif
    std::stable_sort(ranked.begin(), ranked.end(), [](const auto& l, const auto& r) { return l.first > r.first; });
    std::vector<std::string> result;
    for (auto& entry : ranked) {
        if (std::find(result.begin(), result.end(), entry.second) == result.end()) {
            result.push_back(std::move(entry.second));
        }
    }
    return result;
}

std::string computerName() {
#ifdef _WIN32
    wchar_t buffer[MAX_COMPUTERNAME_LENGTH + 1] = {};
    DWORD   size = MAX_COMPUTERNAME_LENGTH + 1;
    if (!GetComputerNameW(buffer, &size)) {
        return "PC";
    }
    const int length = WideCharToMultiByte(CP_UTF8, 0, buffer, static_cast<int>(size), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, buffer, static_cast<int>(size), out.data(), length, nullptr, nullptr);
    return out;
#else
    char buffer[256] = {};
    return gethostname(buffer, sizeof buffer) == 0 ? std::string(buffer) : std::string("PC");
#endif
}

int currentProcessId() {
#ifdef _WIN32
    return static_cast<int>(GetCurrentProcessId());
#else
    return static_cast<int>(getpid());
#endif
}

std::string randomPairingCode() {
    std::random_device                 device;
    std::uniform_int_distribution<int> digit(0, 9);
    std::string                        code;
    for (int index = 0; index < 6; ++index) {
        code.push_back(static_cast<char>('0' + digit(device)));
    }
    return code;
}

std::string randomHex(const std::size_t count) {
    std::random_device                     device;
    std::uniform_int_distribution<unsigned> byte(0, 255);
    Bytes                                   bytes(count);
    for (auto& value : bytes) {
        value = static_cast<std::uint8_t>(byte(device));
    }
    return toHex(bytes);
}

} // namespace nl::host
