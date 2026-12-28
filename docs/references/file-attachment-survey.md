# 文件/图片附件机制调研（Codex、opencode、Pi、Codewhale、Zed、Claude Code）

> 调研日期：2026-12-29。方法：**本机 checkout 源码实读**（claude-code 为文档层：仓库仅 CHANGELOG/README，无实现源码，标注见 §7）。目的：为 mini-agent 026（图片输入）与"文件附件给 LLM"的后续设计提供横向事实。
> 被调研修订：codex `cfbdbdcc4a`、opencode `d432a06b9c`、pi `d5c6ac060b`、Codewhale `431c4c6c3`、zed `703b5ac3f4`、claude-code `83819c4`（CHANGELOG 层）。
> 许可证与借鉴边界见 [coding-agents.md](coding-agents.md)（codex=Apache-2.0、pi/opencode/Codewhale=MIT、Zed=GPL 系——**只取模式不取代码**；本调研全部结论为行为/常量层描述）。未运行被调研项目，动态行为以源码静态阅读为准。
> 行号证据为当日 checkout 实测；引用前按当时版本复核。

## 0. 结论速览

1. **六家全部把图片规范化为"中性 data/base64 表示 + Provider 层投影"**——与 mini-agent 026 的 `ImagePart` 纪律同构（Codewhale 模块注释原话："There is exactly one internal representation"，image_attach.rs:28-32）。
2. **格式白名单 = Anthropic 接受集**（png/jpeg/gif/webp）是跨项目共识，理由一致："在入口用可读消息拒绝，好过让 BMP 漂到 provider 侧变 400"（Codewhale image_attach.rs:38-43）。
3. **主流做法是 resize 而非拒绝**：五家有降采样路径（Codex 2048/6000px 按 detail、opencode/pi 2000px、Codewhale 超限重编码、Zed 走 provider 端），且**告知模型被 resized**（Codex `ImageResizeNotice` 折进上下文）。mini-agent 目前"超限即拒"是全场最保守的一家。
4. **vision 能力门禁几乎都做在"每个出站请求"而不是"构建消息时"**（Codewhale 两阶段设计、opencode `unsupportedParts`、Zed `supports_images()`）。三家对不支持的模型**替换为告知文本、保留历史中的图片**——切回 vision 模型后图还在。mini-agent 026 无门禁（D5 记录），本调研给出可无依赖落地的模式（§5.2）。
5. **非图片文件没有一家走"多模态附件"**：opencode/pi 用 @mention/`@file` 把文本文件**展开为提示词文本**（pi：`<file name="…">\ncontent\n</file>`，file-processor.ts:77-80），PDF 靠 provider 原生文档通道或转文本。mini-agent 的"路径 + 工具读取"与 pi 的"文本内联"是仅有的两条零依赖路线，且可叠加。
6. **历史里的图片生命周期三家有预算**：opencode 25 MiB 触发→裁回 15 MiB（滞后设计为保 provider prompt cache 前缀，model-request.ts:225-252 注释）；Codex 用 sha1 摘要重放保证同图同 prepared URL（同样为 cache 前缀稳定）；Zed 按 token 预算截断时"保得下的图留下"（thread.rs 测试名即结论）。mini-agent 的 keep_turns+6 MiB 窗口与 opencode 思路同族，但**没有 cache 稳定性设计**（裁剪改变前缀）。

## 1. OpenAI Codex CLI（codex-rs）

**入口**：`codex --image/-i FILE[,FILE…]`（cli/src/main.rs:297-299，`num_args=1..`）；TUI 剪贴板粘贴（tui/src/clipboard_paste.rs，chatwidget.rs:679 `pending_image_paste`）。

**消息模型**（protocol/src/user_input.rs:33-45）：`UserInput::Image{ImageReference, detail}`（URL/data 直传）与 `LocalImage{path, detail}`（本地路径附件）并列；`detail: auto|high|original|low`。`low` 被显式不支持：`UNSUPPORTED_LOW_DETAIL_PLACEHOLDER`（core/src/image_preparation.rs:46）。

**处理管线**（core/src/image_preparation.rs）：
- 仅接受 data URL，远程 URL 直接占位文本拒绝（`REMOTE_IMAGE_URL_PLACEHOLDER`，:47、resize_image 首行 :535）。
- 失败面全部**折叠为占位文本**而非静默丢弃：处理失败/超限各有独立文案（:42-46）。
- **resize 会告知模型**：`ImageResizeNotice`（context/image_resize_notice.rs）把"原尺寸→新尺寸"折进上下文。

**像素/字节预算**（utils/image/src/lib.rs）：
- `MAX_DIMENSION=2048`（通用 ResizeToFit，:28/:424）；
- detail 分档：**HIGH_DETAIL = 2048px / 2500 patches**，**ORIGINAL_DETAIL = 6000px / 10000 patches**（:94-103），patch=32px 图块（`PROMPT_IMAGE_PATCH_SIZE`，:27）——**以计费图块数作预算单位**，比纯字节上限更贴近 token 成本；
- 输入 sanity 上限 1 GiB（:33，注释言明"防病态输入，不是协议要求"）；`MAX_SANITIZED_IMAGE_BYTES=79 MiB`（:36，"输入输出同一预算，保证保存的图 replay 装得下"）；解码缓存 64 MiB LRU（:37）。
- 解压炸弹防护：`MAX_DECODED_PIXELS=10_240_000`（sanitizer.rs:23）+ SafeImageDecoder feature（Legacy/Sanitizer 双解码器，image_preparation.rs:75-81）——**把"解码器即攻击面"当安全问题建模**（呼应 CHANGELOG 里损坏 PNG 事故，§7）。

**历史与重放**（image_preparation.rs:120、:273-292、:516-523）：rollout 里图片以 `data:application/octet-stream;base64,` 前缀存**原始负载** + `prepared_url_digest(sha1)`；重放按摘要命中当次 prepared 形态——保证跨版本重放生成**逐字节一致**的 URL，不破坏 provider prompt cache。`MAX_IMAGE_CACHE_BYTES` 的编码缓存同理（sha1 键，utils/image/lib.rs 头部注释）。

**工具结果可以带图**：`FunctionCallOutputContentItem::InputImage`（protocol/src/models.rs:2282）+ 模型侧 `view_image` 工具（core/src/tools/handlers/view_image.rs）——OpenAI Responses 线的工具输出图是**已验证形状**（mini-agent 026 §2 把它列为未验证非目标，此调研可更新该事实）。

## 2. opencode

**入口**：TUI `@` mention（context file part，带 `mention` 字段，packages/core/src/session/prompt.ts:66-144）；图片走同一 file part（mime 判别）。

**归一化**（packages/core/src/image.ts）：默认 `autoResize=true, maxWidth/maxHeight=2000, maxBase64Bytes=5 MiB`（:65-68）；photon（Rust→WASM worker，image/photon-*.ts）做 resize；超限且不可缩 → `SizeError`，消息自带实测宽/高/bytes 与配置上限（:21-34）——**报错即诊断**。

**请求侧两道闸**（packages/core/src/session/model-request.ts）：
- **能力闸** `unsupportedMedia`（:149-164）：mime→modality 映射后查 `model.capabilities.input`；不支持则整段替换为文本 `"ERROR: Cannot read "…" (this model does not support image input). Inform the user."`——**历史不动，仅本次请求降级**，且指令模型转告用户；xai 特例走 per-mime 白名单（:159）。
- **字节预算** `boundImages`（:225-252）：全请求图片 base64 合计 **25 MiB 触发、裁回 15 MiB 目标**，最旧先替换为 `IMAGE_REMOVED` 文本。注释直说滞后设计动机：*"A new image then moves the cut only every (trigger − target) bytes … the replaced prefix, and with it the provider's prompt cache, stays the same between cuts"*——**裁剪点设计成 cache 前缀稳定的**，这是 mini-agent `prune_images` 没有考虑的维度（工具结果内的图同样计数，:230-233）。

**存储**（session/blob.ts）：历史存 **file ref（uri+hash）而非内联 base64**，blob 单独存放；blob 丢失时读回 `[media unavailable: name (mime)]` 文本（:48-52）——session 文件不被图片撑大（对比 mini-agent：base64 直接入 session JSON + 6 MiB 预算 + save 10 MiB 拒绝，026 D3）。

## 3. Pi

**入口（对 mini-agent 用户上一问直接相关）**：CLI 位置参数 `@file` 混合处理（packages/coding-agent/src/cli/file-processor.ts，文件头注释 "Process @file CLI arguments into text content and image attachments"）：
- 嗅探为图片 → `ImageContent{type:"image", data, mimeType}` 附件 + 正文追加 `<file name="绝对路径"></file>` 引用行（有处理提示则写明，如被 resize，:64-70）；
- **非图片 → 直接读文本内联**：`<file name="…">\n{content}\n</file>`（:77-80）；空文件跳过；读失败转文本错误。——即"文件附件"= 模板化提示词注入，零网关依赖。
- TUI 剪贴板粘贴图片（interactive-mode.ts:143 `readClipboardImage`，键位 `app.clipboard.pasteImage`，macOS 还能粘文件）。

**预算**（utils/image-resize-core.ts:30-39）：`maxWidth/maxHeight=2000, maxBytes=4.5 MiB(base64), jpegQuality=80`——注释明说 4.5 MiB 是"**留 Anthropic 5 MB 限额之下余量**"；缩不动 → `"[Image omitted: could not be resized below the inline image size limit.]"` 文本（image-process.ts:91）。非 PNG 先转码（`convertImageBytesToPng`，:55）并留 conversion hint 告知模型。

**token 计量**（packages/ai/src/utils/estimate.ts:16）：`ESTIMATED_IMAGE_CHARS=4800`，压缩预算同样用它（core/compaction/compaction.ts:276）——mini-agent `kImageTokenEstimate=1400` 的换算来源（4800 字符 ÷ ≈3.4 字符/token），两边常数应随网关账单复核（026 D5 已记）。

## 4. Codewhale

crates/engine/src/image_attach.rs 模块注释是完整的设计陈述，两点最关键：

- **两阶段分离**（:18-27）：`expand_attachment_blocks` 在**构建消息时**回答永久问题（存在？真图？够小？——答案"烧进历史"）；`strip_images_when_unsupported` 在**每个出站请求**回答偶发问题（"这条 route 现在能不能看图"）。理由原话：*"Routes change mid-session … answering that at build time would mean attaching a screenshot under a text-only model and losing it permanently, even after switching to a vision model. History keeps the image."*——mini-agent 若加门禁，这是正确切分。
- **provider 中性 + 三种线形投影**（:29-37）：内部只有 `ContentBlock::ImageUrl{data:…}`，Chat Completions/Responses/Anthropic 三个 builder 各自投影；格式白名单以 Anthropic 最严集为准（:38-43）。

**限额分层**：engine/history 每图 5 MiB（`MAX_IMAGE_BYTES`，:62-68，"取最严 provider 上限当共享上限，'CodeWhale 接受了'才跨 route 可迁移"）；**runtime/网络入口另设更严档**：4 MiB/图、10 图、总 5 MiB、请求体 8 MiB（crates/app-server-protocol/src/runtime.rs:35-38）——**信任边界不同，预算不同**。解压炸弹：8192px 边长、33.5 M 像素、64 MiB 解码分配三重 decode limits（:70-99）。工具结果图 `MAX_TOOL_RESULT_IMAGES=1`（:77）——不禁工具图，只限量。剪贴板复用像素上限（tui-clipboard/src/lib.rs:1284）。

## 5. Zed + Claude Code（补证）

### 5.1 Zed（agent crates）
- 能力位是一等数据：`model.supports_images()`（provider 侧 ollama `supports_vision`、llama_cpp `Modalities.vision`，crates/language_models/src/provider/*.rs）。
- **工具结果图**在不支持时被**逐 part 替换为占位文本**且保留伴随文本：`"[Tool responded with an image, but this model doesn't support images]"`（crates/agent/src/thread.rs:3947-3965）。
- 粘贴去重：剪贴板同时有 bitmap 与 image 文件时视为同图，只附一次；文件图仅在 `supports_images` 时附（crates/agent_ui/src/message_editor.rs:348-381）。
- 上下文截断感知图片：`test_truncate_keeps_fitting_images`（thread.rs:9502）——token 预算装得下的图不被文本截断误伤。

### 5.2 Claude Code（CHANGELOG 层，83819c4）
事故记录是免费的边界清单：
- 长会话里"附件图片/文件被新工具截图挤掉，且模型坚称用户没发过图"（Bedrock/Vertex/网关，L221）——历史淘汰必须留痕（mini-agent 026 的 `(dropped from context)` 标记同解）。
- 图片到达不支持 image 的模型后"**此后每条消息和 /compact 全部失败**"→ 改为"本次无图回答"（L83）——证明**构建时门禁的毒丸效应**，支持 Codewhale/请求时 strip 模式。
- 损坏 PNG 被读/粘贴触发 API 错误、"好图因身边有一张坏图被连带丢弃"（L84）——支持 Codex 的 sanitizer 解码器与逐图占位而非整组拒绝。
- `@`-mention 出于边界省略部分逃逸 symlink，需 allow 规则才能附（L154）——与 mini-agent ADR 007 workspace 边界同一关切。
- hooks `attachments` 暴露"随 prompt 发送的 images 和 documents，每张图带文件路径"（L537）——PDF 是文档通道，非图片通道。

## 6. 横向对照与 mini-agent 定位

| 维度 | Codex | opencode | Pi | Codewhale | Zed | CC(文档) | **mini-agent 026** |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 内部表示 | data URL+detail | media part+blob ref | ImageContent b64 | data URL 唯一 | Image part | — | `ImagePart` 中性 ✅ |
| 超限 | **resize**（px+patch 预算） | **resize** 2000px/5MiB | **resize+转码** 2000px/4.5MiB | 5MiB 拒(入口)+重编码 | provider 侧 | provider 侧 | **拒绝**（最保守） |
| 能力门禁 | detail 分档 | 请求时换告知文本 | resize 失败占位 | **请求时 strip，历史保图** | supports_images 占位 | 修成"无图回答" | **无**（D5） |
| 历史淘汰 | replay 摘要保 cache 前缀 | 25→15MiB 滞后保 cache 前缀 | 压缩计入 4800 字符 | 分层预算 | token 预算截断 | 挤掉不告知=事故 | keep_turns+6MiB，**无 cache 稳定性设计** |
| 非图文件 | — | @mention file part | **`@file` 文本内联 `<file>`** | — | @mention | documents 通道 | 路径+工具读取 |
| 工具结果图 | ✅（Responses） | ✅（tool-result file） | ✅（read 工具 resize） | 限 1 张 | ✅+占位 | ✅ | ❌ 非目标（事实可更新，§1） |
| 解码安全 | sanitizer+像素/分配炸弹上限 | wasm 隔离 | 转 PNG | 三重 decode limits | — | 坏 PNG 事故 | 魔数嗅探（无重编码，攻击面小）✅ |

**给后续设计的四条输入**（按依赖成本排序）：

1. **零依赖可做**：请求侧能力降级。models.dev 快照若无 modality 位，先用 provider 400 错误模式识别（015 已有溢出模式集的先例）——首轮撞"does not support image"后，**本会话后续请求 strip 图片并保留历史**（Codewhale 模式），错误文案学 opencode 指令模型"转告用户"。
2. **零依赖可做**：pi 式 `@file` 文本内联（CLI 参数或 `/file` 暂存），给"把文件附件给 LLM"补一条显式通道，边界沿用 ADR 007 + `looks_binary` 拒绝。
3. **中等成本**：`prune_images` 的裁剪点引入 opencode 式 trigger/target 滞后，换取 prompt cache 前缀稳定（网关计费差异可见）。
4. **需 ADR（违反零依赖默认）**：resize/转码需要像素库（image crate/photon 级），六家证明这是"大图不可用"痛点的唯一根治；若做，预算常数直接抄最严 provider（Anthropic 5 MiB/格式集）+ Codewhale 的"分层入口预算"。

## 7. 未验证与限制

- claude-code 无实现源码，全部为 CHANGELOG 文案推断；Zed/Codewhale 的行为未运行实测（静态阅读）。
- opencode/pi 本轮许可证未重核（沿用 coding-agents.md 结论）；Zed 为 GPL 系仓库，**仅描述行为模式，零代码参考**。
- Codex 的 patch 预算与 Responses API 计费耦合，迁移到 OpenAI 兼容网关的等效性未验证。
- models.dev api.json 是否携带 modality/vision 字段未核对（决定输入 1 的数据可得性）；mini-agent 当前快照只提取了窗口/输出两列。
