# 项目背景

## 初始化信息

以下三个占位符仅由初始化脚本精确替换一次。其他内容由项目维护者补充。

- 项目名称：mini-agent
- 一句话目标：a mini ai agent
- 技术栈：C++

## 用户与场景

希望编写一个轻量级 AI Agent，目标是能快速启动，支持 CLI 和 TUI 两种交互方式。

使用场景：开发者在 Linux 终端启动 mini-agent，通过命令行单次执行任务（CLI 入口），或进入交互式终端界面（TUI）与 Agent 多轮对话；需要同时运行多个会话（多开 session），会话之间互不干扰。

初步目标：

1. 启动快速，优先 C++。
2. 提供 CLI 入口和 TUI 界面。
3. 能多开 session。

## 范围与非目标

本期必须交付（依据维护者 2026-10-31 描述，细节待设计阶段确认）：

- C++ 实现的 Agent 内核：与 LLM 服务交互的最小会话循环（提示 → 模型响应 → 下一轮）。
- CLI 入口：非交互方式启动，适合脚本调用与单次任务。
- TUI 界面：终端交互界面，支持多轮对话。
- 多 session：可同时开启多个会话，会话状态相互隔离。
- Linux 上的 CMake 构建与测试（CTest）。

明确不做（AI 整理的假设，需维护者确认）：

- 不支持 Windows 与 macOS（模板本身也不提供 Windows 支持）。
- 不做 IDE 插件、Web 界面或远程服务部署形态。
- 不做模型训练或本地推理引擎；LLM 能力通过外部 API 提供。
- 不做插件市场、多用户权限体系等企业级能力。
- 不追求功能完整的编码 Agent（如自动仓库级重构）；对标设计参考见 [references/](./references/) 的 agent 条目。

开放问题（2026-11-02 全部已定案，记录于 ADR 与设计文档）：

- "多开 session" 形态：一进程一会话、多开 = 多进程、文件锁防同 id 并发（[ADR 001](decisions/001-session-model.md)）。
- LLM 服务方与协议：OpenAI 兼容 Chat Completions（HTTPS + SSE）；密钥 env 优先 + TUI `/login` 持久化 0600 配置文件，不入仓库（[ADR 002](decisions/002-http-json-dependency.md)）。
- TUI 实现选型：自绘最小 TUI（POSIX termios + ANSI，零依赖）（[ADR 003](decisions/003-tui-approach.md)）；Markdown 渲染用 vendored md4c（[ADR 004](decisions/004-md4c-parser.md)）。
- CLI 与 TUI 共用同一内核入口：是，`loop::run_turn(Chat&, Provider&)` 参数注入（[007 §5](design/007-agent-v1.md)）。

## 约束

- 运行平台：Linux。
- 构建：CMake。
- 语言优先级：C++（快速启动是首要体验目标，冷启动应尽量减少运行时依赖与初始化开销）。
- 依赖策略：沿用模板规则——小步修改、不无故新增依赖；新增第三方库前必须核实许可证、署名及分发义务，并记录 ADR。
- 密钥策略：遵循 AGENTS.md——不读取真实密钥进仓库，不在文档或 URL 中放 token。
- git提交策略：使用英文commit, 推送到远端需要确认

注：`project.json` 的 `language` 已按迁移流程接入 cpp profile（2026-10-31，在临时生成后合并骨架，未重跑 `init_project.py`），`quality_commands` 为 CMake configure → build → CTest。

## 成功标准

可验证的验收标准（草案，数值待维护者确认后进入设计文档）：

1. 冷启动：构建产物在无交互模式下从进程启动到就绪（打印首个提示符或接受首个请求）不超过 100 ms（不含网络往返）；可用脚本化计时测量。（2026-11-14 已落地：`tools/cold_start_check.py`，CI `smoke` job 门禁；本地实测中位数 ~5ms，见 architecture.md 验证入口）
2. CLI：单次调用成功时输出模型响应、失败时以非零退出码报告错误，可被 shell 脚本组合使用；有对应自动化测试。
3. TUI：进入交互界面后至少完成一轮"输入 → 响应 → 再输入"的对话；异常退出后会话数据不损坏。
4. 多 session：同时运行 ≥ 2 个会话，各自对话历史互不可见；一个会话崩溃不影响其他会话。
5. 构建与质量：`python3 scripts/check.py --strict-project` 通过，覆盖 CMake configure → build → CTest；Linux GCC 与 Clang 至少各验证一种 preset。

第 1、5 条可在 CI 自动验证；第 3、4 条需要人工或脚本化终端测试并在交付说明中给出证据。

## 项目状态

2026-10-31：维护者补充用户与场景、约束和初步目标；"范围与非目标"的不做清单与"成功标准"数值为 AI 依据描述整理的假设，待维护者确认。同日已接入 cpp profile（`project.json` 的 `language` 改为 `cpp`，`quality_commands` 为 C++ configure/build/CTest；骨架为 starter 示例，非业务代码），GCC Debug 与 Clang Debug preset 均通过 `--strict-project`。第一版技术方案见 [design/007-agent-v1.md](design/007-agent-v1.md)（草案），会话形态、HTTP/JSON 依赖、TUI 选型三条 ADR 见 [decisions/](decisions/)（均提议）；2026-11-01 第一步开发完成：chat/session/provider/loop/CLI 实现并通过 GCC/Clang 双 preset、clang-tidy -Werror 与本地 mock SSE 端到端冒烟；自绘 TUI（ADR 003，5.6 帧模型与交互契约）已实现并经真实 pty 冒烟通过（run 在非 TTY 自动回退 line-mode）；Pi 式 streaming 排队 steering 已提前落地；免环境变量配置流（/login /model /provider）已实现并经 pty 全链路验证；独立日志文件（spdlog）默认开启写 /tmp/mini-agent-<uid>.log（0600，uid 隔离；MINI_AGENT_LOG 或 TUI /log 可改路径/off），日志保证不含密钥与正文；TUI 助手回复支持 Markdown 子集渲染（md4c 解析 + 自写 SGR writer，ADR 004，含 GFM 表格/任务清单）；TUI 与 line-mode 均支持 /exit 退出会话（保存+释放锁+恢复提示）。其余开放问题仍以人工评审结论为准。2026-11-05：v2 全部实现合入后，维护者提出下一阶段目标"能否进行代码修改、项目开发"，范围含改码改文档、git 能力、diff 显示修订；盘点结论为"能改但缺文件编辑工具/工作区/system prompt/git 工具面"。因维护者离场委托务实默认，AI 按 design-first 产出 [009 v3 设计草案](design/009-coding-v3.md)（未实现）与 [ADR 007](decisions/007-file-tools-workspace.md)、[ADR 008](decisions/008-git-tool-policy.md)（均提议），git 策略默认取"只读自由 + add/commit 恒逐次审批含 diff 预览 + 永不 push"；009 第 9 节开放问题中 Q2/Q3/Q4 已获同日批复（"git 提交可以自动，push 等人工操作"，ADR 008 升为已接受；AGENTS.md 红线条款同步改为"提交可自动、推送仍人工"），Q1/Q4b/Q5 仍开放；实现启动仍待维护者确认（未获"开始实现"指示）。同日维护者指示"开始实现"后，v3 M1–M4 全部落地：`src/tools/diff.cpp`（行级 LCS unified diff）、FileRuntime 五工具 + 软性 workspace 边界（`resolve_within_workspace`）、GitRuntime 五工具（惰性探测、无 push 面，ADR 008 已接受）、`ToolRuntime::preview/disarm` 审批竞态守卫、TUI diff 审批块（+绿/-红/@@ magenta）与 `/cwd`、默认 system prompt（仅新 session 注入，`Chat::update_system_workspace` 随行更新）、CLI `--cwd` 与 `--tools allowlist` 档、`run_subprocess` 进程管理去重。config/session 以可选字段前后兼容（未 bump schema，偏差 D6）。验证：GCC/Clang debug + tidy -Werror + ASan、agent_test 新增 5 个用例（diff/文件工具/v3 配置与 prompt/审批行渲染/git 工具）、pty smoke 75 项全绿（含 v3 审批 diff 场景与日志红线扩展）、mock CODEFIX 多轮编码流 E2E（auto 与 allowlist 两档，toy 仓库文件实际修改并 commit）。真机 LLM 编码冒烟已由维护者 2026-11-05 实测通过（qwen3.8-flash TUI：run_bash 取 git 输出、正确区分 edit_file 审批基线与 git commit 基线的双 diff 语义，记录见 009 §9）。ADR 007 状态"已实现待评审"。
2026-11-14：v7（provider 强制命名与配置结构统一）实现合入：维护者提议"不允许不加 name 就添加 provider、顶层 base_url/api_key/model 用统一 current 结构表示、不考虑旧配置兼容"，AI 按 design-first 产出 [013](design/013-named-providers.md) 与 [ADR 009](decisions/009-named-providers-schema-v2.md)，维护者批复 Q1–Q4 全部推荐默认并指示实现。config schema 升 2：顶层 LLM 五字段废弃，`providers`+`active_provider` 为唯一持久化面；运行时 `current` 单向派生（活动档案 + env 叠加，env 恒赢，顺带修复 012 env 覆盖下切换档案丢 env 值的缺陷）；`sync_active_provider()` 删除；无档案时持久化命令自动建 `default` 档案；v1 文件一次性加载迁移（未命名顶层折 default，名冲突 default-2）；rm 活动档案改为切换剩余首个档案。验证：四 preset ctest 3/3 + tidy + ASan/UBSan、pty smoke 156 PASS（3 项既有失败与本期无关）、CLI smoke 全绿、双 provider mock E2E 含 rm 后续聊。旧二进制读 v2 文件被拒绝（破坏性，有意；升级前备份 config.json）。待人工评审。
2026-11-14（同日第二批）：维护者批准优化清单并指示"逐项实现+补文档+提交"，当日合入 8 个提交：(1) 修复 pty smoke 三项既有失败（根因：v4.16 合并 footer 补到恰好 cols 触发终端 deferred-autowrap 破坏行记账 + 状态词被裁剪；行宽不变量收紧为 ≤cols-1、状态词前置，007 v7.1 修订）；(2) [014](design/014-provider-retry.md) 流前重试（网络/408/429/5xx，指数退避 + Retry-After，流已开始门禁，`MINI_AGENT_RETRIES`，TUI 经 TurnBridge 队列落 provider_retry 日志）；(3) [015](design/015-context-compact.md) 溢出错误体提取 + 窄模式提示 + 手动 /compact（独立 worker、有界转录、失败/中断不动历史）；(4) CI 新增 smoke（pty 两套件 + 冷启动）与 quality（tidy+ASan）job；(5) 冷启动预算脚本化（tools/cold_start_check.py，实测中位数 ~5ms，成功标准 #1 落地）；(6) 审批 `a` 键 scope 显式化（图例 + 按下回显警示，语义不变）；(7) README 同步 v6/v7/014/015 + 新增 docs/usage.md 日常使用指南；(8) [016](design/016-session-lifecycle.md) session export/prune；(9) tui.cpp 行为保持拆分（tui_render.cpp 纯函数 ~940 行）。另核实：MCP stdio 崩溃自动重启早已实现并有测试（v4.17，原分析误判，未改动）。最终验证：四 preset ctest 3/3、tidy+ASan/UBSan 退出 0、pty TUI 171 PASS / 0 FAIL、CLI ALL PASS、check.py 全绿。远端 CI 待推送（人工，ADR 008）；014–016 与 v2–v5 同样待人工评审；ADR 005/006 批准仍待维护者。
2026-11-15：版本 0.8.0（CMake 嵌入 commit/构建时间；CLI `version` 子命令 + TUI `/version` + 启动横幅带版本）；007 v7.2 修订修复 CI 独有的两项 smoke 失败（根因：footer 状态预算随机器 hostname/cwd 宽度漂移，长主机名挤掉状态词；修复：状态保底 24 列、sysinfo 先裁，本地以 USER 加宽精确复现后转绿）；六家上下文管理调研入库（[ctx-compaction-survey](references/context-compaction-survey.md)：Codewhale/pi/Codex/OpenCode 源码层 + Claude Code CHANGELOG 层 + Zed 源码层，PlantUML 流程图规范确立）；[017](design/017-context-management.md) 实现合入：锚点+尾部单一读数、/context breakdown、max(15%,16k) 压力提示（只提示不自动）、/compact 升级（0600 备份→回合边界保留尾部→机械剪枝→结构化迭代摘要+NUDGE）、溢出排除集 + Exceeded 合成、session rm/prune 清理备份。验证：test_context_017 28 断言、四 preset ctest 3/3、pty TUI 180 PASS 双环境、CLI ALL PASS、check.py 全绿。017 待人工评审；Q1–Q3 采用设计默认（备份仅留最新/无阈值旋钮/摘要播种后续）。

2026-11-21：019 P4 收官（键位分发 → `tui_keys.hpp`，LoopCtl 方案，提交 `c1a57f3`；tui.cpp 1694→1268，P1–P4 全部完成，四 preset + pty TUI 195/0 双环境 + CLI + strict-project 全绿）。同日维护者批复 **[ADR 006](decisions/006-tool-approval-policy.md) 方案 A**（默认 ask 逐次人审、allowlist 按工具名、off 显式配置 + auto-tools 警示），状态升为已接受——实现自 11-04 起即按此运行，本次为正式追认；009 Q4b（off 档 run_bash push 黑名单）不随本批复定案，仍开放。同日维护者批复 **[ADR 007](decisions/007-file-tools-workspace.md)"使用建议的方案"**（A：edit_file 精确唯一替换五工具 + D：软性 workspace 边界 + session 级 workspace 归属），状态升为已接受——实现自 11-05 起按此运行，本次为正式追认；design 009 整体仍待评审。ADR 005 与各设计文档的人工评审、009 Q1/Q4b/Q5、017 Q1–Q3 默认追认、远端推送/CI 首跑仍待维护者。
2026-12-13：[025](design/025-shell-escape.md) shell escape 实现合入（维护者场景诉求：对话中想切终端跑命令/开 vim/emacs，不必退出或另开终端）：TUI 新增 `/shell [cmd]` 与 `Ctrl-Z`，空闲门控；终端前景进程组交接给 `$SHELL -i`/`-c`（vim/less 与作业控制实测可用，含子 shell 内 Ctrl-C/SIGTSTP），退出后收回终端并以确定性帧复位重绘（007 §5.6 规则 2 从头重建，不推算子进程光标）；SIGTTOU 守卫 + 子进程信号复位为关键实现点；非模型工具、零新依赖、schema 不变。验证：agent_test `/s` 前缀用例、pty TUI 217 PASS（025 段 9 断言）、CLI smoke ALL PASS、strict-project、clang-debug tidy+ASan/UBSan 全绿；vim 真机人工确认待维护者（025 §8）。待人工评审。
2026-12-28：[026](design/026-image-input.md) 图片输入实现合入（初版 `c6d5852`）+ 同日代码审查修订 D1–D4 落地。初版能力：`ImagePart` vendor-neutral 存储（仅 User 消息）、base64/魔数嗅探/`resolve_within_workspace` 加载门禁（png/jpeg/gif/webp、4 MiB/张、4 张与 4 MiB/回合）、Provider 映射 OpenAI `image_url` parts（文本-only 请求体逐字节回归钩子）、`run_turn` 提交边界 `prune_images`（keep_turns 默认 3 + 6 MiB base64 预算，`(dropped from context)` 标记行）、session `schema_version` 3、`image_keep_turns` config/env、`ask --image` 与 TUI `/image`、`/context` 图片估算常数、read_file 图片定向提示。审查发现四处缺陷并修复：**D1** TUI 逐次 `/image` 绕过回合字节预算（四张 3.7 MiB 全 staged→20.8 MB 请求→提交静默裁三张，违反 image.hpp 不变式）→ 纯函数 `image_stage_fits` 对 `pending_images+candidate` 复验；**D2** 失败/中断回合吞掉暂存图片（错误回显带 `[image]` 标记、召回重发实为 0 图）→ `TurnResult::images_returned` 交还 + hint；`chat_from_json` 拒绝非 User 携带 images；**D3** `save`/`save_backup` 可写出超过 `kMaxFileBytes` 的自不可读档（报错还建议 session rm）→ 写前拒绝并提示 /compact；**D4** 死参数 `TurnOptions::image_session_bytes` 删除、image.cpp tidy 告警清零、026 代码块 clang-format、补设计文档 026 与参数/使用/架构/handbook/.env.example/README 文档面。验证（2026-12-28）：agent_test 026 组（stage-fit/角色/保存上限用例）、pty TUI 250 PASS 0 FAIL（026 修订段 11 断言：预算拒绝、失败归还、IMGFAIL mock 触发）、CLI smoke ALL PASS、gcc-debug / gcc-release(-Werror) / clang-debug(tidy+ASan/UBSan) 全绿、文本-only 字节钩子与 schema v3 往返不回归。未验证：真实 vision 网关（mock 只证线形）；无 vision 能力门禁（D5 记录为不做）。待人工评审（含 keep_turns=3 与各字节常量的取舍批复）。
2026-12-29：维护者指示 `max_tool_rounds` 默认 8 → **128**，并新增 **config `-1` = 不限轮数**（`kUnlimitedToolRounds` 哨兵，loop.hpp）：-1 时无收尾轮（tools 恒 advertised、模型自停，budget 提示不可能触发），0/其他负数/超 2^32/垃圾仍按 get_size 约定回落默认。落盘把哨兵写回 `-1` 拼法（128 默认不落盘）。验证：agent_test 新增 SlowStopper 场景（11 请求全带 tools、flag 不置位）+ `test_tool_rounds_config` 8 断言（默认/±1/0/垃圾/回读往返）；budget pty 段改为 config 钉 8（默认已是 128，桩回合 128 轮会爆冒烟窗口）；gcc-debug CTest 3/3、strict-project PASS、pty TUI 250 PASS、CLI ALL PASS。文档同步 parameters/mcp-usage/008 就地标注。
2026-12-29（同日第二批）：[027](design/027-vision-capability.md) M2 落地（维护者"继续"指令）——请求侧视觉能力降级：`vision_rejection_message` 窄模式集（015 溢出模式同族，宁窄勿宽 + 反例钉扎）、`complete_chat` 能力 400 → 同请求 strip 立即重试（`--attempt` 回补不占 014 预算）、`ProviderConfig::images_unsupported` 原子 flag（reasoning_live 别名纪律，select_model/switch_active_profile 双复位）、CLI/TUI 一次性提示 + `vision_degraded` 日志、历史保图使 /model 换视觉模型后原图自动重发（Codewhale 模式）。验证：`test_027_vision_rejection` 19 断言、pty TUI 262 PASS（M2 段 12 断言，mock 回报累计 400 数区分 flag 保持与逐回合重探）、CLI ALL PASS（新增 ask --image E2E 5 断言）、gcc-release -Werror、clang-debug tidy+ASan exit 0 零新告警、格式无净增。首轮两处失败均为测试自身缺陷（内嵌 mock 分支漏发 SSE 头、断言文本错），产品代码未改即转绿——过程如实记入 027 §8。真实 vision 网关实测仍为开放项。待人工评审。
2026-12-29（第三批）：026 D7 auto-attach 落地（维护者批准"自动填充"提案，红线定为**只暂存不发送、绝不写 composer**）：`ToolResult::image_path_hint`（仅 UI 侧，resolved path）→ `ToolRound::image_hint_path` 桥接 → 主线程 `drain_tool_events` 经 `load_image_attachments`+`image_stage_fits` 走与 `/image` 完全同规则的自动暂存（[auto] 行 + `image_auto_attach` 日志事件），config 新增 `image_auto_attach`（默认 true、仅 false 落盘、非布尔 fail-closed）；D2 失败归还语义由替换改为**合并去重**（`restore_staged_images`，兼容回合中途 auto-attach）。验证：agent_test hint×3+config×3、pty TUI auto-attach 段 6 断言（mock READIMAGE 剧本）、全量 TUI 268 PASS/CLI ALL PASS、gcc-debug/release CTest 3/3、clang tidy+ASan 零新告警。文档同步 026 §4.5/D7、parameters、usage、design/README。待人工评审。
2026-12-30：026 D7 auto-attach 后续实测修复——维护者真机两轮转录暴露 oversized-image 顺序洞：`read_file`/`preview_file` 的 64 KiB 文本门禁先于图片嗅探触发，129 KiB 截图拿到"read a line range"废话、hint 为空、auto-attach 在最主要场景失效（模型还被文案误导建议徒劳缩图）。`image_gate()` 修复：≤4 MiB 图片先 16 字节头部嗅探路由到图片拒绝+hint（自动暂存+裸 Enter 发送实测可用）；>4 MiB 命名图像+downscale 诚实建议、无 hint；超限文本原样。agent_test +5 断言矩阵（oversized 路由/4 MiB+ downscale/文本不变/preview 同闸/success 无 hint），pty E2E 探针复现 136.8 KiB 形态通过，全量冒烟回归。
2026-12-30（第二批）：026 D8 同回合注入（维护者指出 D7 的"再按一次 Enter"仍是人工步骤，要求"像 tool 动作一样自动"）：run_turn 在工具执行后消费 image_path_hint——load_image_attachment_resolved（resolved 绝对路径，边界由工具证明）+ image_stage_fits 同规则预算，于本轮全部 Tool 消息后追加一条 `[auto-attached]` synthetic User 消息（kAutoAttachedMarker 常量，strict gateway 的 assistant→tool*→user 次序要求注入点在轮尾），模型下一轮直接看见，零回车；同意依据改为"用户已批准这次工具调用，注入是其结果的投递补全"（wire 面 Tool content 仍是字符串，契约不破）。注入成功即消费 hint（UI 不重复暂存），失败（IO/超 4 MiB/预算）保留 hint 回落 D7 暂存；ToolResult/ToolRound 增 image_auto_summary 回显 "attached to THIS turn"，CLI ask 同步生效（stderr note）；输入历史种子两处按 marker 过滤。测试：test_026_mid_turn_injection（ON 注入/OFF 回落/预算冲突三场景）+ pty D8 段（同回合 IMAGESEEN 1、注入行回显）。验证：gcc-debug/release CTest 3/3、clang tidy+ASan exit 0 零新告警、TUI 269 PASS、CLI ALL PASS、格式无净增。文档：026 §4.5 重写（两级同意模型）+ D8 偏差行、parameters/usage/design 索引、026 D7 oversized 修复同日在前。
