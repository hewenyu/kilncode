# KilnCode

KilnCode 是一个可在终端中使用的 C++ 编程助手。先用现有工具解决任务。新增工具前，先从会话里找重复出现的操作，列出输入、输出、权限和失败条件。

## 开发约定

- 保持单进程、单会话循环。工具的参数、风险和实现一起注册，协议适配层只转换消息。
- 默认只自动执行只读文件工具。写入和命令执行要展示具体内容并得到授权。
- 用环境变量传入密钥。测试只用假凭据，提交前检查差异中是否有真实会话、请求头或个人配置。
- 修改前搜索[决策记录](.agents/notes/README.md)。当前行为写在 README 或 docs，取舍写在对应笔记。
- 从编译出的 CLI 验证行为，只替代外部模型接口。新增保护措施要有确实触发它的反例。
- 先用通俗语言说明结果，再给出复现命令和限制。发现实现和约定有出入时，指出差异并用测试确认。

本项目按 [dsh-osc 的分阶段指南](https://github.com/hewenyu/dsh-osc/blob/f00104f1bf19e85db56e4f15b3e174a8cca8ddb5/skills/sustainable-engineering/references/adoption-ladder.md)初始化。[维护方式](.agents/notes/implemented/process/2026-12-27-project-checks.md)记录了采用范围。CLAUDE.md 只导入本文件。
