package dev.netherlink.agent;

// :game 进程登记给 agent 的回调对象。agent 通过它的 binder 死亡通知立即得知游戏进程退出。
interface IGameClient {
    String describe();
}
