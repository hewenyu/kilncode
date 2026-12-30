# Agent Note: 单个源码、界面与测试文件不超过 1000 行

Status: implemented
Touches: AGENTS.md, CMakeLists.txt, tests/contracts.py, src/**, ui/**, tests/**

## Problem

随着兵团控制面、蜂群看板、终端交互和集成测试持续演进，`src/`、`ui/` 与 `tests/` 中已有 13 个文件超过 1000 行（最高超过 1900 行）。超大单文件把多个独立职责耦合在同一编译单元或脚本中，增加阅读、评审与并行修改冲突成本。

## Decision

将「`src/`、`ui/`、`tests/` 下任意单个文件不超过 1000 行」定为长期开发规范，并在 `tests/contracts.py` 中加入 `test_single_file_line_limit` 作为每次 `ctest` 的硬性门禁。

超长文件按职责拆分为同模块的内聚子文件：
- C++ 实现按职责拆分为同目录 `.cpp` 与模块内部头文件（`*_internal.hpp`），不改变对外行为。
- 嵌入式 Web 资源（`ui/overview*`）拆分为独立源码文件，并在 `CMakeLists.txt` 配置阶段按顺序拼接进内嵌常量，不增加 HTTP 路由或改动 CSP。
- Python 集成测试通过 Mixin 拆分为 `*_extra.py` 辅助模块并由主测试类继承，保证已有测试类名、方法名与 `.github/acceptance-v1.json` 命令行调用完全不变。

## Alternatives considered

- 仅在 `AGENTS.md` 写口头提醒、不加自动化门禁：历史经验表明没有 CI 拦截的软约束会很快回潮。
- 按固定行数机械切分或为已有超长文件设置白名单豁免：白名单会固化技术债，机械切分则会破坏模块边界；按职责一次拆清并统一执行 1000 行硬上限更利于长期维护。
- 将 `ui/overview` 拆为多条 HTTP 静态资源路由：会增加浏览器请求、服务端路由和 CSP 维护面，不如构建期顺序拼接简单可靠。

## Consequences

- `src/`、`ui/`、`tests/` 任何新增或修改文件超过 1000 行都会在 `contracts` 测试中直接失败，倒逼在功能膨胀前先做职责拆分。
- C++ 编译单元数量略有增加，换来更清晰的模块边界、更快的增量编译以及更低的并行协作冲突率。
