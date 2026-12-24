#pragma once

#include "netherlink/link/mux_session.hpp"
#include "netherlink/link/rpc_peer.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <vector>

namespace nl::agent {

// 手机上的 Mod 与存档（design.md §10）。PC 是 Mod 的唯一数据源，这里的包随时可以按 PC 重建。
//
// 布局（filesDir = Context.getFilesDir）：
//   包文件   <filesDir>/games/com.netease/{behavior,resource}_packs/<包名>/...   包名 = manifest uuid 去掉横线
//   同步过的包  <filesDir>/nl/sync/packs.json {"packs":[{type,name}]}：只回收这里登记过的包
//   指纹缓存   <filesDir>/nl/sync/hashes.txt
//   存档配置   <filesDir>/nl/worlds/<存档 id>.json：名称、创建选项、启用的包；进世界脚本每次读取
//   存档数据   <worldRoot>/minecraftWorlds/<存档 id>/（引擎决定放在哪个根目录，两个都检查）
//
// 每个存档有自己启用的包，同一个包可以被多个存档启用；没有任何存档启用的同步包会被删除。
struct StoreOptions {
    std::filesystem::path              filesDir;
    std::vector<std::filesystem::path> worldRoots;
    std::function<nlohmann::json()>    gameState; // 应用状态里的 game（phase、world_id），判断存档是否正在使用
    // 上传进度（手机上的提示悬浮窗用），在 io 线程上调用，须立即返回：
    //   {phase:"start", files, bytes} → {phase:"progress", completed, files, bytes_done, bytes}（最多每 200 ms 一次）
    //   → {phase:"done", completed, bytes} 或 {phase:"failed", message}
    std::function<void(const nlohmann::json&)> onUploadProgress;
};

inline constexpr const char* kDefaultWorldId   = "netherlink_test";
inline constexpr const char* kDefaultWorldName = "NetherLink Test";

// 方法（type 为 "behavior" 或 "resource"）：
//   sync.manifest {world, packs:[{type,name}], page_bytes?, cursor?}
//                 → {packs:[{type,name,exists,files:[{path,size,hash}]}], active, next?}
//   （带 page_bytes 时按页返回，还有剩余时给出 next，下一页原样作为 cursor 发回；同一个包可能跨页）
//   （文件内容不走 RPC：PC 打开 kind 为 kUploadChannelKind 的数据通道，一次发完全部变更文件，格式见 mod_store.cpp）
//   sync.delete   {type,name,paths:[...]}       → {deleted}
//   sync.commit   {world, behavior_packs, resource_packs} → {world, active, removed:[{type,name}]}
//   world.list    {}                            → {default_world, worlds:[...]}（每个带 size_bytes，玩过的带 last_played 毫秒时间戳）
//   world.create  {id, name?, seed?, type?, game_mode?, difficulty?, cheats?, keep_inventory?, daylight_cycle?,
//                  weather_cycle?, mob_spawn?}   → {world}；数据在下次进入这个存档时由引擎创建
//   world.configure {id, 同上的选项} → {world, created}：有则只改给出的选项（保留启用的包），无则创建
//   world.remove  {id}                          → 删除存档数据与配置，回收不再有存档启用的包
//   world.reset   {id}                          → 只删除存档数据，下次进入时按配置重新创建
// 返回接收上传通道的 acceptor，交给 PcLinkOptions::acceptChannel。
inline constexpr const char* kUploadChannelKind = "sync.upload";
// PC 取回手机上生成的文件（截图等）：kind "file.fetch" {name}，文件在 <filesDir>/nl/outbox/<name>，取完即删
inline constexpr const char* kFetchChannelKind = "file.fetch";
[[nodiscard]] link::ChannelAcceptor addStoreMethods(link::RpcMethodTable& table, StoreOptions options);

} // namespace nl::agent
