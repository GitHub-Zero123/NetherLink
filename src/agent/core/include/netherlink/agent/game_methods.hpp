#pragma once

#include "netherlink/agent/runtime_hub.hpp"
#include "netherlink/link/rpc_peer.hpp"

#include <nlohmann/json.hpp>

#include <functional>
#include <memory>

namespace nl::agent {

// agent 向 PC 提供的方法（链路 control 通道上的 JSON-RPC）：
//
//   agent.status                          → agentStatus()：版本、ABI、运行时接入点、链路状态
//   game.exec  {side, code, timeout_ms?}  → 游戏内运行时 py.exec 的结果原样返回
//                                            （Python 异常在 result.exception 中，不作为 RPC 错误）
//   game.ping  {timeout_ms?}              → 游戏内运行时 runtime.ping
//
// 游戏未运行或运行时未连接时返回 game_not_running；超时返回 timeout（代码可能仍在游戏内执行）。
// 只负责转发执行能力，不对代码内容做任何限制或分类。
void addGameMethods(
    link::RpcMethodTable& table, std::shared_ptr<RuntimeHub> hub, std::function<nlohmann::json()> agentStatus
);

} // namespace nl::agent
