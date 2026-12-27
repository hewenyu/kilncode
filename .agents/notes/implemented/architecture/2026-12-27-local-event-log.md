# Agent Note: 用本地事件记录还原模型上下文

Status: implemented
Touches: src/agent.cpp, src/session.cpp, src/history.cpp, src/protocol.cpp, src/tools.cpp, CMakeLists.txt

## Problem

要找出值得内置的能力，单看最后一条答复无法知道模型反复运行过哪些脚本、为什么运行、哪些调用失败。不同模型协议也会用不同格式表示同一次操作。

## Decision

每次会话按事件追加到用户私有目录的 JSONL 文件。记录一份工具定义、指令和每次请求选择的历史范围，保留外显消息、参数和结果。C++ 工具表共用参数校验和权限检查。网络层交给 libcurl，JSON 解析和编码交给 nlohmann/json。

## Alternatives considered

- 只存工具次数会丢失脚本内容、原始需求和失败原因。
- 每轮重复保存整个 HTTP 请求会让长会话占用的空间接近平方增长，还容易误存认证头。
- 直接保存提供方的响应结构会让统计和恢复逻辑依赖具体协议。

## Consequences

离线查看和跨协议继续对话不需要模型服务保留会话。记录含有代码，查看、分享和删除由本机用户负责。恢复时不自动重放结果未知的调用。
