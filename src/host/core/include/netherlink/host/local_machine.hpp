#pragma once

#include <string>
#include <vector>

namespace nl::host {

// 本机可供手机连接的 IPv4 地址，最可能连得上的排在前面（配对窗口显示第一个）：
// 有默认网关的物理网卡（以太网 / Wi-Fi）上的私有地址优先；Hyper-V / WSL 之类没有网关的虚拟网卡靠后；
// 198.18.0.0/15（代理软件 TUN 模式常用的保留段）手机永远连不上，直接去掉。
[[nodiscard]] std::vector<std::string> lanAddresses();

// 计算机名（UTF-8），手机上显示为"已连接 <计算机名>"。
[[nodiscard]] std::string computerName();

[[nodiscard]] int currentProcessId();

// 6 位数字配对码。
[[nodiscard]] std::string randomPairingCode();

// n 个随机字节的十六进制文本（令牌、ID）。
[[nodiscard]] std::string randomHex(std::size_t bytes);

} // namespace nl::host
