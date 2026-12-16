package dev.netherlink.agent;

// :game 进程登记给 agent 的回调对象。agent 通过它的 binder 死亡通知立即得知游戏进程退出。
interface IGameClient {
    String describe();

    // 截图：用 PixelCopy 抓游戏窗口，按 {scale, format: png|jpg, quality} 缩放编码后写到 path（agent 指定，
    // 在 nl/outbox 下）。阻塞到完成，返回 {"ok":true,"width":..,"height":..,"bytes":..} 或 {"ok":false,"error":{code,message}}
    String capture(String paramsJson, String path);

    // 只向当前游戏窗口分发，一次有界手势或取消请求。
    String gesture(String paramsJson);
}
