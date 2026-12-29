# mini-agent 技术方案 026：图片输入（vision attachments）

## 文档状态

- 状态：**已实现（含修订）**。初版实现 `c6d5852`（2026-12-28，dev 分支）；本文档与修订 D1–D4 为 2026-12-28 代码审查后补写并同日落地；D7 auto-attach 为 2026-12-29 维护者批准的交互补充（§4.5），§8 逐条以实际执行为准；待人工评审。
- 关联任务：维护者提出"让目前的 agent 支持图片输入"。
- 核对日期与代码修订：2026-12-28 初修（基于 dev `c6d5852`）；2026-12-29 复核并补充 §4.5/D7（基于 dev `5c3adc0`）。
- 上游决策：[ADR 007](../decisions/007-file-tools-workspace.md)（workspace 软边界，图片加载复用同一规则）、[ADR 008](../decisions/008-git-tool-policy.md)（提交自动化边界，不涉及本设计）、[008 §5.2](008-mcp-tools.md)（存储 vendor-neutral、Provider 负责 wire 映射——`ImagePart` 完全沿用该纪律）、[007 §5.5](007-agent-v1.md)（session 前向拒绝）、[015](015-context-compact.md)/[017](017-context-management.md)（上下文预算与压缩，图片计入估算）。
- 人工评审记录：无。

## 1. 背景与目标

模型侧此前只接受纯文本：用户手上有截图、图表、照片时无法让模型"看一眼"。目标是在**零新依赖、不改传输层**的前提下，让 CLI 与 TUI 都能把本地图片作为用户消息的一部分发给 OpenAI 兼容网关。

成功标准：

1. `ask --image PATH`（可重复）与 TUI `/image <path>` 能把 png/jpeg/gif/webp 附图随下一条消息送出；模型确实收到（mock E2E 断言 `image_url` 块数）。
2. 任何 accepted 的图片集合，其存储与请求体大小可预算：不产生"屏上承诺发送、提交时又静默丢弃"的状态（本文最核心的不变式，见 §4.3）。
3. session 文件与旧二进制的前后向兼容按 007 §5.5 fail-closed：图片历史升 `schema_version=3`，旧构建拒绝而非丢图。
4. 文本-only 会话的序列化、请求体、会话文件与 pre-026 **逐字节一致**（回归钩子）。

## 2. 范围与非目标

范围内：`ImagePart` 数据模型、base64/魔数嗅探纯函数、workspace 边界内的加载门禁、OpenAI `image_url` wire 映射、回合提交边界的历史裁剪（keep-turns + 字节预算）、`/context` 估算、CLI/TUI 双入口、`read_file` 对图片二进制给出定向提示。

范围外（明确不做）：

- **工具结果不返回图片**（`tools.hpp` 注释钉死）：Tool 消息在 OpenAI 线上必须 string content，数组 content 是被各网关验证不一致的形状（008 §9 R2 纪律）。需要图给模型看时走用户附件通道。〔2026-12-29 附件调研修正事实边界：Responses 线的工具输出图已有实现（Codex `FunctionCallOutputContentItem::InputImage`），但 mini-agent 走的 Chat Completions 兼容线上仍无公共子集，结论不变；详见 [file-attachment-survey](../references/file-attachment-survey.md) §1/§6〕
- 不做图片上传端点/URL 引用模式：只支持 base64 data URL 内联，这是所有主流兼容网关的公共子集。
- 不做 SVG：主流 vision 网关不接受（实现核对，2026-12-28）。
- 不做模型 vision 能力探测：仓库模型元数据（models.dev 快照）只有上下文窗/推理档，没有 modality 位；凭现有数据无法可靠拒绝非 vision 模型，误判成本高于收益。发错模型的后果是一条网关 400，由既有错误路径呈现。能力门禁留作后续设计输入（见 §9 D5）。（2026-12-29 就地标注：[027](027-vision-capability.md) M1 已为快照补 vision 三态列并落地 advisory 警告；接受门禁仍不做，本条取舍不变。）
- 不做图片缩放/转码：引入像素处理依赖与行为不确定性；4 MiB/张 + 4 张/turn + 4 MiB/turn 的预算直接用拒绝表达。

## 3. 数据模型与不变式

```
ImagePart { media_type; data_b64 }          // vendor-neutral，存储形态
Message.images: vector<ImagePart>           // 仅 User 消息可携带（加载时强制）
```

- `content` 保持 string 且是单一事实来源：`attach_images` 把摘要标记行（`[image] path · fmt · size`）镜像进正文，转录、`/context`、`/compact`、markdown 导出全部无需感知图片即保持正确；payload 永不进屏幕、导出或日志。
- 图片存在 ⇒ session `schema_version` 取 `max(…, 3)`（`kImageSchemaVersion`）；pre-026 构建读 v3 拒绝并提示升级（007 §5.5 前向拒绝）。
- **不变式（本文存在的理由）**：CLI/TUI 接受的回合图片，提交裁剪至少要活到下一回合——即"store gate never silently discloses what the UI just promised to send"。该不变式由 §4.3 的两级门禁共同保证，修订 D1 修复了它在 TUI 路径的破口。

## 4. 方案与关键取舍

### 4.1 入口与生命周期

- CLI：`ask --image PATH`（重复、`=` 两种写法），在 `--cwd` 解析后、任何网络动作前批量加载；任一失败整批拒绝并列出全部问题（partial attach 会让用户误信图已发送）。图片摘要行走 stderr，stdout 保持管道契约（008 §5.2）。无文字仅图合法（"look at this"）。
- TUI：`/image <path>` 暂存（staging）至下一条消息，`/image`（无参）列出，`/image clear` 清空；`start_turn` 消费暂存，回合提交后不再粘着。会话切换清空暂存（附件属于暂存它的那个会话）。
- 加载共用 `load_image_attachments`（数量/单张/总量三级门禁）与 `resolve_within_workspace`（ADR 007 软边界；魔数嗅探，文件名不作数——用户/模型可控的名字不是证据）。

### 4.2 提交边界裁剪（`prune_images`）

在 `run_turn` 提交点执行一次，live history 是唯一规则集（后续请求、session 文件、上下文读数全部继承该边界，不设第二套请求侧过滤）：

1. **keep_turns**（默认 3，`image_keep_turns`/`MINI_AGENT_IMAGE_KEEP_TURNS`，0=回合即弃）：仅最近 N 个 User 回合保留 payload——模型早看过旧图，每轮重发数 MB 正是撑爆窗口的行为（pi / Claude Code 同类先例）。
2. **byte_budget**（`kMaxImageSessionBytes`=6 MiB base64，常量、不可配）：窗口内最旧 payload 先丢，直到总量达标。选 6 MiB 是因为 `SessionStore::kMaxFileBytes`=10 MiB 的加载上限必须留足余量——超限 session 不可读，这是 ladder 存在的全部理由。

被裁 payload 在正文替换为 `(dropped from context)` 标记行：告知模型，绝不静默。TUI 回合尾注 `images_dropped`（transcript hint + turn 日志字段）。

### 4.3 门禁矩阵（修订 D1 的落点）

| 门禁 | CLI `--image` | TUI `/image`（逐次暂存） |
| --- | --- | --- |
| 张数 ≤4/turn | `load_image_attachments` | 暂存前计数 + `image_stage_fits` |
| 单张 ≤4 MiB | 同上 | 同上 |
| 回合总量 ≤4 MiB | 同上（一批可见） | **`image_stage_fits`（D1 新增）**：对 `pending_images + candidate` 重算总量 |
| 存储 ≤6 MiB base64 | `prune_images` 提交边界（共同兜底） | 同左 |

初版实现的洞：TUI 每次 `/image` 只把**单张**送进 `load_image_attachments`，批内累计恒为 1，回合总量门禁形同虚设——四张 3.7 MiB 全部 "[ok] staged"，发出 20.8 MB 请求体（实测），提交时又被字节预算静默裁掉三张，正面违反 §3 不变式。`image_stage_fits` 是纯函数（无 I/O），单测与 dispatcher 共用同一规则集。

### 4.4 wire 映射与兼容

Provider 把中性 side field 映射为 OpenAI 多模态 parts：`content` → `[{type:text},{type:image_url,url:data:…}]`，文本在前，随后擦除 `images` 字段。文本-only 消息不进该分支——请求体逐字节不变（回归钩子有测试钉死）。加载侧 fail-closed：非数组/缺字段/非字符串/空值/非法 base64 全部拒绝；**非 User 角色携带 images 亦拒绝**（修订 D2：写入路径保证只有 User 携带，手工编辑的文件不允许把数组 content 偷渡进 Tool/Assistant 消息——strict gateway 会 400 整个 session 回放）。

## 5. 配置与参数

| 面 | 键 | 默认 | 语义 |
| --- | --- | --- | --- |
| config.json | `image_keep_turns` | 3（默认不落盘） | 提交后保留 payload 的最近 User 回合数；0 合法（回合即弃）；负数/垃圾回落 |
| env | `MINI_AGENT_IMAGE_KEEP_TURNS` | — | 同上；非数字/超 6 位忽略；钳到 1024（超大=不按回合龄裁剪，字节预算仍兜底） |
| config.json | `image_auto_attach` | true（仅 false 落盘） | §4.5 auto-attach 开关；非布尔 fail-closed 拒绝加载 |
| 常量 | `kMaxImageBytes` 4 MiB / `kMaxImagesPerTurn` 4 / `kMaxImageTurnBytes` 4 MiB / `kMaxImageSessionBytes` 6 MiB / `kImageTokenEstimate` 1400 | — | 存储协议级数字，有意不开放配置：与 10 MiB 加载上限联动，改一个要同时核对另一处 |

### 4.5 auto-attach（2026-12-29 补充修订，维护者批准；2026-12-30 D8 升级为回合内注入）

**动机**：模型让用户"attach 那张图"后，用户要手打 `/image <path>` + 重写问题——交接提示把成本压回了用户。补充：文件工具因"图片仅用户附件"拒绝时，TUI 自动把**那张被拒绝的图**暂存给下一条消息。

**同意模型（红线，D8 后修订）**：自动化到"投递"，但**绝不写 composer、绝不替用户发起新回合**。两级形态：

- **D8（首选，`auto_attach_tool_images`）**：注入发生在**同一回合内**——loop 在工具拒绝处加载图片，于本轮全部 Tool 消息之后追加一条 synthetic User 消息（`[auto-attached]` 标记 + ImagePart；严格网关要求 assistant(tool_calls)→tool\*→user 次序，故注入点在轮尾），模型下一轮直接看见，**零额外回车**。同意依据：用户已批准这一次工具调用，注入只是把它的结果送进唯一可达的通道（wire 面 Tool content 仍是字符串，OpenAI 契约不破）；工具错误文本原样保留（诚实记录）。
- **D7 回落（注入关闭或预算不足时）**：退回"暂存给下一条消息"——下一条消息（含**裸 Enter** = 图片-only 回合，与 026 ask 无文字附件语义一致）由用户发出；`/image clear` 可撤、`[auto]` 行可见。注入成功时 hint 被消费（UI 不再重复暂存）；注入失败（超 4 MiB/回合预算/IO）时 hint 保留走回落，图片只延迟一回合、不丢失。

composer 全程不被程序写入（输入行"正文即字面"心智保留）；config `image_auto_attach` 一键关闭两级自动化。与 `a` 键（会话级审批免问）同级的既有便利化承诺。

**链路（全部复用既有件，零新机制）**：
1. `FileRuntime::call` 的图片拒绝改经 `image_refusal()` 构造，额外携带 `ToolResult::image_path_hint`（仅 resolved path；`ToolResult` 注释更新——UI 数据，永不入模型/日志正文）；
2. **D8 注入（loop 层，`TurnOptions::auto_attach_tool_images`，CLI/TUI 从 `config.image_auto_attach` 接线）**：`run_turn` 在工具执行后消费 hint——`load_image_attachment_resolved()`（hint 已是 resolved 绝对路径，boundary 由工具证明过，重解析反而错误）+ `image_stage_fits` 对 `options.images + 本轮已注入` 做同规则预算；成功 → 本轮全部 Tool 消息之后追加**一条** synthetic User 消息（`kAutoAttachedMarker` "[auto-attached]" 常量开头 + `attach_images` 的 [image] 标记行与 ImagePart；轮尾位置是 strict gateway 的 `assistant(tool_calls)→tool*→user` 次序要求），hint 消费、`image_auto_summary` 置位供 UI 回显；失败（IO/超 4 MiB/回合预算）→ hint 保留走 D7 回落，图片只延迟一回合；
3. **D7 回落（staging，原链路）**：worker `on_tool` 见 `summary` 非空 → `ToolRound::image_auto_summary`（TUI 回显 `[auto] … attached to THIS turn`，CLI stderr note，日志 `image_auto_attach scope=turn`）；仅 hint 非空（注入关/失败）→ `ToolRound::image_hint_path` → 主线程 `auto_attach_image()` 走与 `/image` 完全相同的 `load_image_attachments` + `image_stage_fits`，成功暂存给下一条消息（`staged for your next message · Enter sends`）。一次拒绝只走一条路，永不双投递；
4. synthetic 消息正常入历史（schema 不变——就是普通 user 消息），但**输入历史种子两处**（启动 + 会话切换）按 `kAutoAttachedMarker` 前缀过滤，↑ 召回不会拉出图片标记文本。

**与 D2 的相互作用（coexistence 规则）**：失败/中断回合的归还由"替换 pending_images"改为**合并去重**（`restore_staged_images`）——回合中途 auto-attach 可能已暂存新图，直接替换会吞掉它们；合并同样过 `image_stage_fits`（回合预算对归还图同样生效，超预算者带 `[hint] returned image dropped` 可见地放弃）。

**超 64 KiB 图片的入口修正（2026-12-30 维护者实测报告）**：初版链路有个致命顺序洞——`read_file`/`preview_file` 先过**文本** 64 KiB 大小门禁才做图片嗅探，于是真实截图（典型 100 KiB~2 MiB）拿到的是"file too large; read a line range or use search_text"这种对 PNG 毫无意义的建议，`image_path_hint` 也从未产生，auto-attach 在最主要的场景下形同虚设（实测：129 KiB 截图预览后无任何 [auto] 行，模型反而误导用户"限制在通道不在大小，压缩也没用"——前半句对、结论被废话文案带偏）。修正：图片路径拥有**自己**的预算（`kMaxImageBytes`=4 MiB，恰是 attach 接受上限），`image_gate()` 在 too-large 文案产出前对超限文件做 16 字节**头部嗅探**（魔数在头部，零成本）：

- ≤4 MiB 的图片 → 正常图片拒绝 + hint（自动暂存照走，用户裸 Enter 即可发送）；
- >4 MiB 的图片 → 命名图像 + "downscale or convert first" 的**诚实建议**，无 hint（attach 也装不下，暂存注定失败）；
- 超限非图片 → 原 "file too large" 文案逐字不变（文本读取预算 64 KiB 是上下文问题，刻意不放宽）。

测试：agent_test 新增 oversized-image 矩阵（129 KiB 路由+hint、4 MiB+ downscale 文案无 hint、超限文本不变、preview_file 同闸）；oversized 分支由该单测矩阵直接驱动 FileRuntime 钉扎，pty 冒烟的 READIMAGE 剧本保留 77 B 小图路径（两条路径共用 image_gate 同一入口，E2E 不重复覆盖大文件以免拖慢冒烟）。

**范围界定**：仅 TUI（CLI `ask` 一次性进程无暂存生命周期）；仅 `read_file`/`preview_file` 的**图片**拒绝（非图像二进制无 hint）；027 M2 降级 route 下照常暂存（历史保图纪律不变，发送时自动 strip 标记行照走）。

## 6. 异常与安全

- 图片路径走 ADR 007 workspace 边界（`..`、绝对越界、symlink 逃逸全部先拒再碰文件）；嗅探基于内容，文件名不参与判定。
- payload 不进屏幕/日志/导出/transcript 正文（只有摘要行）；markdown 导出有测试钉死。
- 存储失败不再写坏档（修订 D3 的一部分）：`SessionStore::save`/`save_backup` 在写 tmp 前对照 `kMaxFileBytes`，超限**拒绝保存**并提示 `/compact`，上一份盘上状态保持可读。此前 ladder 只约束图片自身，"6 MiB 图 + 长转录"仍能写出自己读不回来的文件，且报错教用户 `session rm`（等于劝删数据）。
- 失败/中断回合归还暂存（修订 D2 主体，见 §9 D1）：`run_turn` 成功才动存储历史，故失败的暂存附件交还 `pending_images` 并回显 hint；用户召回重发时请求与第一次**完全一致**（实测 images-per-request `[1,1]`），不再出现"错误回显带 `[image]` 标记、重发却悄悄丢图"的三角矛盾。
- `prune_tool_outputs`（/compact 摘要区）只改写 Tool 正文、不触碰 images 向量——摘要区里的图片 payload 会原样进入 compact 请求体。接受：compact 是低频手动操作，转录每消息截断 1500 字符，且 keep_turns 已把窗口外 payload 基本清空。

## 7. 兼容性与发布

- 旧 session（v1/v2）读取不受影响；文本-only 会话保存仍是原版本。
- 含图 session 从此只能被本构建及更新者读取（schema 3 前向拒绝，007 §5.5）。
- `Message` 增加第五成员后补了显式四参构造，全部既有聚合初始化点不变（`-Werror=missing-field-initializers` 兼容）。
- 无新依赖、无传输层改动；`CMakeLists.txt` 仅新增 `src/core/image.cpp`。

## 8. 验证（2026-12-28 已执行）

| 项 | 命令 | 结果 |
| --- | --- | --- |
| 构建 + 单测（gcc debug） | `python3 scripts/cpp_check.py --preset linux-gcc-debug` | 通过（CTest 3/3；`test_image_input` 新增 stage-fit/角色/保存上限用例） |
| 构建 + 单测（gcc release，-Werror） | `python scripts/cpp_check.py --preset linux-gcc-release --warnings-as-errors` | 通过 |
| tidy + ASan（clang debug） | `python3 scripts/cpp_check.py --preset linux-clang-debug --tidy --sanitizers` | exit 0；image.cpp 新增告警清零（详见 §9 D4） |
| TUI pty 冒烟 | `python3 tests/pty_tui_smoke.py ./build/linux-gcc-debug/mini-agent` | 全绿（026 段含修订 A/B 新断言） |
| CLI pty 冒烟 | `python3 tests/pty_cli_smoke.py ./build/linux-gcc-debug/mini-agent` | 全绿 |
| 真实 wire 体 | `--debug` 抓包核对 parts 数组/data URL/字段擦除 | 形状正确（分析轮已取证） |
| 预算越界复现 | 4×3.7 MiB 经 `/image` 暂存 | 修复前：4 张全 staged、20.8 MB 请求、提交裁 3；修复后：第 2 张起 "[error] …per turn"，listing 仅 1 张 |
| 失败回合归还 | `/image` + `IMGFAIL` 500 后重发 | 修复前第二次请求 0 图；修复后 `[1,1]`，屏上有 "kept for your next message" |
| 保存上限 | 构造 >10 MiB session 触发 save | 拒绝保存、报 "MiB load limit…/compact"、无 tmp 残留、原档完好 |
| auto-attach（§4.5，2026-12-29） | agent_test 3 断言（hint 字段矩阵：图像带 resolved path／非图二进制无／成功无）+ `test_026_mid_turn_injection`（注入 3 场景）+ config 3 断言（off 落盘往返、非布尔 fail-closed）+ pty TUI auto-attach 段（[auto] 行、裸 Enter 回落发送、schema 3 持久、开关关闭零动作）+ **D8 段 2 断言（注入行 "attached to THIS turn"、同回合 IMAGESEEN 1——无需额外回车）** | `python3 scripts/cpp_check.py --preset linux-gcc-debug`；`python3 tests/pty_tui_smoke.py` | 通过（TUI 全量 268 PASS / 0 FAIL；CLI ALL PASS；merge-restore 改造后重跑） | read_file 拒绝→提示→模型转告链路以 mock 剧本（READIMAGE）驱动，非真实模型行为验证 |
| 未验证 | 真实 vision 网关（非 mock）、Windows（不支持）、macOS（024 已移出） | 如实标注；mock 断言只证明线形，不证明任何特定网关的宽容度 |

## 9. 实现偏差与已知限制

修订（相对 `c6d5852` 初版）：

- **D1（修复）**：TUI 逐次暂存绕过回合字节预算 → `image_stage_fits` 三级复验（§4.3）。
- **D2（修复）**：失败/中断回合吞掉暂存图片 + 加载不校验消息角色 → `TurnResult::images_returned` 归还、`chat_from_json` 角色门禁（§6）。
- **D3（修复）**：`save`/`save_backup` 可写出加载器拒收的文件 → 写前 `kMaxFileBytes` 拒绝（§6）。
- **D4（修复）**：`TurnOptions::image_session_bytes` 是无人赋值的死参数 → 删除，字节预算固定为 `kMaxImageSessionBytes` 常量并在 loop.hpp 注释写明"这是存储协议决策，不是回合选项"；顺带清零 image.cpp 的 tidy 新增告警、格式化新代码块、拆开混入的 models.dev 数据刷新（提交卫生，见交付说明）。
- **D5（不做，记录）**：非 vision 模型无门禁（§2）；`kImageTokenEstimate`=1400 是粗估常数，各网关真实计费形状不同；6 MiB 图片 + 长转录仍可触发保存拒绝（D3 把它变成显式错误而非不可读档，进一步的用户侧瘦身工具未建）。2026-12-29 六家附件调研（[file-attachment-survey](../references/file-attachment-survey.md)）给出零依赖可落地的替代模式：请求侧按 400 错误模式 strip（历史保图，Codewhale/opencode 式），已列为该缺口的首选后续输入。027 M1（2026-12-29）已落地其中的静态判断一半：快照第 5 列 vision 三态 + CLI/TUI advisory 警告（不做门禁）；400 模式识别与请求侧 strip 已由 027 M2 落地（同 session 内能力 400→strip 重试+会话级降级 flag+历史保图），见 [027](027-vision-capability.md) §5.2。
- **D6（不做，记录）**：`/compact` 摘要区不清图片 payload（§6）；`MINI_AGENT_IMAGE_KEEP_TURNS` 仅 env/config，TUI 无 `/image keep` 即时开关（config 文件编辑可用）。
- **D7（2026-12-29 补充，维护者批准）**：新增 §4.5 auto-attach——文件工具图片拒绝的 hint 经 ToolResult→ToolRound 桥接至主线程自动暂存；D2 归还语义由「替换」改为「合并去重」以兼容回合中途 auto-attach；config 增 `image_auto_attach`（默认 true，仅 false 落盘）。同意模型红线：只暂存、不发送、不写 composer。**2026-12-30 实测补修**：>64 KiB 图片曾绕过 hint（too-large 先行），现按 §4.5"超 64 KiB 入口修正"处理——图片在 4 MiB 附件预算内一律路由到 hint。
- **D8（2026-12-30 升级，维护者批准"和 tool 动作一样自动"）**：auto-attach 从"暂存给下一条"升级为**同回合注入**——loop 消费工具拒绝 hint，在本轮 Tool 消息后追加 `[auto-attached]` synthetic User 消息，模型下一轮直接看见（零回车）；D7 暂存降级为注入关闭/失败时的回落路径。同意依据从"下一次 Enter"改为"用户已批准这次工具调用，注入是其结果的投递补全"。agent_test `test_026_mid_turn_injection`（注入矩阵：ON 回合内送达+summary+历史、OFF 保持 D7 语义、预算冲突回落不溢出）+ pty D8 段钉扎；wire 面 Tool content 仍为字符串（注入走 user 位置，OpenAI 契约不破）。

## 最终核对

- §3 不变式在 CLI、TUI、提交、保存、加载五个面上均有对应门禁与测试（§8）。
- 文本-only 路径字节级回归钩子、schema v3 前向拒绝、payload 不落屏/日志/导出——三条硬约束各由至少一条 agent_test 断言钉死。
- 未获人工批复的取舍：D5/D6 的"不做"、字节常量的具体数值。推进方式为 AI 务实默认（design-first），待维护者评审。
