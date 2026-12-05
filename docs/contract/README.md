# 契约（schema）

| 文件 | 描述的对象 |
| --- | --- |
| [`app.schema.json`](app.schema.json) | `apps/<id>/app.json`：一个可安装 app 的身份与需求 |
| [`board.schema.json`](board.schema.json) | `boards/<id>/board.json`：一块板卡的客观事实 |

## 分工

- **schema 负责"说清楚"**：编辑器补全、code review 时对照、新人读字段含义。
  两个 JSON 文件顶部的 `$schema` 指过来，VS Code / JetBrains 开箱就有提示。
- **`tools/aictl.py check` 负责"卡住"**：真正的校验逻辑写在 Python 里，
  **不依赖 `jsonschema` 包**（`pip install` 不该是跑校验的前提），
  所有规则都在 `check_app()` 里逐条实现，报错带 `path` 与中文说明。

两边必须同时改：加字段时先在 schema 里描述，再在 `check_app()` 里落实；
只改一边的话，schema 会变成"看起来能过、跑起来不过"的装饰。

## 关键约定

- `id` 是身份：出现在目录名、`app-<id>-<version>.bin`、selector 的磁贴图标 `icon-<id>.bin` 里。
  **改 id = 换一个 app**（设备会当成新的、旧的仍占着镜像库）。
- `version` 只在 `app.json` 改。`CMakeLists.txt` 里如果写了 `project(x VERSION y)`，
  `check` 会要求两边一致；镜像文件名、日志、manifest 全部以 `app.json` 为准。
- `requires` 是硬门槛：板卡 `capabilities` 里没有，就装不上。`optional` 是可降级能力。
- 板卡事实（屏幕尺寸、按键 GPIO、BSP 组件版本）只在 `board.json` 里写一次。
  文档、SKILL.md、脚本要引用它，不要抄数字——抄一遍就是一份未来的错误。
