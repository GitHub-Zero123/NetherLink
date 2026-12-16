#pragma once

#include "netherlink/link/rpc_peer.hpp"

#include <filesystem>

namespace nl::agent {

// 手机上的 Mod 存放处（design.md §10）。PC 是唯一的数据源，这里的内容随时可以按 PC 重建。
//   包文件：<filesDir>/games/com.netease/{behavior,resource}_packs/<包名>/...（play_world 按包名在这里找）
//   启用的包：<filesDir>/nl/sync/packs.json {"behavior_packs":[...],"resource_packs":[...]}，进世界脚本每次读取
//
// 方法（参数里的 type 是 "behavior" 或 "resource"）：
//   sync.manifest {packs:[{type,name}]}                     → {packs:[{type,name,exists,files:[{path,size,hash}]}], active}
//   sync.write    {type,name,path,offset,data(base64),size,hash} → {done}；按顺序分块，最后一块校验指纹后替换原文件
//   sync.delete   {type,name,paths:[...]}                   → {deleted}
//   sync.commit   {behavior_packs:[...],resource_packs:[...]} → {active, removed:[{type,name}]}；
//                 之前启用、这次不在列表里的包连同目录一起删除
void addSyncMethods(link::RpcMethodTable& table, std::filesystem::path filesDir);

} // namespace nl::agent
