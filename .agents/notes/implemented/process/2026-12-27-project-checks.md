# Agent Note: 在项目中保留约定，复用 dsh-osc 的检查器

Status: implemented
Touches: AGENTS.md, CLAUDE.md, .agents/notes/**, .github/**

## Problem

KilnCode 的使用者需要一个小型 C++ 工具。维护者需要让接手的编程助手找到项目规则和可重跑的验收条件。

## Decision

采用 dsh-osc 的项目指南、单行导入和决策笔记模板。验收条件随源码提交。检查器从固定的上游提交运行，构建和运行 KilnCode 不依赖 Node.js。

## Alternatives considered

- 整仓复制会把技能发布、市场配置和上游测试一并带入应用，给每次源码检索增加无关结果。
- 只在个人电脑上装技能会让新克隆缺少项目约定和验收依据。

## Consequences

应用依赖保持精简。维护者运行全套治理检查时需要取得指定版本的 dsh-osc。
