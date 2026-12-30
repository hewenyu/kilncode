# kilncode

这是 C++20 编写的终端编程助手。优先让现有工具解决任务，根据真实会话中重复出现的操作提炼个人插件。保持内核小，新增工具前列出输入、输出、权限和失败条件。

## 开发约定

- 开始时阅读[v1 验收条件](.github/acceptance-v1.json)、[实现说明](docs/architecture.md)与涉及的[决策记录](.agents/notes/README.md)。
- 保持[兵团与蜂群的层级边界](.agents/notes/implemented/architecture/2026-12-27-corps-and-waves.md)。同一工作区直接协作，禁止建立额外工作树。执行者不能继续派工，跨项目指令由接收方按自己的策略处理。
- 权限只有 `full` 和 `auto`。审批必须在工具申请资源租约前完成。内置文件写入和回滚都要检查版本，执行前不能只信模型自述。
- 工具参数、权限和实现一起验证。协议适配层不能决定角色权限。模型的推理档位和上游参数从 Profile 读取。保留[可重建的规范事件](.agents/notes/implemented/architecture/2026-12-27-local-event-log.md)。
- `src/`、`ui/`、`tests/` 下的单个文件不得超过 1000 行，超过时按职责拆分并在 `tests/contracts.py` 中持续门禁（参见[文件行数上限约定](.agents/notes/implemented/process/2026-12-30-file-line-limit.md)）。
- 密钥使用环境变量或用户私有的 config.yaml，项目配置禁止写入密钥。自动化测试只使用模拟凭据。提交差异必须排除真实会话、请求头和本机配置。
- 用实际编译出的 CLI 验收，只模拟上游模型。保护措施要有反例。先通俗说明结果，再列出验证方式和使用限制。

## 构建与验证

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure --no-tests=error
```

本项目按 [dsh-osc 分阶段指南](https://github.com/hewenyu/dsh-osc/blob/f00104f1bf19e85db56e4f15b3e174a8cca8ddb5/skills/sustainable-engineering/references/adoption-ladder.md)初始化。[维护方式](.agents/notes/implemented/process/2026-12-27-project-checks.md)和[v1 验收表迁移](.agents/notes/implemented/process/2026-12-27-v1-acceptance.md)记录了取舍。`CLAUDE.md` 只导入本文件。

交付前按[验证流程](.kiln/workflows/ci.yml)在干净检出目录运行检查，基准为实际目标提交。使用同级目录的固定版本 `dsh-osc`，执行 `node tools/verify-v1.mjs "$BASE"`。验收要求已有规则保持不变。涉及网页时同时运行 `python3 tests/dashboard.py build/kilncode`。
