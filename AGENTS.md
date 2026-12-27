# KilnCode

KilnCode 是一个可在终端中使用的 C++ 编程助手。先用现有工具解决任务。新增工具前，先从会话里找重复出现的操作，列出输入、输出、权限和失败条件。

## 开发约定

- 每个 Agent 用一个会话循环。工具的参数、权限和实现一起注册，协议适配层只转换消息。
- 默认写入和命令执行都要展示具体内容并得到授权。保持[蜂群的文件归属与通信边界](.agents/notes/implemented/architecture/2026-12-27-local-teams.md)，在工具执行处检查权限。
- 用环境变量传入密钥。测试只用假凭据，提交前检查差异中是否有真实会话、请求头或个人配置。
- 修改前搜索[决策记录](.agents/notes/README.md)。当前行为写在 README 或 docs，取舍写在对应笔记。
- 从编译出的 CLI 验证行为，只替代外部模型接口。新增保护措施要有确实触发它的反例。
- 先用通俗语言说明结果，再给出复现命令和限制。发现实现和约定有出入时，指出差异并用测试确认。

本项目按 [dsh-osc 的分阶段指南](https://github.com/hewenyu/dsh-osc/blob/f00104f1bf19e85db56e4f15b3e174a8cca8ddb5/skills/sustainable-engineering/references/adoption-ladder.md)初始化。[维护方式](.agents/notes/implemented/process/2026-12-27-project-checks.md)记录了采用范围。CLAUDE.md 只导入本文件。

## 开发与验收

开始时阅读[项目验收条件](.github/acceptance.json)和[开发指南](docs/architecture.md)。按验收条件保留失败反例和回归测试，本地构建可用下面三条命令。交付前在只含本次提交的干净工作区按[验证流程](.github/workflows/verify.yml)运行 dsh-osc 检查，比较基准为目标分支。

```sh
cmake -S . -B build
cmake --build build -j 2
ctest --test-dir build --output-on-failure
```
