# 项目决策记录

遇到会长期影响工具接口、依赖、会话格式或开发流程的取舍时，沿用 [dsh-osc 的笔记格式](https://github.com/hewenyu/dsh-osc/blob/f00104f1bf19e85db56e4f15b3e174a8cca8ddb5/skills/sustainable-engineering/references/agent-notes.md)。拼写、格式和局部修复无需单独记录。

文件路径为 `{状态}/{类别}/yyyy-mm-dd-topic.md`。状态有 `proposed`、`implemented`、`rejected` 和 `archived`。类别有 `architecture`、`feature`、`process`、`testing`、`bug-fix` 和 `simplification`。查找相关记录可用 `rg -i 关键词 .agents/notes`。

沿用[示例](implemented/process/2026-12-27-project-checks.md)中的英文标题、状态和小节，正文说明为什么这样选、放弃了什么、代价是什么。用 `Touches` 列出相关路径。相同主题就地更新，决策被取代时将旧笔记移到 `archived` 并用 `Supersedes` 指向它。
