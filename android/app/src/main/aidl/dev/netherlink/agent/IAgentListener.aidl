package dev.netherlink.agent;

// 状态变化时推送 getState() 的完整快照。
oneway interface IAgentListener {
    void onStateChanged(String stateJson);
}
