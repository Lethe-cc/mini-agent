# mini-agent 技术方案 028：文件附件（text inlining，`--file` / `/file`）

## 文档状态
- 状态：**草案（待人工批复后实施）**（2026-12-29）。未实现，§8 为验证**计划**而非结果。
- 关联任务：维护者 2026-12-29 提出"接下来考虑如何实现文件附件"；承接 [026](026-image-input.md)（图片附件通道）与 [file-attachment-survey](../references/file-attachment-survey.md) §6 输入 2（pi 式 `@file` 文本内联，列为零依赖可落地项）。
- 核对日期与代码修订：2026-12-29，基于 dev `67fdeff`。
- 人工评审记录：无。待批复问题见 §10 Q1–Q4。
- 上游决策：[026 §2/§4](026-image-input.md)（图片走多模态 parts、存储 vendor-neutral）、[ADR 007](../decisions/007-file-tools-workspace.md)（workspace 软边界复用）、[008 §5.2](008-mcp-tools.md)（stdout 管道契约、Provider 层 wire 映射纪律）。

## 1. 背景与目标

现状：把文件内容给模型只有三条间接路——①模型自选 `read_file`（需工具档+审批）；②用户手工粘贴/stdin 灌入；③`--image` 仅覆盖图片。缺一条**用户显式、一次性、无需工具审批**的文件附件通道（调研 §0.5：六家中无一家走"非图多模态附件"，pi 用 `@file` 把文本文件直接展开进提示词，是被验证的零依赖形态）。

目标：`ask --file PATH`（可重复）与 TUI `/file <path>`，按内容嗅探分流：

- **图片** → 转入 026 既有通道（`ImagePart`，无新逻辑）；
- **文本**（合法 UTF-8）→ 以 `<file path="…">…</file>` 块**内联进消息正文**；
- 其他二进制 → fail-closed 拒绝并给定向提示。

成功标准：

1. 文本附件零 wire 变化（content 仍是 string）、零 schema 变化、零 Provider 改动——旧二进制读新 session 完全无感。
2. 大小/数量预算显式，截断**告知模型**（不留静默洞，007 §5.5 fail-closed 精神）。
3. 非法 UTF-8 不进请求体（`nlohmann::dump()` 对无效序列抛异常，会在回合深处炸）。
4. 与 `--image`/`/image`、`prune_images`、`/compact`、`looks_binary` 无行为冲突，全部既有回归钩子不破。

## 2. 范围与非目标

范围内：`load_file_attachment` 纯函数（嗅探分流 + UTF-8 校验 + 预算 + 截断标记）、`build_file_block` 文本块组装、CLI `--file`、TUI `/file` 暂存、`FileAttachment` 与 `TurnOptions` 接线、单测 + mock/pty E2E。

非目标（明确不做）：

- **PDF/Office 原生附件**：无跨网关公共子集（026 §2 同判定；Claude Code 的 documents 通道是 Anthropic 私有）。转文本（`pdftotext`）后走本通道，或维持"路径 + read_file"。
- **正文内就地引用（`@path` 混在句子中间展开）**：维护者 2026-12-29 定夺不做"一条消息内嵌文件"——附件语义保持两段式（先暂存、后随消息发送），正文永远不含展开块。`@file` 形态仅作为**独立参数 token**存在（见 §4.4 CLI `@PATH`，pi 同形态），不是正文语法。
- 目录递归附件、glob 展开、行号切片参数（`file:10-40` 语法）：后置。
- 新 session/存储格式：内联即正文，刻意零格式变化（对比图片才需要 schema 3）。
- 工具结果带文件：Tool content 契约不变（026 §2）。

## 3. 约束与参考资料

- 零新依赖：嗅探用现成 `sniff_image_media_type` + `looks_binary` 语义；UTF-8 校验自写线性扫描（确定性 + 可单测，不引入库）。
- 预算锚点：单文件 **64 KiB**（= `FileToolsConfig::read_limit_bytes` 同值，两条"给模型看文件"路径口径一致）；每回合 ≤8 个文本文件、内联合计 ≤256 KiB；字节预算基于实测：256 KiB ≈ 65k token 级，仍在 128k 窗口模型的可对话范围内，且远离 session 10 MiB 上限。Q2 征询数值。
- 截断纪律：超限**不拒**而是 head+tail 截断，块内留 `[... truncated: N bytes omitted ...]` 并追加提示行"use read_file for the full file"（调研 §5 CC 教训：静默丢弃 = 模型坚称没收到）。
- 参考：survey §3（pi file-processor：`<file name=…>` 模板、空文件跳过、图片/文本分流）、§2（opencode 三态 URI——本期无远程故不适用）、§4（Codewhale 入口预算分层思想）。

## 4. 方案与关键取舍

### 4.1 备选与否决

- **方案 A（选定）文本内联**：正文=字符串 ⇒ wire/存储/序列化/导出/上下文估算**全部零改动**（026 的最大成本项——side field、schema 3、prune、save-cap——一条都不需要重走）。截断告知即可；模型把 `<file>` 块当引用材料是 pi/Codewhale 实测过的提示词形态。缺点：大文件挤占上下文由预算硬顶；无行号（read_file 的领域）。
- 方案 B opencode 式 file part（blob store + 服务端读取）：需引入 blob 存储与 URI 分类，违背最小改动；对本地 CLI 无收益。否决。
- 方案 C 不做（维持路径+工具）：`--tools off` 的一次性 `ask` 与脚本场景无解；用户上轮问"文件附件给 LLM"本身证明需求存在。否决，但保留 read_file 为主路径的定位（本通道是"显式、免审批、一次性"）。

### 4.2 分流与校验顺序（`load_file_attachment`）

```
resolve_within_workspace → 常规文件 → 限长读取（cap+1 即停，复用 026 读取纪律）
  → 图片魔数命中? → 是：转 encode_image_bytes，产出 kind=image（026 全套预算随后生效）
  → 否：NUL/控制字节? → 是：拒绝 "binary file; use read_file/run_bash"
  → UTF-8 校验失败? → 拒绝 "not valid UTF-8; convert first"（不 lossy 猜测）
  → 空文件 → 拒绝或跳过（Q3）
  → 文本：产出 kind=text{display_path, bytes(≤64KiB), truncated_bytes}
```

- UTF-8 校验**必须在入队前**完成：`dump()` 异常会发生在回合深处、表现为难归因的回合失败（027 §9 同类"失败位置决定设计"考量）。
- 空文件：与 pi 一致跳过（附件语义是"给模型看内容"，空内容无信息且用户知道自己附了什么）。Q3。

### 4.3 正文块形态（`build_file_block`）

```
<file path="src/core/image.cpp">
…content（≤64 KiB）…
[... truncated: 41200 bytes omitted · use read_file for the full file ...]
</file>
```

- 属性只带 workspace 相对路径（display_path），不带 size/行数——正文本身可数，减少与内容漂移的元数据。
- 多个块按参数顺序追加在用户文字之后（`--file` 顺序即出现顺序）；`attach_images` 的 `[image]` 摘要行机制不受影响（图片仍走 side field，不进正文块）。
- 回合级组装点唯一（新 `attach_files(Message*, blocks, image_attachments)` 或并入现有 attach 流程，实现期定），CLI/TUI 共享，遵守 026"一处构建不许漂移"纪律。

### 4.4 入口与生命周期

- CLI：`ask --file PATH`（可重复、`=`写法同 `--image`）；`--file` 与 `--image` 可混用，各自预算独立计数；加载时机与 `--image` 同（`--cwd` 生效后、网络前）；stderr 回显摘要行（`[file] path · text · 42 KiB (truncated)`），stdout 管道契约不变。
- **CLI `@PATH` 位置参数（维护者 2026-12-29 采纳，pi 同形态）**：`ask` 的位置参数扫描中，**整 token 以 `@` 开头**者按附件处理——`@x.md` 等价 `--file x.md`，`@` 前缀本身不再区分类型（图片/文本由内容嗅探分流，与 `--file` 同一 `load_file_attachment` 规则），其余位置参数照旧组成问题文本。`mini-agent ask @a.md @shot.png "看这两个"` 即一行完成。歧义边界：仅识别**独立 token 的前导 `@`**，不解析问题文本内部的 `@`（`user@example.com`、`@TODO` 出现在句子中一律是文字）；`@-` 与孤立 `@` 视为非法并报错。stdin 模式（`ask -`）不启用 `@` 扫描（正文来自管道）。
- TUI：`/file <path>` 与 `/image` 同构——暂存到下一条消息、`/file clear`、回合消耗、失败/中断归还（026 D2 规则对文本附件同样成立：失败回合不该吞掉暂存）、会话切换清空。注册 `/file` 进 kCommands（Tab 补全）+ `/help` 行。TUI 输入行**不做** `@` 前缀（保持"正文即字面"心智；快速引用走侧栏 `i` 插入路径 + `/file`）。
- 预算超限当场拒绝并列出全部问题（026 批量 fail-closed 同纪律）。

### 4.5 与既有机制的关系

| 机制 | 影响 |
| --- | --- |
| 请求体 | 零变化（content 仍是 string）——026"文本-only 逐字节"回归钩子扩展为"含文本附件仍逐字节"（有测试钉扎） |
| session 文件 | 零格式变化；体积增长受 64 KiB/文件 + 256 KiB/回合约束，save 10 MiB 写前拒绝（D3）兜底 |
| `/context` | 内联文本天然被字符估算器看见（对比图片要常数——本通道无需新常数） |
| `prune_images` / 027 M2 | 正交：文本块不受图片裁剪影响；降级 route 下文本块照常发送 |
| `/compact` | 附件进转录进摘要，正常参与压缩（`build_compact_request` 每消息 1500 字符截断已覆盖） |
| system prompt | 默认提示词加一句附件语义说明（"用户消息中的 `<file path=…>` 块是用户附上的文件内容，路径相对 workspace"），防模型把块当工具输出 |

## 5. 详细设计（接口草案）

```cpp
// include/mini_agent/file.hpp（或并入 image.hpp，实现期定；倾向独立头，附件家族聚合后更名 attachments.hpp）
inline constexpr std::size_t kMaxFileBytes = 64u * 1024u;      // Q2
inline constexpr std::size_t kMaxFilesPerTurn = 8u;            // Q2
inline constexpr std::size_t kMaxFileTurnBytes = 256u * 1024u; // Q2

struct FileAttachment {
    std::string display_path;
    bool is_image = false;      // 嗅探分流结果
    std::string text;           // kind=text：已按预算截断
    std::size_t truncated_bytes = 0;
    mini_agent::ImageAttachment image; // kind=image：026 加载产物直通
};

// 单文件加载+分流（workspace 边界、嗅探、UTF-8 fail-closed、截断）。
std::optional<FileAttachment> load_file_attachment(const std::filesystem::path& root,
                                                   std::string_view raw, std::string* error);
// 回合级批量门禁（数量/总量/全部问题列表，026 同纪律）。
std::optional<std::vector<FileAttachment>>
load_file_attachments(const std::filesystem::path& root, const std::vector<std::string>& paths,
                      std::size_t max_files = kMaxFilesPerTurn, std::string* error = nullptr);
// 正文块组装（含 truncated 告知行）+ 图片并入 attach_images。
void attach_files(Message* message, std::vector<FileAttachment> attachments);
```

`TurnOptions` 增 `std::vector<FileAttachment> files`（或展开为 texts+images 两路，实现期择一，倾向展开以复用 images 向量不动 attach_images 语义）。

## 6. 异常与安全

- 边界：`resolve_within_workspace` 全复用（`..`/绝对越界/symlink 逃逸拒）；读取 cap+1 即停（不缓冲超预算）。
- UTF-8：校验失败拒绝而非替换（拒绝是可恢复的用户动作：`iconv`/重存；静默替换则污染模型所见）。
- 附件内容是**用户主动提供的数据**，但仍按不可信内容对待：正文块不解释执行；日志只记路径/字节/状态（红线不变），附件正文不入日志；导出/屏显与正文同源，无额外泄漏面。
- 无新网络/权限面；027 M2 交互：文本附件不受降级 flag 影响（本就不是 image part）。

## 7. 兼容性与发布

- 旧 session/旧二进制完全无感（无 schema 变化，正文即文本）。
- 回滚 = 移除代码，无迁移残留。
- 可观测性：`files` 日志事件（count/bytes/truncated，仅元数据）。

## 8. 验证（计划，非结果）

| 验收项 | 测试位置 | 命令 | 预期 |
| --- | --- | --- | --- |
| 分流矩阵（图片→026 通道、文本→内联、二进制/坏 UTF-8→拒绝、空文件→跳过） | agent_test 新组 `test_file_attachments`（fixture 目录，同 026 布局） | `python3 scripts/cpp_check.py --preset linux-gcc-debug` | 全断言 |
| 截断：65 KiB 文件出块 ≤64 KiB 且含 truncated 行 | 同上 | 同上 | 全断言 |
| 正文块顺序/多文件/与 `--image` 混用 | 同上 + `chat_to_json` 字节钩子扩展 | 同上 | 文本-only 与附件消息形状断言 |
| 预算：>8 文件或 >256 KiB 整批拒绝并列出全部问题 | 同上 | 同上 | 全断言 |
| CLI E2E：`ask --file note.md` mock 回显含 `<file path=` | pty CLI 冒烟新增段 | `python3 tests/pty_cli_smoke.py` | ALL PASS |
| TUI E2E：`/file` 暂存/发送/失败归还/`clear`、Tab 补全 | pty TUI 冒烟新增段 | `python3 tests/pty_tui_smoke.py` | 全断言（含 80 列文案断言，026 教训） |
| 回归：026/027 全部既有断言、四 preset、tidy+ASan、strict-project | 既有 | 既有 | 无回归 |

## 9. 风险与已知限制

- 大附件挤占上下文由预算硬顶 + truncation 告知兜底；"模型对 `<file>` 块的服从度"未经本仓库真实网关实测（pi/Codewhale 先例为证据，非保证）。
- 无行号/切片：需要定位阅读仍是 `read_file` 的领域，本通道定位是"整体喂一份小文件"。
- UTF-8-only 假设对 GBK 等旧编码是拒绝而非转码（无依赖做转码不可靠）。

## 10. 待批复问题

- **Q1 `@path`（已批复 2026-12-29）**：正文内就地引用**不做**；CLI 独立 token 的 `@PATH` 前缀**采纳**（= `--file`，内容嗅探分流）。见 §2 非目标与 §4.4。
- **Q2 预算数值**：64 KiB/文件、8 文件、256 KiB/回合为 AI 默认，需批复（与 read_limit_bytes 联动）。
- **Q3 空文件**：跳过（pi 行为，本草案采纳）还是报错？
- **Q4 TUI 命令名**：`/file`（本草案）还是把 `/image`+`/file` 合并为 `/attach <path>` 自动分流（更少命令、但破坏既有 /image 肌肉记忆与冒烟断言）？

## 最终核对
- [x] 与 026/027/ADR 007 决策一致，无静默冲突。
- [x] 零新依赖、零 schema 变化、零 Provider 改动（本设计的核心卖点）。
- [x] §8 全部为计划，无"已执行"表述。
- [ ] 待批复后进入实现（Q1–Q4）。
