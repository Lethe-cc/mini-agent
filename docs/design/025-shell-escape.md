# mini-agent 技术方案 025：Shell escape（临时把终端交给子 shell）

## 文档状态

- 状态：**已实现，验证记录待补**（2026-12-13；§8 逐条以实际执行为准）；待人工评审。
- 关联任务：维护者 2026-12-13 提出场景痛点——"对话时想切到终端执行命令或打开 vim/emacs 编辑文件，必须重开一个终端或退出 mini-agent，很麻烦"。
- 核对日期与代码修订：2026-12-13，基于 main `961953c`。
- 上游决策：[ADR 003](../decisions/003-tui-approach.md)（内联自绘、**不使用 alternate screen**）、[007 §5.6](007-agent-v1.md)（帧模型与行记账规则 2）、[ADR 006](../decisions/006-tool-approval-policy.md)（工具审批策略，本设计不触碰模型侧）、[ADR 008](../decisions/008-git-tool-policy.md)（提交可自动、推送留人工）。本设计不推翻 ADR 003。
- 人工评审记录：无。

## 1. 背景与目标

TUI 占用终端期间，用户无法执行本地命令或打开 `$EDITOR`。现有替代手段都有代价：

| 手段 | 代价 |
| --- | --- |
| 退出 mini-agent 再进终端 | 丢失现场，需 `--session` 重新恢复 |
| 新开终端标签页 | 破坏"一个终端里完成对话"的心流；两侧 workspace 需重配 |
| 让模型跑 `run_bash` | 语义不同：命令由**模型**发起且需审批，不是用户自己要执行的本地操作 |
| tmux 分屏（[ADR 001](../decisions/001-session-model.md) 设计内方案） | 需要外部依赖与用户自备 tmux 技能 |

目标：在**不改变进程/会话模型、不引入依赖、不引入 alternate screen** 的前提下，提供一次按键即可离开再回到对话的能力，并且全屏程序（vim/emacs/less/htop/git commit 编辑器）在其中运行正常。

成功标准：

1. 子 shell 内 job control 正常（Ctrl-C/Ctrl-Z 作用于子 shell 的进程组，不会打到 mini-agent）。
2. 全屏 TUI 程序在子 shell 内可用（termios 处于 cooked 模式、终端前景进程组已交接）。
3. 返回后 mini-agent 帧记账正确（不出现 007 §5.6 规则 2 的重复行/错位类缺陷），会话数据无损。
4. 模型侧看不到、也调不动这条通道（不是工具）。

## 2. 范围与非目标

范围内：TUI 新增 `/shell [cmd]` 命令与 `Ctrl-Z` 键位；终端层新增 raw 模式挂起/恢复与前景子进程交接原语。

范围外（明确不做）：

- **不做进程内分屏/多 pane**：与 [ADR 003](../decisions/003-tui-approach.md) 内联渲染模型冲突，[018](018-preview-pane.md) §1 已就同类诉求给出"不做"结论。
- **不做常驻子 shell 会话**（不保留 `cd`/环境变量跨多次 escape）：常驻 PTY 需要伪终端分配、输出回流解析、shell 生命周期管理，属独立子系统；本期以"每次新起一个 shell"交付，`$SHELL -i` 的历史文件仍跨进程共享。
- **不注册为模型工具**：见 §6 威胁模型。
- 不做 CLI（非 TUI）路径的 escape——`ask` 是一次性调用无此需求；`run` 的 line-mode 本就未启用 raw mode，用户直接 Ctrl-C 后可回终端，后续如需可复用本期原语。
- 不做子 shell 内再嵌套 escape 的深度限制（见 §9 D2）。

## 3. 约束与参考资料

- 平台：Linux only（[024](024-drop-macos-support.md)），POSIX termios + 作业控制原语可直接使用。
- 依赖：零新增。`tcsetpgrp`/`tcgetpgrp`/`setpgid`/`waitpid`/`execvp` 均为 libc/POSIX，`src/tools/subprocess.cpp` 已在使用同类调用。
- 冷启动预算 ≤100ms（成功标准 #1）不受影响：新增代码全在 `run_loop` 的运行期路径上，无启动期开销。
- 参考：vim 的 `:!` 与 `za`、`git commit` 的编辑器回还、Python `pdb` 在 REPL 中的 escape 惯例，均为"内联 TUI + 前景子进程"思路参考，无代码复制（[ADR 003](../decisions/003-tui-approach.md) 实施补充约束）。

## 4. 方案与关键取舍

### 4.1 备选方案

- **方案 A：mini-agent 自我挂起（`raise(SIGTSTP)`）**——沿用 shell 的 `fg` 恢复。优点：零交接代码，shell 原生管理；缺点：要求用户理解作业控制、必须 `fg` 才回得来；若 shell 不是交互作业控制型（裸 `sh`、某些容器 init）会丢失会话；pty 冒烟测试无法自动化 `fg`；"退出才能做事"的心智负担没有真正消除。
- **方案 B（选定）：前景子进程交接**——mini-agent 挂起 raw mode，把终端**前景进程组**交给子 shell，阻塞 `waitpid`，子进程退出后收回终端并强制重绘。优点：对用户是一次动作（进出成对），无需 `fg`；测试可自动化；返回路径由我们掌握，能明确报告退出码。缺点：需自行处理信号继承、进程组竞态、帧记账重置。
- **方案 C：常驻后台 shell + 输出转发**——把子 shell 输出增量抄进 live 区/转录。缺点：需要 PTY 分配才能骗过 vim 的 tty 探测，等于自研终端复用器，量级远超本需求。

选 B。

### 4.2 帧记账的处理（本设计最关键的取舍）

子进程可以往终端写任意行数、任意光标位置，`LiveScreen` 赖以工作的两个私有量必然失效：

- `live_rows_` / `prev_rows_`：差分重绘的基线；
- `block_top_`：底部锚定的 live 块起始行。

[018](018-preview-pane.md) 之所以不涉及此处，是因为它从不让其他程序碰终端。**选定做法**（2026-12-13 修订，见 D1）：返回后 `tcsetattr` 恢复 raw → 向终端发 **ESC[6n 光标位置报告**，把子进程留下的光标行作为 `block_top_` 的真实值（`query_cursor_row`，300ms 预算）→ `LiveScreen::reset_for_external_output(row)` 清差分基线、锚定该行 → `commit()` 一行退出标记 → 正常 `render()` 从该锚点向下重建块。**不清屏**：`/shell ls -la` 的输出、乃至子 shell 里已经滚出的内容都留在原位，块放不下时由底部锚定逻辑自然把上方内容滚进终端 scrollback——这正是 shell 自己的prompt行为。首帧记账同样完全由我们自己产生，因此规则 2 的不变量从头重新成立。终端不回应 ESC[6n（罕见，或 tty 已丢）才退回清屏 + 行 0 的老路径。

被否的替代（首版曾选"返回即清屏"，2026-12-13 维护者实测否决：`/shell ls -la` 刚跑完输出就被擦掉，且多数终端 `\x1b[2J` 不会把它压入 scrollback——"output is above in scrollback" 的承诺不成立）：向未知处硬猜光标位置继续差分（历史上重复行缺陷的同源风险，见 [agent-handbook 陷阱清单](../agent-handbook.md)）；或改用 alternate screen 隔离（直接推翻 ADR 003，且丢失 scrollback）。

## 5. 详细设计

### 5.1 状态机（PlantUML）

```plantuml
@startuml shell-escape-states
title 025 shell escape 状态机（终端所有权）

[*] --> TuiIdle
[*] --> TuiStreaming

TuiStreaming --> TuiIdle : 回合结束

TuiIdle --> TuiIdle : /shell 被门控拒绝\n(streaming/compact/审批/掩码输入)
TuiIdle --> ShellForeground : /shell 或 Ctrl-Z\n(raw suspend + 关 preview + 关 mouse)
ShellForeground --> ShellForeground : 子 shell 及其前台作业\n持有终端前景进程组
ShellForeground --> TuiIdle : 子进程退出\n(tcsetpgrp 收回 + raw resume + 帧复位)

note right of ShellForeground
  mini-agent 主线程阻塞于 waitpid
  worker 线程无活动（空闲门控保证）
  转录 = 终端 scrollback，未受影响
end note
@enduml
```

### 5.2 终端层原语（`src/tui/tui_screen.hpp`）

`RawMode` 增加成对的挂起/恢复（原先只有析构时恢复）：把构造期算出的 raw 配置存为成员 `raw_`、记录 `fd_`，新增 `suspend()` 写回 `saved_`、`resume()` 写回 `raw_`。

新增 `run_foreground_shell(argv)` 返回 `std::optional<int>`：

1. 前置校验：stdin 是 tty，且 mini-agent 当前**确实持有**终端前景进程组（`getpgrp() == tcgetpgrp(fd)`）。不满足返回 `nullopt`——避免在后台进程里做交接（会触发 SIGTTOU 停住自己）。
2. 调用方须已 `raw.suspend()`；本函数只管进程组与等待。
3. `fork()`；子进程：`setpgid(0,0)` → 把 `SIGINT/SIGQUIT/SIGTSTP/SIGTTIN/SIGTTOU/SIGCHLD/SIGHUP` 复位为 `SIG_DFL`（**关键**：`run_loop` 入口有 `signal(SIGINT, SIG_IGN)`，被忽略的信号会跨 `execvp` 继承，不复位则子 shell 里 Ctrl-C 完全失效）→ `execvp`，失败 `_exit(127)`。
4. 父进程：`setpgid(pid, pid)` 消除竞态 → `tcsetpgrp(fd, pid)` → `waitpid` 循环（`EINTR` 继续等）→ **无论退出方式**都 `tcsetpgrp(fd, getpgrp())` 收回终端。
5. 返回值：正常退出给退出码；被信号杀给 `128 + signo`（与 shell 惯例一致）；`nullopt` 表示未能启动或未能取得终端。

`LiveScreen` 增加 `reset_for_external_output()`：清 `live_rows_`/`prev_rows_`/`last_frame_`/`block_top_`、置 `inputs_cached_ = false`，**不产生任何输出**（输出由调用方的清屏序列负责）。

### 5.3 主线程编排（`src/tui/tui.cpp` 的 `enter_shell` lambda）

按既有模式（同 `open_preview_pane`/`start_turn`）作为 `SlashCtx` 成员注入，供 slash 与键位两条入口共用：

1. 门控：`streaming || compact_running || approval_pending() || secret_input` → `[info] shell needs an idle turn · wait or Ctrl-C`，返回。
2. 收尾 UI 模态：`close_preview_pane()`（顺带关 SGR mouse 上报，否则子 shell 会收到鼠标序列）、`sidebar_focus = false`。
3. 解析 `$SHELL`（缺省 `/bin/sh`）：无参数 → 交互 shell（用户自己在里面敲命令/开编辑器）；有参数 → `-c "<args>"`（一条命令，打印结果即返回，等价 vim 的 `:!cmd`）。
4. `screen.clear_live()` → `raw.suspend()` → `run_foreground_shell()` → `raw.resume()`。
5. 复位重绘（§4.2）+ `commit("[shell] ... exit N ...")` + `Logger::event("shell_escape", ...)`（**只记元数据，不记命令参数**：`/shell cat ~/.ssh/id_rsa` 这类输入的 argv 可能含敏感路径或凭据，与日志"不含密钥与正文"的既有红线一致）。
6. composer 草稿与 `history` 全程不动：escape 不是回合，不该把正在编辑的草稿弄丢。

### 5.4 键位与命令注册

- `Ctrl-Z`（0x1A，此前无分支匹配被静默丢弃，绑定安全）→ 走 `enter_shell`（裸交互 shell）。
- `/shell [cmd]` → 同上，带参走 `-c`。
- `kCommands` 注册 `/shell`（字典序落在 `/reasoning` 与 `/session` 之间，Tab 循环与 `/s` 前缀候选随之变化，见 §8）。
- `/help` 增一行；启动横幅键位提示补 `Ctrl-Z shell`。

## 6. 异常与安全设计

- **威胁模型（为何不需要审批）**：`/shell` 与 `Ctrl-Z` 只能由**坐在终端前的人**触发，与 [ADR 006](../decisions/006-tool-approval-policy.md) 审批门要防的"模型自行执行命令"是不同信任边界。模型侧完全看不到这条通道：它不是 `ToolRuntime`，不进 `to_openai_tools_json()`，`--tools` allowlist 对它无意义。文档与 `/help` 都不把它描述成工具。
- **无沙箱**：子 shell 以用户权限运行（与 `run_bash` 同档，但此处的"门"就是"用户自己敲的"）。
- **子进程破坏终端状态**：子 shell 退出时可能留下改过的 termios（如 `stty -echo`）。缓解：`raw.resume()` 写回的是**进入 TUI 时抓取的快照**，不是"当前值"，因此脏 termios 被覆盖；SGR mouse 上报在 escape 前已显式关闭。
- **`tcsetpgrp` 失败**：子进程起来后仍照常 `waitpid`，但按 `nullopt` 路径报告并在退出行标注警告，不静默。
- **mini-agent 自身被杀死的残留**：子 shell 成为终端持有者，属作业控制正常语义，不做额外处理。
- **敏感数据**：子 shell 的输出**直接进入终端 scrollback**，不写 session、不进模型上下文、不写日志正文——这是本设计的安全特性，也是它区别于 `run_bash` 工具的地方。输入的命令行本身会按 [023](023-input-history.md) 的规则进入 `input_history`（0600）供 ↑ 召回，语义与 shell 自己的 history 文件一致；日志侧刻意不记参数。

## 7. 兼容性与发布

- session 与 config schema **无变化**，前后兼容；旧二进制可正常读新 session。
- 无新依赖、无构建配置变化、无 CLI 旗标变化。
- 破坏性：`/s` 的 Tab 候选从 4 项变 5 项且首个变为 `/shell`——`/se`、`/session` 等更长的前缀行为不变。属交互面变化，README/usage/parameters 同步。
- 回滚：删除 `/shell` 与 0x1A 两处入口即可，原语层无副作用。

## 8. 验证情况

| 验收项 | 测试位置或证据 | 实际执行命令 | 结果 | 限制 |
| --- | --- | --- | --- | --- |
| 单测：`/shell` 进注册表、`/s` 前缀候选含 `/shell` 且共 5 项 | tests/cpp/agent_test.cpp `test_tui_helpers` | `python scripts/check.py --fast` | 未执行 | 实现后回填 |
| 端到端：`/shell echo` 前景执行、退出码回报、返回后对话可用 | tests/pty_tui_smoke.py `025` 段 | `python tests/pty_tui_smoke.py build/linux-gcc-debug/mini-agent` | 未执行 | 实现后回填；全屏程序无法自动化断言（§9 D3） |
| 端到端：`Ctrl-Z` 等价进入、返回后帧无错位、草稿不丢 | 同上 | 同上 | 未执行 | 实现后回填 |
| 门控：streaming 期间 `/shell` 被拒 | 代码审查 + pty 场景未覆盖 | 未执行 | 未执行 | 需真流式窗口，pty 时序不稳，留人工 |
| 全量门禁 | 四 preset + clang-tidy -Werror + ASan/UBSan | `python scripts/check.py --strict-project` | 未执行 | 实现后回填 |
| 真机手工：`/shell` 内跑 vim/htop，返回后终端可用 | 需人在真终端操作 | 未执行 | 未执行 | 本环境无交互终端，待维护者补做 |

## 9. 实现偏差与已知限制

- **D1（首版缺陷，2026-12-13 维护者实测发现并已修复）返回曾清可视区**：首版按"确定性复位=清屏重画"实现，`/shell ls -la` 的输出在返回瞬间被 `\x1b[H\x1b[2J` 擦掉（多数终端不会把它压入 scrollback，退出行的"output is above in scrollback"遂成空话）。修复：返回时发 ESC[6n 读取子进程离开的光标行，以之为 `block_top_` 锚点原地重建块，**不清屏**，子进程输出留在原处；块超出屏幕底部时按既有底部锚定逻辑滚动（内容进终端 scrollback，与 shell prompt 行为一致）。仅当终端不回应 ESC[6n 才退回清屏 + 行 0 兜底；测试 pty 无模拟器，恰好覆盖兜底路径，真机覆盖 CPR 路径（人工确认项，§8）。退出行文案同步改为 "output stays above"。
- **D2 嵌套深度不限制**：子 shell 里再跑 `mini-agent run` 会合法形成多层 raw/suspend 交接（每层各自快照 termios，恢复顺序正确）。未做深度检测。
- **D3 全屏程序无法自动化断言**：pty 冒烟只验证非交互命令与返回后的帧记账。vim/emacs 的实际渲染需真终端人工确认（§8 标为未执行）。
- **D4 常驻 shell 未实现**：`/shell` 每次新起进程，**不保留 `cd`/export**；子 shell 里被挂起的作业随该 shell 退出而回收。跨 escape 的持久 shell 属独立设计（需 PTY 分配）。
- **已知限制**：`Ctrl-Z` 在 escape 期间属于子 shell（正常作业控制语义）；line-mode（非 TTY）无此能力——那里本就没有 raw mode 需要交还。 另：返回瞬间的光标查询窗口（≤300ms）内敲的键会被查询读走丢弃（无法退回 tty），返回后第一下可能要重敲；查询把 ESC[ 到首个 R 之间的字节校验为"数字;数字"才采信，否则走清屏兜底。
- 剩余风险：某些终端模拟器对全屏程序回还后的 scrollback 处理策略不同，可能造成历史"看起来"错位；属显示层差异，不影响记账正确性。

## 最终核对

- [x] 接口、配置、路径与当前代码一致（`/shell`、`Ctrl-Z`、`enter_shell`、`run_foreground_shell`、`RawMode::suspend/resume`、`LiveScreen::reset_for_external_output`）。
- [x] 已实现与规划内容清楚区分（§2 范围外、§8 未执行项、§9 D4）。
- [x] 外部来源、版本和实际采用内容可追溯（§3，仅思路参考无代码复制）。
- [x] 验证结果有证据，未执行事项如实标明（§8 含"未执行"行）。
- [ ] 人工评审：待维护者。
