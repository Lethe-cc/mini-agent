# 设计文档索引

**测试设计**独立成目录：[testing/](testing/README.md) —— 三层测试体系、运行命令、mock 服务、CI 映射；用例分组清单见 [testing/case-inventory.md](testing/case-inventory.md)。其他文档只引用该目录，不重复展开。

模板自身的实现设计：

| 文档 | 状态 | 范围 |
| --- | --- | --- |
| [001：模板核心](001-template-core.md) | 0.1 历史设计，本地基础验证通过 | AI 入口、参考管理、流程、工具和质量配置 |
| [002：语言配置](002-language-profiles.md) | 0.2 已实现；37 个工具测试通过，实际工具链限制见验证记录 | C++ 优先骨架、多语言规则、安全初始化与分层 CI |
| [003：Go/Rust](003-go-rust-profiles.md) | 0.3 工具回归测试通过；实际工具链限制见记录 | Go/Rust 骨架、语言规范、离线质量命令和项目 CI |
| [004：Linux C++](004-linux-cpp.md) | 0.3.1 已实现；48 个工具测试及 CMake 解析通过，Linux 构建待验证 | GCC/Clang 明确选择、独立构建目录和四组合 CI |
| [005：macOS 补做验证](005-macos-verification.md) | 已执行；真实 C++/Go/Python 构建与 pi 入口实测通过，Linux/Rust/TypeScript/远端 CI 仍待验证 | 在 macOS arm64 上补做 002/003/004 中标为未执行的项，逐条记录命令、结果与阻塞原因 |
| [006：移除 Windows 支持](006-drop-windows-support.md) | 0.4 已实现；52 个工具测试通过，C++/Rust/Go/Python 在 macOS arm64 完成真实构建与反证；Linux 四组合、TypeScript 完整门禁、远端 CI 仍待验证 | 目标平台收敛为 Linux 与 macOS（0.5 起仅 Linux，见 024）；删除 Windows/MSVC presets、`if(MSVC)` 分支、Windows CI 矩阵与 `py -3`/PowerShell 示例；含破坏性迁移步骤 |
| [024：移除 macOS 支持，仅支持 Linux](024-drop-macos-support.md) | 0.5 已实现（待人工评审；2026-11-24，dev 分支）；53 项工具测试（含 5 项 Linux-only 锁定）、Linux 四组合 + tidy/ASan/UBSan + pty 冒烟 + 冷启动全过；无 macOS 真机，拒绝路径靠 mock 反证 | 目标平台收敛为仅 Linux；删除 `dev`/`release` presets 与非 Linux 回退，`cpp_check.py` 与 CMake configure 双层拒绝非 Linux；macOS 历史验证记录（005/006 等）仅就地标注、不改写；`template_version` 0.4.0 → 0.5.0（破坏性，含迁移步骤） |

业务功能设计：

| 文档 | 状态 | 范围 |
| --- | --- | --- |
| [007：mini-agent 第一版技术方案](007-agent-v1.md) | 已实现（内核/CLI/session/自绘 TUI；两 preset、tidy -Werror、mock E2E、pty smoke 通过）；待人工评审 | Agent 内核、CLI/TUI、多 session；关联 [ADR 001](../decisions/001-session-model.md)、[002](../decisions/002-http-json-dependency.md)、[003](../decisions/003-tui-approach.md)（均已接受） |
| [008：mini-agent v2 技术方案（工具循环 + 命令执行 + MCP）](008-mcp-tools.md) | 已实现（M1–M4：工具循环/run_bash+审批/MCP stdio/MCP Streamable HTTP；gcc×2+clang preset、tidy -Werror、ASan、agent_test/mcp_test/pty smoke/mock E2E 通过，真实 deepwiki 连通、qwen 形状偏差已记录 D3）；待人工评审 | function calling 循环、内置 run_bash 与审批策略、MCP 客户端（传输抽象 + stdio/Streamable HTTP）、session schema v2；关联 [ADR 005](../decisions/005-mcp-transport-abstraction.md)（提议）、[006](../decisions/006-tool-approval-policy.md)（已接受，2026-11-21） |
| [009：mini-agent v3 技术方案（编码能力）](009-coding-v3.md) | 已实现（2026-11-05 M1–M4；gcc/clang preset + tidy -Werror + ASan + 75 项 pty smoke（含 v3 审批 diff 场景）+ mock 编码流 E2E + allowlist 档 E2E 全通过，验证表见 §8，偏差 D1–D7 见 §9；真机 LLM 编码冒烟已由维护者 2026-11-05 实测，记录见 §9）；待人工评审 | 文件编辑五工具、session 级 workspace 边界、diff 审批显示、git 工具（add/commit 随审批档，无 push）、默认 system prompt、CLI allowlist 档；关联 [ADR 007](../decisions/007-file-tools-workspace.md)（**已接受**，2026-11-21）、[ADR 008](../decisions/008-git-tool-policy.md)（**已接受**）；Q1/Q4b/Q5 待批复 |
| [010：mini-agent v4 技术方案（模型元数据）](010-model-metadata.md) | 已实现（2026-11-07；agent_test 新增三组测试 + CTest 3/3 + strict-project + cpp_format + mock E2E + PTY 实屏断言全通过，验证表见 §8，偏差 D1–D4 见 §9）；待人工评审 | SSE usage 采集（stream_options.include_usage）与跨轮汇总、字符类估算兜底、config `context_window`/`reasoning_effort`（配置权威、透传）、TUI 底部状态栏 ctx%/out/reasoning 段、`/context` `/reasoning` 命令；借鉴 [TUI 调研](../references/tui-agent-ui-survey.md) §4 状态栏专题 |
| [011：mini-agent v5 技术方案（文件内容预览 + TUI 编辑→diff→渲染一体化 + 语法高亮）](011-preview-tui-integration.md) | 已实现（2026-11-09；agent_test v5/highlight 断言 + CTest 3/3×debug/release + strict-project + cpp_format + ASan + PTY v5 断言通过，CLI TTY 回显为手工证据，基线对照确认 3 项既有 PTY 失败非本设计引入；验证表见 §8，偏差 D1–D4 见 §9）；待人工评审 | `ToolRuntime::result_preview()` 执行后钩子、`FileRuntime::preview_file` 第六文件工具（正文经 UI 通道渲染、不入模型上下文）、write/edit 成功后 applied unified diff 暂存、TUI transcript 回显 diff/渲染块（共享 `tint_diff_line` 色表）、`/preview <path>` 命令与侧栏 `p` 键、CLI TTY stderr 回显、默认 system prompt 增 preview_file 用法、手写零依赖行词法语法高亮 `hl::`（代码围栏/预览/preview_file 三处接入）；承接 [009](009-coding-v3.md) |
| [012：mini-agent v6 技术方案（多 provider 登录与统一模型切换）](012-multi-provider.md) | 已实现（2026-11-13，验证见其 §8；Q1–Q4 已批复） | config 可选 `providers` 命名档案表 + 活动指针展开、`/provider add\|rm\|list` 与 `/login <name>`、`/models` 聚合菜单、`/model <provider>/<name>` 限定名、per-profile AuthProbe 与模型元数据、env/CLI 兼容；承接 [007](007-agent-v1.md) §5.5 扩展点、[010](010-model-metadata.md) |
| [013：mini-agent v7 技术方案（provider 强制命名与配置结构统一）](013-named-providers.md) | 已实现（2026-11-14 M1–M3；四 preset + tidy + ASan + pty smoke 156 PASS + CLI smoke 全绿，验证见其 §8，偏差 D1–D6 见 §9；Q1–Q4 已批复）；待人工评审 | config schema v2：废弃顶层 LLM 五字段、`providers`+`active_provider` 单一事实来源、运行时 `current` 单向派生（env 恒赢）、自动 `default` 档案、v1 一次性加载迁移、rm-active 新语义；破坏性变更，推翻 012 §4 兼容性取舍；关联 [ADR 009](../decisions/009-named-providers-schema-v2.md)（已接受） |
| [014：Provider 流前重试与退避](014-provider-retry.md) | 已实现（2026-11-14；agent_test 新增助手/桥接用例 + CLI smoke flaky 场景 9 断言 + TUI smoke 159 PASS + GCC/Clang Debug CTest 3/3，验证见其 §6）；待人工评审 | `complete_chat` 流前重试（网络错误/408/429/5xx，指数退避 + Retry-After，流已开始门禁）、`MINI_AGENT_RETRIES` env 旋钮、`provider_retry` 元数据日志（TUI 经 TurnBridge 队列）；承接 007/008 失败轮回滚与事件/渲染分离 |
| [015：上下文溢出提示与手动 /compact](015-context-compact.md) | 已实现（2026-11-14；agent_test 溢出模式/压缩构造用例 + TUI smoke 167 PASS（新增 8 断言）+ CLI smoke 全绿 + GCC/Clang Debug CTest 3/3，验证见其 §6）；待人工评审 | 非 2xx 错误体提取（有界/截断/净化）、`context_overflow_message` 窄模式集 + TUI/CLI 溢出提示、TUI `/compact`（独立 worker、有界转录、摘要替换历史、失败/中断不动历史）；007 §5.5 压缩扩展点首次落地，自动压缩仍为非目标 |
| [016：会话导出与清理](016-session-lifecycle.md) | 已实现（2026-11-14；agent_test markdown 导出用例 + CLI smoke lifecycle 段 9 断言 + TUI smoke 171 PASS + GCC/Clang Debug CTest 3/3，验证见其 §5）；待人工评审 | `session export`（md 纯函数转录/json 盘上格式，--out 0600）、`session prune --older-than DAYS [--dry-run]`（mtime 阈值必填、活锁跳过）；无 schema 变化 |
| [017：上下文管理增强](017-context-management.md) | 已实现（2026-11-15；agent_test test_context_017 28 断言 + TUI smoke 180 PASS 双环境 + CLI smoke ALL PASS + 四 preset CTest 3/3，验证见其 §6，偏差 D1–D3 见 §7）；待人工评审 | 锚点+尾部计量单一读数、`/context` breakdown、max(15%,16k) 压力提示（只提示不自动）、/compact 升级（备份→切点保留尾部→机械剪枝→结构化迭代摘要+NUDGE）、溢出排除集+Exceeded 合成；调研输入 [ctx-compaction-survey](../references/context-compaction-survey.md)；不推翻 014/015 |
| [018：预览 pane](018-preview-pane.md) | 已实现（2026-11-15；test_pane_helpers 8 断言 + TUI smoke 193 PASS 双环境 + CLI ALL PASS + 四 preset CTest 3/3，验证见其 §7，偏差 D1–D5 见 §9）；已提交 `b419ba8`；待人工评审 | live 区内可关可滚预览视图（/preview 与侧栏 p 共用）+ 单级目录浏览器；转录仅 open/closed 标记、空闲门控、复用 extra_rows 与行记账；不引入 alternate screen（ADR 003 保留） |
| [019：代码模块拆分](019-module-split.md) | 已实现（P1 `04b36f1`、P2 `a879bcd`、P4 `c1a57f3` 收官，P1–P4 全部完成，2026-11-21）；待人工评审 | 行为保持分阶段拆分：P1 纯函数 + P2 CLI/session_serde/tools + P3 screen 层 + P4 TUI（preview/sidebar/workers/turn/slash/input/frame/keys，tui.cpp →1268）；TuiState 完整状态对象未建（以 TurnState 首片 + Ctx 引用替代，见其 §8）；单文件≤~1000 行目标基本达成，不新增依赖 |
| [020：状态流转集中描述](020-state-machines.md) | **草案 / 待人工评审**（2026-11-20；纯文档） | 连接/认证、回合生命周期、审批流、后台 worker、预览 pane、session 六组状态机（PlantUML），集中 007/008/010/013/017/018/ADR001/006 的散落描述 |
| 021：MCP 全能力客户端（cxxmcp 迁移） | **随 `feature/cxxmcp` 分支交付**（dev 上仅存本索引行；正文 `021-mcp-full-client.md` 与 ADR 010 在该分支，合并时以其索引行为准；2026-11-24 dev 侧临时去链接以恢复基线检查） | 维护者方向"resources/prompts/sampling/elicitation/tasks/追新版本"推翻 008/ADR005 的 tools-only 裁剪；提议引入 cxxmcp 取代自写 MCP 三层（M0 spike 否决门 → M1 双轨底座替换 → M2 能力分期 → M3 收尾）；依赖批准前提与开放问题 Q1–Q4；关联 ADR 010（取代 005、修订 002，正文同在 `feature/cxxmcp`） |
| [023：TUI 输入历史统一与斜杠命令持久化（P1+P2）](023-input-history.md) | 已实现（2026-11-23 实现、2026-11-24 因编号冲突自 022 改号为 023，dev 分支）；待人工评审 | ↑/↓ 统一收录脱敏斜杠行（`/login` key 剥离、`/exit` 不记录），会话切换保留；斜杠行持久化 `input_history`（session 根父目录，0600、cap 200、原子写）跨重启召回；修订 007 §5.6 规则 3；P3 前缀过滤召回明确不做；验证见其 §8（四 preset + tidy/ASan/UBSan + pty 全过；编号 022 已由 `feature/cxxmcp` 的 M2 能力设计占用） |

| [025：Shell escape（临时把终端交给子 shell）](025-shell-escape.md) | 已实现（2026-12-13；agent_test `/s` 前缀用例 + pty TUI 冒烟 025 段 9 断言 + CLI 冒烟 + fast 门禁通过，验证见其 §8）；待人工评审 | `/shell [cmd]` 与 `Ctrl-Z` 把终端前景进程组交给子 shell（vim/emacs/less 可用），退出后收回并重绘帧；不注册为模型工具（ADR 006 之外的信任边界）、不改 session/config schema、不引入 alternate screen（ADR 003 保留）、零新依赖；常驻持久 shell 与进程内分屏明确不做 |
| [026：图片输入（vision attachments）](026-image-input.md) | 已实现（含修订 D1–D4、D7 auto-attach 与 D8 同回合注入；初版 `c6d5852` 2026-12-28，审查修订同日落地，D7 2026-12-29 / D8 2026-12-30 维护者批准，dev 分支；agent_test 026 组 + pty TUI 冒烟 026 段（含 auto-attach/D8 断言）+ CLI 冒烟 + 四 preset + tidy/ASan，验证见其 §8）；待人工评审 | `ask --image` 与 TUI `/image` 附图（png/jpeg/gif/webp 魔数嗅探、ADR 007 workspace 边界、4 MiB/张、4 张/4 MiB 每 turn）；`ImagePart` vendor-neutral 存储、Provider 映射 OpenAI `image_url` parts；提交边界 `prune_images` 两级裁剪（keep_turns 默认 3 + 6 MiB base64 预算）；session `schema_version` 3；文本-only 请求体逐字节回归钩子；修订：TUI 逐次暂存补回合预算门禁（D1）、失败回合归还暂存 + 加载角色门禁（D2）、save 超 10 MiB 拒写（D3）、删除死参数 `image_session_bytes`（D4）；D7：文件工具图片拒绝时 TUI 自动暂存该图（[auto] 行 + config `image_auto_attach` 默认开，Enter 仍是发送同意步，D2 归还改合并去重）；D8：升级为同回合注入——loop 在本轮 Tool 消息后追加 `[auto-attached]` synthetic user 消息，模型下一轮直接看图（零回车，注入失败回落 D7 暂存），oversized 图片先头部嗅探不再被 64 KiB 文本门禁误杀；工具结果不回图、无 vision 接受门禁（非目标，advisory/降级见 027） |
| [027：模型视觉能力判断（vision capability）](027-vision-capability.md) | M1+M2 已实现（2026-12-29，dev 分支；agent_test `test_027_vision_capability`/`test_027_vision_rejection` + GCC Debug/Release CTest 3/3 + Clang Debug ASan/UBSan CTest 3/3 + strict-project + pty TUI 全绿/CLI 全过，验证见其 §8；真实 vision 网关未实测）；待人工评审 | models.dev 快照第 5 列 vision 三态（严格字面量 `1`/`0`，旧 4 列行/垃圾值→未知）；`ask --image` 与 `/image` advisory 文本-only 警告（目录 miss/未知沉默，不做接受门禁，承接 026 D5）；M2：窄模式集识别能力 400 → 同请求 strip 重试（不占 014 预算）→ 会话级 flag（/model、/provider 复位）→ 历史保图 + 一次性 `[hint]` 与 `vision_degraded` 日志 |
| [028：文件附件（text inlining，`--file` / `/attach` / CLI `@path`）](028-file-attachments.md) | **已实现（2026-12-31 M1–M4）**；2026-12-30 Q1–Q5 全部批复；四 preset + tidy + ASan + agent_test + 双侧 pty 冒烟全绿（验证表见其 §8，偏差 D1–D4 见 §9）；待人工评审 | 承接 survey §6 输入 2：`ask --file` / CLI 位置参数 `@PATH`（Q1 采纳）与 TUI `/attach`（Q4：与 `/image` 合并，后者留作隐藏别名）按内容嗅探分流——图片转 026 通道、合法 UTF-8 文本以 `<file path=…>` 块追加进消息正文（64 KiB/文件、256 KiB/回合、截断告知）、其他二进制拒绝；**零 wire 变化、零 schema 变化、零 Provider 改动**；正文内就地 `@` 展开已批复**不做**（两段式暂存）；Q2 预算（64 KiB/8 文件/256 KiB）、Q3 空文件跳过、Q5 截断用 stat+seek 补尾 均已批复（AI 复核阶段新增 Q4/Q5 于 2026-12-30 关闭） |

0.4 将目标平台收敛为 Linux 与 macOS，删除了全部 Windows/MSVC 配置、命令示例与 CI 矩阵；取舍、迁移步骤与完整验证表见 [006](006-drop-windows-support.md)。上表 001–005 中保留的 Windows 相关文字属于当时的真实验证记录，**不代表当前仍支持该平台**；其中描述*当前配置*的段落已就地标注 0.4 变更并回链 006。[005](005-macos-verification.md) 中标为未执行的 Rust 完整门禁与 clang-tidy 正路径，已在 0.4 轮真实跑通并附反证，详见 006 第 8 节。

0.5 进一步将目标平台收敛为**仅 Linux**（**破坏性变更**）：`dev`/`release` preset 与非 Linux 回退已移除，非 Linux 主机在门禁脚本与 CMake configure 两层明确拒绝；取舍、迁移步骤与验证表见 [024](024-drop-macos-support.md)。005/006 及各语言文档中保留的 macOS 相关文字属于当时的真实验证记录，**不代表当前仍支持该平台**；其中描述*当前配置*的段落已就地标注 0.5 变更并回链 024。

新增业务设计时复制 [设计模板](../../templates/design.md)，使用稳定编号和功能名称命名，并在这里登记标题、状态和关联任务。

调研报告本身的归类规则见 [参考资料索引](../references/README.md) 的「调研文档放哪里」：外部实现的横向对比放该目录，本项目采纳结论写进设计文档的「参考」章节，只留取舍结论的写 ADR。

## 生命周期

草案 → 待评审 → 已接受 → 已实现；不再适用时标记已废弃。

“已接受”需要记录实际决策依据；“已实现”需要代码核对及真实验证记录，仍须明确未验证项。文档状态不等同于人工审批通过。

开发前和交付后维护同一份文档，利用版本控制保留演进，不重复生成两份彼此矛盾的设计。

## 文档规模

- 小型修复：PR 记录原因、变更和验证；说明为何无需独立设计。
- 一般功能：至少包含目标、范围、方案、接口、参考、验证与限制。
- 跨模块、公开接口、安全或数据迁移变更：完整设计，必要时附 ADR。

系统级内容放在 [架构总览](../architecture.md)。最终核对遵循 [设计交付流程](../../workflows/finalize-design.md)。
