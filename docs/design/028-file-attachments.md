# mini-agent 技术方案 028：文件附件（text inlining，`--file` / `/attach`）

## 文档状态
- 状态：**已实现**（2026-12-31 M1–M4 落地：`file.hpp`/`file.cpp` 核心 + `TurnOptions::file_blocks` 接线 + CLI `--file`/`@PATH` + TUI `/attach`（`/image` 隐藏别名）。四 preset + tidy + ASan + agent_test（`test_file_attachments`）+ CLI/TUI pty 冒烟全绿，验证见 §8；偏差 D1–D4 见 §9。待人工评审）。
- 关联任务：维护者 2026-12-29 提出"接下来考虑如何实现文件附件"；承接 [026](026-image-input.md)（图片附件通道）与 [file-attachment-survey](../references/file-attachment-survey.md) §6 输入 2（pi 式 `@file` 文本内联，列为零依赖可落地项）。
- 核对日期与代码修订：2026-12-29，基于 dev `67fdeff`。
- 人工评审记录：维护者 2026-12-29 批复 Q1（`@PATH` 采纳、正文内就地引用不做）；2026-12-30 批复 Q2（预算默认全部接受）、Q3（空文件**跳过**）、Q4（合并 `/attach`，`/image` 保留为隐藏别名）、Q5（截断读取用 **stat + seek 补尾**）。逐项记录见 §10，非逐条书面评审。
- 上游决策：[026 §2/§4](026-image-input.md)（图片走多模态 parts、存储 vendor-neutral）、[ADR 007](../decisions/007-file-tools-workspace.md)（workspace 软边界复用）、[008 §5.2](008-mcp-tools.md)（stdout 管道契约、Provider 层 wire 映射纪律）。

## 1. 背景与目标

现状：把文件内容给模型只有三条间接路——①模型自选 `read_file`（需工具档+审批）；②用户手工粘贴/stdin 灌入；③`--image` 仅覆盖图片。缺一条**用户显式、一次性、无需工具审批**的文件附件通道（调研 §0.5：六家中无一家走"非图多模态附件"，pi 用 `@file` 把文本文件直接展开进提示词，是被验证的零依赖形态）。

目标：`ask --file PATH`（可重复）与 TUI `/attach <path>`（Q4 批复：与 `/image` 合并），按内容嗅探分流：

- **图片** → 转入 026 既有通道（`ImagePart`，无新逻辑）；
- **文本**（合法 UTF-8）→ 以 `<file path="…">…</file>` 块**内联进消息正文**；
- 其他二进制 → fail-closed 拒绝并给定向提示。

成功标准：

1. 文本附件零 wire 变化（content 仍是 string）、零 schema 变化、零 Provider 改动——旧二进制读新 session 完全无感。
2. 大小/数量预算显式，截断**告知模型**（不留静默洞，007 §5.5 fail-closed 精神）。
3. 非法 UTF-8 不进请求体（`nlohmann::dump()` 对无效序列抛异常，会在回合深处炸）。
4. 与 `--image`/`/image`、`prune_images`、`/compact`、`looks_binary` 无行为冲突，全部既有回归钩子不破。

## 2. 范围与非目标

范围内：`load_file_attachment` 纯函数（嗅探分流 + UTF-8 校验 + 预算 + 截断标记）、`build_file_block` 文本块组装、CLI `--file`、TUI `/attach` 暂存（`/image` 转为其隐藏别名，见 §4.4）、`FileAttachment` 与 `TurnOptions` 接线、单测 + mock/pty E2E。

非目标（明确不做）：

- **PDF/Office 原生附件**：无跨网关公共子集（026 §2 同判定；Claude Code 的 documents 通道是 Anthropic 私有）。转文本（`pdftotext`）后走本通道，或维持"路径 + read_file"。
- **正文内就地引用（`@path` 混在句子中间展开）**：维护者 2026-12-29 定夺不做"一条消息内嵌文件"——附件语义保持两段式（先暂存、后随消息发送），正文永远不含展开块。`@file` 形态仅作为**独立参数 token**存在（见 §4.4 CLI `@PATH`，pi 同形态），不是正文语法。
- 目录递归附件、glob 展开、行号切片参数（`file:10-40` 语法）：后置。
- 新 session/存储格式：内联即正文，刻意零格式变化（对比图片才需要 schema 3）。
- 工具结果带文件：Tool content 契约不变（026 §2）。

## 3. 约束与参考资料

- 零新依赖：嗅探用现成 `sniff_image_media_type` + `looks_binary` 语义；UTF-8 校验自写线性扫描（确定性 + 可单测，不引入库）。
- 预算锚点：单文件 **64 KiB**（= `FileToolsConfig::read_limit_bytes` 同值，两条"给模型看文件"路径口径一致）；每回合 ≤8 个文本文件、内联合计 ≤256 KiB；字节预算基于实测：256 KiB ≈ 65k token 级，仍在 128k 窗口模型的可对话范围内，且远离 session 10 MiB 上限。数值已由 Q2 批复（2026-12-30）。
- 截断纪律：超限**不拒**而是 head+tail 截断，块内留 `[... truncated: N bytes omitted ...]` 并追加提示行"use read_file for the full file"（调研 §5 CC 教训：静默丢弃 = 模型坚称没收到）。读取实现方式见 §4.3 与 §10 Q5（已批复：stat + seek 补尾）。
- 参考：survey §3（pi file-processor：`<file name=…>` 模板、空文件跳过、图片/文本分流）、§2（opencode 三态 URI——本期无远程故不适用）、§4（Codewhale 入口预算分层思想）。

## 4. 方案与关键取舍

### 4.1 备选与否决

- **方案 A（选定）文本内联**：正文=字符串 ⇒ wire/存储/序列化/导出/上下文估算**全部零改动**（026 的最大成本项——side field、schema 3、prune、save-cap——一条都不需要重走）。截断告知即可；模型把 `<file>` 块当引用材料是 pi/Codewhale 实测过的提示词形态。缺点：大文件挤占上下文由预算硬顶；无行号（read_file 的领域）。
- 方案 B opencode 式 file part（blob store + 服务端读取）：需引入 blob 存储与 URI 分类，违背最小改动；对本地 CLI 无收益。否决。
- 方案 C 不做（维持路径+工具）：`--tools off` 的一次性 `ask` 与脚本场景无解；用户上轮问"文件附件给 LLM"本身证明需求存在。否决，但保留 read_file 为主路径的定位（本通道是"显式、免审批、一次性"）。

### 4.2 分流与校验顺序（`load_file_attachment`）

```
resolve_within_workspace → 常规文件 → file_size + 限长读取（head ≤cap，超限 seek 补尾，见 §4.3/Q5；
                                     stat 失败或不合用 → 退化 head-only，内存仍 ≤cap）
  → 图片魔数命中? → 是：转 encode_image_bytes，产出 kind=image（026 全套预算随后生效）
  → 否：NUL/控制字节? → 是：拒绝 "binary file; use read_file/run_bash"
  → UTF-8 校验失败? → 拒绝 "not valid UTF-8; convert first"（不 lossy 猜测）
  → 实际读到 0 字节 → 跳过（不产块、不占预算；批复 2026-12-30）
  → 文本：产出 kind=text{display_path, bytes(≤64KiB), truncated_bytes}
```

- UTF-8 校验**必须在入队前**完成：`dump()` 异常会发生在回合深处、表现为难归因的回合失败（027 §9 同类"失败位置决定设计"考量）。
- 空文件（**已批复 2026-12-30：跳过**）：与 pi 一致——附件语义是"给模型看内容"，空内容无信息且用户知道自己附了什么。判据是**实际读到 0 字节**而非 `file_size()==0`：`/proc/self/status` 类 regular file 会 stat 报 0 而读出内容，信 stat 就丢附件（§4.2 流程图同步修订）。跳过不等于静默：stderr 摘要行仍回显 `[file] path · empty · skipped`（§4.4），`/attach` 在 TUI 历史区同样回显一行，理由同 §3 截断纪律（用户须能从入口判断附件是否真的进了消息）。被跳过的文件不计入 §5 的批量门禁（数量与总量均以实际产出的附件计）。

### 4.3 正文块形态（`build_file_block`）

```
<file path="src/core/image.cpp">
…content（≤64 KiB）…
[... truncated: 41200 bytes omitted · use read_file for the full file ...]
</file>
```

- 属性只带 workspace 相对路径（display_path），不带 size/行数——正文本身可数，减少与内容漂移的元数据。
- 截断读取（**Q5 已批复 2026-12-30：方案①stat + seek 补尾**）：`file_size` 拿总大小 → 顺序读 head 至 `cap` 字节 → 超限则 `seekg(total - tail_half)` 读回真实尾部。内存上界 `kMaxFileBytes`（不违反 026"never buffers more than the limit"），`N = total - (head + tail)` 是准确值。§4.2 已限定 regular file，seek 必可用。
  - **退化路径**：`file_size()` 失败，或 seek 后实读字节 < 预期（stat 与读之间文件被截短）→ 回落 **head-only**，marker 改为不含 omitted 数字的 `[... truncated · use read_file for the full file ...]`，**不报错**。附件是用户主动动作，"截得糙一点"远好于"这回合发不出去"。
  - **UTF-8 边界**：head 切断点须回退、tail 起点须前进到 codepoint 边界（复用 `utf8_next`/`md_geometry` 解码器）。否则截断本身造出残帧，`dump()` 在回合深处抛异常——正是 §4.2 要避免的失败位置。
  - **marker 有意异于 `cap_tool_output`**：008 §5.2 钉扎 `\n[... output truncated ...]\n`（`run_bash` 的 `BoundedOutputSink` 特意 byte-identical）。本节 marker 要携带 omitted 字节数与 read_file 指引，**是第三种形态**，不复用 `cap_tool_output` 也不与其对齐；此为有意偏离，非漂移，实现期在代码注释里点名本节。
- 空文件被跳过后不会产生空块。
- 多个块按参数顺序追加在用户文字之后（`--file` 顺序即出现顺序）；`attach_images` 的 `[image]` 摘要行机制不受影响（图片仍走 side field，不进正文块）。
- 回合级组装点唯一（新 `attach_files(Message*, blocks, image_attachments)` 或并入现有 attach 流程，实现期定），CLI/TUI 共享，遵守 026"一处构建不许漂移"纪律。

### 4.4 入口与生命周期

- CLI：`ask --file PATH`（可重复、`=`写法同 `--image`）；`--file` 与 `--image` 可混用，各自预算独立计数；加载时机与 `--image` 同（`--cwd` 生效后、网络前）；stderr 回显摘要行（`[file] path · text · 42 KiB (truncated)`），stdout 管道契约不变。
- **CLI `@PATH` 位置参数（维护者 2026-12-29 采纳，pi 同形态）**：`ask` 的位置参数扫描中，**整 token 以 `@` 开头**者按附件处理——`@x.md` 等价 `--file x.md`，`@` 前缀本身不再区分类型（图片/文本由内容嗅探分流，与 `--file` 同一 `load_file_attachment` 规则），其余位置参数照旧组成问题文本。`mini-agent ask @a.md @shot.png "看这两个"` 即一行完成。歧义边界：仅识别**独立 token 的前导 `@`**，不解析问题文本内部的 `@`（`user@example.com`、`@TODO` 出现在句子中一律是文字）；`@-` 与孤立 `@` 视为非法并报错。stdin 模式（`ask -`）不启用 `@` 扫描（正文来自管道）。
- TUI（**Q4 已批复 2026-12-30：合并为 `/attach <path>`，内容嗅探自动分流；`/image` 保留为隐藏别名**）：
  - `/attach <path>` = 新入口，走 §4.2 `load_file_attachment` 全套分流（图片进 026 通道、文本进内联）；`/attach clear` 清空暂存；无参 `/attach` 列已暂存清单（沿用 [tui_slash.hpp](../../src/tui/tui_slash.hpp) 现 `/image` 无参行为的形态）。暂存到下一条消息、回合消耗、失败/中断归还（026 D2 对文本附件同样成立）、会话切换清空——生命周期规则与原 `/image` 完全同构，只是载荷多了 kind=text。
  - `/image <path>` **继续可用但不进 kCommands/`/help`**（隐藏别名，Tab 不补全）：语义收敛为 `/attach` 的图片分支——命中非图片内容时给定向提示"这不是图片，/attach 可直接附文本"，而不是像旧行为那样报"not a supported image"就完事。这样既保住 026/027 既有 pty 冒烟断言（`tests/pty_tui_smoke.py` 28 处 `/image` 断言原样通过，含 027 M2 降级 route 文案），又给用户一条不会失效的旧肌肉记忆。
  - 用户可见文案改写点：`src/core/image.cpp`、`src/tui/tui.cpp` 的 `/image clear` 提示串改为 `/attach clear`（别名不影响断言中"`clear` 有效"的部分，但断言原文需同步；实现期逐条核对，不做全局 sed）。
  - 注册 `/attach` 进 kCommands（Tab 补全）+ `/help` 行。TUI 输入行**不做** `@` 前缀（保持"正文即字面"心智；快速引用走侧栏 `i` 插入路径 + `/attach`）。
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
inline constexpr std::size_t kMaxFileBytes = 64u * 1024u;      // Q2 已批复（= read_limit_bytes）
inline constexpr std::size_t kMaxFilesPerTurn = 8u;            // Q2 已批复（图片档仍 4，有意放宽）
inline constexpr std::size_t kMaxFileTurnBytes = 256u * 1024u; // Q2 已批复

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

- 边界：`resolve_within_workspace` 全复用（`..`/绝对越界/symlink 逃逸拒）；读取内存上界 = `kMaxFileBytes`（head 顺序读 + seek 补尾，见 §4.3 Q5，任何路径都不整文件入内存）。
- UTF-8：校验失败拒绝而非替换（拒绝是可恢复的用户动作：`iconv`/重存；静默替换则污染模型所见）。
- 附件内容是**用户主动提供的数据**，但仍按不可信内容对待：正文块不解释执行；日志只记路径/字节/状态（红线不变），附件正文不入日志；导出/屏显与正文同源，无额外泄漏面。
- 无新网络/权限面；027 M2 交互：文本附件不受降级 flag 影响（本就不是 image part）。

## 7. 兼容性与发布

- 旧 session/旧二进制完全无感（无 schema 变化，正文即文本）。
- 回滚 = 移除代码，无迁移残留。
- 可观测性：`files` 日志事件（count/bytes/truncated，仅元数据）。

## 8. 验证（2026-12-31 实测结果）

| 验收项 | 测试位置 | 命令 | 结果 |
| --- | --- | --- | --- |
| 分流矩阵（图片→026 通道、文本→内联、二进制/坏 UTF-8→拒绝、空文件→跳过） | agent_test `test_file_attachments`（新增 64 check，fixture 目录同 026 布局） | `python3 scripts/cpp_check.py --preset linux-gcc-debug` | ✅ `all agent checks passed` |
| 截断：超 64 KiB 文件出块 ≤64 KiB、含 omitted 计数、seek 补真尾部；跨边界多字节字符不切残帧 | 同上 | 同上 | ✅ 含 `utf8cut` 断言：截断后仍 `is_valid_utf8` |
| 正文块顺序/图片先于文本块/`<file>` 包裹/summary 不泄正文 | 同上 + `preview_chat_request_body` 钩子 | 同上 | ✅ 块在 string content 内、无 images/image_url 字段 |
| 预算：>8 文件整批拒绝并列出全部问题；空文件经 `skipped_empty` 回显；`file_stage_fits` 单张门禁 | 同上 | 同上 | ✅ 全断言 |
| CLI E2E：`ask --file`、`@PATH`、图片分流、空跳过、二进制拒、`@-` 拒、9 文件拒、stdout 管道契约 | pty CLI 冒烟 4c 段（新增 11 断言） | `python3 tests/pty_cli_smoke.py` | ✅ 58 PASS / 0 FAIL |
| TUI E2E：`/attach` 暂存/越界拒/`clear`/发送上 wire/失败归还/正文不屏显/Tab 补全 `/attach` | pty TUI 冒烟新增段（15 断言） | `python3 tests/pty_tui_smoke.py` | ✅ 全断言（80 列） |
| `/image` 隐藏别名回归：28 处既有 `/image` 断言不破 + 文本文件定向提示指向 `/attach` | 既有段 + 文案同步 | `python3 tests/pty_tui_smoke.py` | ✅ 全通过（026/027 无回归） |
| 回归：四 preset + tidy + ASan | 既有 | `scripts/cpp_check.py`（gcc/clang × debug/release，`--tidy`/`--sanitizers`） | ✅ 四 preset 各 3/3、tidy 新代码零新诊断、ASan 通过 |

已验证：本改动使 `python3 scripts/check.py --strict-project` 通过（EXIT 0，全部配置项 PASS）。注：仓库当前存在**与本任务无关的预存未跟踪文件** `tests/resources/`（12-27 前后由其他会话产生，非本设计产物），其内 markdown 链接指向不存在的 `src/app.hpp`，会让 strict 链接检查报错——把该目录暂移后 strict 全绿，证明与本改动无关。真实网关"模型对 `<file>` 块的服从度"仍未实测（见 §9）。

## 9. 风险、已知限制与实现偏差

### 风险 / 限制
- 大附件挤占上下文由预算硬顶 + truncation 告知兜底；"模型对 `<file>` 块的服从度"未经本仓库真实网关实测（pi/Codewhale 先例为证据，非保证）。
- 无行号/切片：需要定位阅读仍是 `read_file` 的领域，本通道定位是"整体喂一份小文件"。
- UTF-8-only 假设对 GBK 等旧编码是拒绝而非转码（无依赖做转码不可靠）。

### 实现偏差（相对 §4/§5 草案）
- **D1 接线取"展开两路"而非 `TurnOptions::files`**：§5 给了"新增 `TurnOptions::files`（FileAttachment 列表）"与"展开成 texts+images 两路"两种形态并倾向后者。实现取展开：`TurnOptions` 只加 `std::vector<std::string> file_blocks`（预算好的 `<file>` 块字符串），图片仍走既有 `TurnOptions::images`。理由：`run_turn` 无需认识 `FileAttachment`（零头文件耦合），图片 prune 语义原样复用；`split_file_attachments` 是"FileAttachment → wire-bound 材料"的唯一出口，CLI/TUI 共用。
- **D2 分流在加载器内部完成，非入口**：`load_file_attachment` 直接对图片魔数命中者调 026 `load_image_attachment`（读 cap+1 探测头部，魔数在头 16 字节），产出 `FileAttachment{is_image=true, image=…}`；故 `--file`/`@PATH` 也自动获得图片→026 分流，与 `--image` 一致。CLI 再对分流出的图片补 `image_stage_fits`（026 张数/总量门禁），确保 `--file` 塞图不吃穿 026 预算。
- **D3 `load_file_attachments` 的 `max_files` 语义 = 位置 token 总数**：空文件"跳过"不占名额但 `@`/`--file` 计数以**输入路径数**为准（`paths.size() > max_files` 先拒），与草案"数量以实际产出计"字面略异——选输入计数更贴近"用户指向了几个附件"的直觉，且 fail-fast。空文件经新增出参 `skipped_empty` 回显（Q3 非静默）。
- **D4 CLI 允许多位置参数组成问题**：原 `ask` 仅接受单个位置参数当问题；`@a.md 真实问题` 天然产生两个非 `@` token，故把"多个非附件位置参数以空格拼成问题"纳入（单 `-` 仍走 stdin）。不改变 `--` 前缀标志解析，`@` 仅在独立 token 前导生效。

## 10. 批复结论（Q1–Q5 全部关闭）

- **Q1 `@path`（已批复 2026-12-29）**：正文内就地引用**不做**；CLI 独立 token 的 `@PATH` 前缀**采纳**（= `--file`，内容嗅探分流）。见 §2 非目标与 §4.4。
- **Q2 预算数值（已批复 2026-12-30：全部接受）**：64 KiB/文件、8 文件/回合、256 KiB/回合。单文件 64 KiB 与 `FileToolsConfig::read_limit_bytes` 同值（两条"给模型看文件"路径口径一致）。文件数 **8** 高于图片档 `kMaxImagesPerTurn = 4`——维护者确认这是有意放宽：文本附件按 64 KiB 封顶，实际总量由 256 KiB 硬顶约束，与图片"每张可达 4 MiB"的量级不可直接类比。数值仍属存储协议级常量，不开放配置（同 026 §4 对字节常量的处置）。
- **Q3 空文件（已批复 2026-12-30：跳过）**：不报错、不占预算；入口回显一行 `empty · skipped` 保证可观测。判据修正为"实际读到 0 字节"，不用 `file_size()==0`（伪文件会 stat 报 0）。落点见 §4.2 流程与说明。
- **Q4 TUI 命令名（已批复 2026-12-30：合并 `/attach` + `/image` 留作隐藏别名）**：`/attach <path>` 内容嗅探自动分流，`/image` 不进 kCommands/`/help` 但继续工作。选此而非"彻底移除 `/image`"的理由：`tests/pty_tui_smoke.py` 有 28 处 `/image` 断言承载 026/027 回归（含 auto-attach、027 M2 降级 route 文案），保留别名可让这些断言原样有效，同时命令表只暴露一个入口。落点见 §4.4。
- **Q5 截断读取方式（AI 复核提出，已批复 2026-12-30：方案①）**：原稿"cap+1 即停"与"head+tail 截断"互斥——只读前 64 KiB 既拿不到真实尾部，也算不出 marker 里的 omitted 字节数。采纳 **stat + seek 补尾**（内存上界 = `kMaxFileBytes`，N 准确），并明确退化路径（stat 失败/seek 读不足 → head-only 且 marker 不含 N，不报错）与 UTF-8 边界回退要求。否决③"复用 `cap_tool_output`"：需整文件入内存（workspace 内大日志会让一次附件吃掉数百 MB），且其 marker 被 008 §5.2 与 `BoundedOutputSink` 逐字节钉扎，另立第三种文案不该挤进同一函数。落点见 §4.3。

## 最终核对
- [x] 与 026/027/ADR 007 决策一致，无静默冲突。
- [x] 零新依赖、零 schema 变化、零 Provider 改动（本设计的核心卖点）——已由测试钉扎：文本附件会话不 bump schema、请求体无 images/image_url 字段。
- [x] Q1–Q5 全部批复关闭（2026-12-30），已实现（2026-12-31）。
- [x] `/image` → `/attach` 用户可见文案逐条核对（未全局替换）：`/image` 保留图片语义与既有错误串，仅在"非图片"分支追加 `/attach` 指引；28 处 pty `/image` 断言原样通过。
- [x] §8 已改为实测结果；§9 记录实现偏差 D1–D4。
- [ ] 待人工评审（AI 交付，design-first）；真实网关对 `<file>` 块的服从度未实测。
