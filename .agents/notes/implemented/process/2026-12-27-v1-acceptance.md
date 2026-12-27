# Agent Note: 为未发布的全新 v1 接口独立登记验收条件

Status: implemented
Touches: .github/acceptance-v1.json, .github/workflows/verify.yml, tools/verify-v1.mjs, tests/**

## Problem

最初的原型在提交 `48fb44249808a20a9f0559deed5f7a2f3d252221` 的验收表固定了已经取消的参数、逐次授权策略和旧测试入口。用户已明确不要求兼容未发布的原型。新规格只允许 `full` 和 `auto`，旧表无法同时表达新要求。

## Decision

原型验收表留在 Git 历史。[v1 验收表](../../../../.github/acceptance-v1.json)使用单独路径和新 ID。维护者用[项目入口](../../../../tools/verify-v1.mjs)核对固定上游检查器的 SHA-256，仅把其项目文件常量指向 v1 路径。上游检出目录保持原样。所有分支均对实际目标提交比较，保留冻结规则、负例、干净工作区和执行后漂移检查。

## Alternatives considered

- 恢复旧命令和旧权限档位会违反项目的全新接口要求。
- 直接覆写原表会破坏原型已经冻结的命令与断言。忽略历史比较还会让将来的验收条件失去约束。

## Consequences

新测试继续覆盖断流恢复、作用域、并发写入、日志、脚本生成和异常清理，并增加独立审核、模型档位及浏览器操作。更换上游检查器版本需要复核入口和依赖摘要。后续 v1 变更以现有登记为基准，只添加新条件。
