# mini-agent 技术方案 027：模型视觉能力判断（vision capability）

## 文档状态
- 状态：**M1 已实现**（2026-12-29，dev 分支）；**M2 规划中（未实现）**。待人工评审。
- 关联任务：维护者指令"现在开始尝试实现，先实现一个模型能力的判断"；承接 [026](026-image-input.md) §9 D5 缺口。
- 核对日期与代码修订：2026-12-29，基于 dev `8237b19` 之上的工作区（026 修订已落地）。
- 人工评审记录：无。
- 上游决策：[026 §9 D5](026-image-input.md)（catalog 仅 advisory、不做接受门禁）、[010 §18/§21](010-model-metadata.md)（models.dev 快照、测试 seam 与 configure 刷新纪律）、[ADR 008](../decisions/008-git-tool-policy.md)（提交自动化边界）。

## 1. 背景与目标

026 落地图片输入时，models.dev 快照只有上下文窗/输出两列，没有 modality 位；给非 vision 模型发图只能撞网关 400，由既有错误路径呈现（026 §2 非目标、§9 D5）。2026-12-29 六家附件调研（[file-attachment-survey](../references/file-attachment-survey.md) §6 输入 1）给出零依赖的两条路径：静态 catalog 判断 + 请求侧 400 模式降级。

本设计分两个里程碑：

- **M1（本次已实现）**：静态能力判断。快照补第 5 列 vision 三态；CLI `ask --image` 与 TUI `/image` 在附图成功时，对"目录列为纯文本"的模型给出一条 advisory 警告。**不做接受门禁**。
- **M2（规划中，未实现）**：请求侧能力降级。provider 400 错误模式识别 + 本会话后续请求 strip 图片、历史保图 + 告知文本（Codewhale/opencode 模式）。

成功标准（M1）：

1. 目录命中且 vision=0 时，CLI 与 TUI 各给出一条可见警告；附图/暂存照常成功，请求照常发出。
2. 目录 miss、vision=1、vision=-1（含旧 4 列行、垃圾值）一律沉默，行为与 026 一致。
3. 上下文窗/输出限制的解析与既有测试不受新列影响。

## 2. 范围与非目标

范围：refresh 工具第 5 列提取、`ModelsDevLimits.vision` 字段、严格字面量解析、`image_capability_warning` 纯函数、CLI/TUI 两处接入、fixture 单元测试、内嵌快照重生成、文档同步。

非目标：

- **不做接受门禁**（026 D5 纪律：catalog 是滞后快照，误判成本高于收益；警告不改变任何接受/拒绝路径）。
- 不做请求侧 strip / 400 模式识别 / 告知文本（M2）。
- 不做运行时能力探测（GET /models 的 modality 形状各网关不一，静态列已够 advisory 用途）。
- 不改 `prune_images`、图片字节常量、session schema、请求体形状。

## 3. 约束与参考资料

- 项目约束：零新依赖；小步修改；用户可见文案与代码注释英文；不读取真实密钥。
- **外部 API 事实（2026-12-29 实测 models.dev api.json）**：全部 10883 个模型均带 `modalities.input` 列表；7567 个含 `"image"`，3316 个不含。示例 gpt-4o：`{"input": ["text", "image", "pdf"], "output": ["text"]}`。静态判断的数据可得性成立，关闭 survey §7 原"modality 字段未核对"项。
- 设计参考：survey §6 输入 1（Codewhale 请求侧 strip 保历史、opencode 指令模型"转告用户"）为 M2 采纳方向；M1 只取"静态列 advisory"一半。015 的 `context_overflow_message` 窄模式集是 M2 错误识别的既有先例。
- 纪律沿用：010 §21 测试 seam——精确断言走 `lookup_models_dev_tsv` fixture，不依赖内嵌快照（CMake configure 可能联网刷新）；026 D5——miss 保持 miss，不猜。

## 4. 方案与关键取舍

- **三态而非布尔**：`1` = input 含 image；`0` = 有 `modalities.input` 但不含 image（确证纯文本）；`-1` = 字段缺失/形状异常/旧 4 列行（未知）。未知必须与"确证纯文本"分开，否则旧快照会把所有模型误标纯文本。
- **严格字面量解析**：第 5 列只认 `"1"`/`"0"`，其余（含空串、垃圾值）保持 -1。不能复用 `parse_number`——它把空串映射为 0，会把旧 4 列行误判成纯文本。
- **advisory 警告而非门禁**：catalog 可能滞后于网关（模型已升级支持图片），警告文案用 "may reject" 表达可能性；接受路径逐字节不变。
- **纯函数 + 调用方查表**：`image_capability_warning(model, vision)` 不做 lookup，CLI/TUI 各自查表后传入。保持 TSV seam 可测纪律：警告文案可离线钉扎断言，不耦合内嵌快照。
- 备选与否决：布尔 vision（旧行误判）；warning 函数内置 lookup（测试不可钉扎）；直接门禁（违反 026 D5）；运行时探测（网关形状不一、成本高于收益）。

## 5. 详细设计

### 5.1 已实现（M1）

- `tools/refresh_models_dev.py`：新增 `vision_flag()`，从 `modalities.input` 提取三态；`build_rows` 输出 5 元组，TSV 模板注释同步 5 列。快照重生成：9039 行、617587 字节 TSV（2026-12-29；行数较上期 9036 的微增属上游目录漂移）。
- `include/mini_agent/models_dev.hpp`：`ModelsDevLimits` 增 `int vision = -1;`（advisory 注释：miss/-1 不得变拒绝）。
- `src/provider/models_dev.cpp`：`match_rows` 对第 5 列严格字面量匹配（`"1"`/`"0"`），其余保持默认 -1；窗口/输出解析与二分匹配不变。
- `include/mini_agent/image.hpp` / `src/core/image.cpp`：纯函数 `image_capability_warning(std::string_view model, int vision)`——仅 vision==0 且 model 非空返回文案，否则空串。文案：`model "X" is listed as text-only by the models.dev catalog; the gateway may reject this image`。
- `src/cli/cli_commands.cpp` `cmd_ask`：图片加载成功（summary 循环后、`logger.event("images",…)` 前）查 `config.current.base_url/model`；命中且警告非空 → stderr `warning: <文案>`。stdout 保持 reply-only 管道契约（008 §5.2）。
- `src/tui/tui_slash.hpp` `/image`：staging 循环记 `staged_any`；有成功暂存后查表，命中 vision=0 → `S.screen.commit("[warn] " + sanitize_display(warn))`。`[warn]` 前缀沿用既有黄色渲染（`src/tui/tui_render.cpp`）。每次 /image 调用至多一条警告。

### 5.2 规划中（M2，未实现）

- provider 400 错误模式识别：仿 `context_overflow_message`（`include/mini_agent/provider.hpp`）的窄模式集，匹配 "does not support image" 类错误体；模式集须先对真实 vision 网关实测钉扎。
- 本会话后续请求 strip 图片、历史保图（Codewhale 模式）；用户/模型告知文本（opencode 模式）。
- 与 026 `prune_images` 提交边界裁剪的关系：M2 是请求侧降级，不改存储侧裁剪。

## 6. 异常与安全设计

- 目录 miss / vision=-1 / 空 model id：沉默，行为与 026 完全一致（提示 fail-open，误判 fail-closed）。
- 旧 4 列快照（configure 刷新失败保留旧头）：第 5 列空 → -1，不误报纯文本。
- 警告文案不含 payload/密钥；TUI 侧经 `sanitize_display` 净化。
- 无新权限/网络面；快照刷新沿用既有显式 UA、IPv4-only、best-effort、行数护栏。

## 7. 兼容性与发布

- TSV 5 列向后兼容：新解析器读旧 4 列行 → vision=-1，窗口链不变；旧解析器读 5 列行也安全（第 5 列被忽略，二分前缀 `base\tmodel\t` 不变）。
- 无 config/session schema 变化，无迁移。
- 回滚：还原代码即可；快照头可保留（旧解析器兼容）。
- 可观测性：CLI stderr 警告 / TUI `[warn]` 行；M1 不新增日志事件（保持最小）。

## 8. 验证情况

| 验收项 | 测试位置或证据 | 实际执行命令 | 结果 | 限制 |
| --- | --- | --- | --- | --- |
| vision 三态解析、旧 4 列行/垃圾值→未知、窗口解析不变、警告文案矩阵 | `tests/cpp/agent_test.cpp` `test_027_vision_capability`（fixture seam，10 断言） | `python3 scripts/cpp_check.py --preset linux-gcc-debug` | 通过（CTest 3/3） | 精确断言走 fixture，不依赖内嵌快照 |
| GCC Release -Werror 全量构建 + 测试 | 同上测试集 | 裸 preset 命令：`cmake --preset linux-gcc-release -DSTARTER_WARNINGS_AS_ERRORS=ON …` + `cmake --build` + `ctest --preset linux-gcc-release` | 通过（CTest 3/3） | `cpp_check.py` 内置 240s 单命令超时在本机（2 核）撞限：configure 时间戳宏使每次重 configure 全量重编，Release 全量 >240s；改用同缓存标志的裸命令等价验证 |
| Clang Debug + ASan/UBSan | 同上测试集 | 裸 preset 命令（clang-19 路径覆盖，见 §9）+ `ctest --preset linux-clang-debug` | 通过（CTest 3/3；格式修订后增量重编的最终树复跑） | 本机无未版本化 `clang++`，用 `/usr/lib/llvm-19/bin/clang++` 覆盖 preset 编译器 |
| clang-tidy | — | — | 未执行 | 本机未安装 clang-tidy；安装依赖需维护者批准 |
| TUI/CLI pty 冒烟无回归（026 图片段全断言） | `tests/pty_tui_smoke.py`、`tests/pty_cli_smoke.py` | `python3 tests/pty_tui_smoke.py ./build/linux-gcc-debug/mini-agent`（CLI 同） | 通过（TUI 250 PASS / CLI ALL PASS；格式修订后对最终 gcc-debug 二进制重跑） | 冒烟用 127.0.0.1 本地网关，目录必 miss → 警告路径不触发，仅验证无回归；警告触发路径靠 fixture 单测 |
| 快照重生成 | `include/mini_agent/models_dev_data.hpp`（9039 行 5 列） | `python3 tools/refresh_models_dev.py` | 通过 | 联网抓取；行数护栏 ≥1000 |
| 基线 + strict-project | `scripts/check.py` | `python3 scripts/check.py --strict-project` | 通过（PASS all configured checks；gcc-debug 全量重编 + CTest 3/3） | — |
| 格式 | `scripts/cpp_format.py` | `python3 scripts/cpp_format.py` | 失败（既有环境问题） | clang-format-19 与代码库基线版本风格漂移：大量未修改文件（md.cpp、config.cpp、tui_slash.hpp 整文件等）同样违规；本设计新增/修改区域已按 19 复核干净（tui_slash.hpp 新增行沿用该文件既有 8 空格缩进，随整文件被 19 标记） |

不存在的测试、未运行的命令不能写成通过。

## 9. 实现偏差与已知限制

- M1 按方案落地，无功能偏差。
- **环境偏差（验证手段）**：本机 2 核 + `CMakeLists.txt` configure 时间戳宏（`MINI_AGENT_BUILD_TIME`）使每次 `cpp_check.py` 重 configure 触发全量重编；Release/Clang 全量构建超过脚本内置 240s 单命令上限，故这两组用同缓存标志的裸 preset 命令等价验证（GCC Debug 全量 <240s，官方门禁通过）。clang-tidy 未安装，tidy 组合未验证。clang 编译器用 llvm-19 绝对路径覆盖 preset 的 `clang++`（本机无未版本化符号链接）。
- **已知限制**：catalog 滞后可能误报/漏报（advisory 定位接受此成本）；真实 vision 网关未实测，警告的端到端触发（真实目录命中 text-only 模型）未验证；M2 未实现，非 vision 模型发图仍会撞网关 400（026 既有错误路径呈现）。
- 快照行数 9036→9039 属上游目录漂移，非本设计引入。
- 后续工作：M2（400 模式识别 + 请求侧 strip + 告知文本）；建议维护者评估 cpp_check 超时上限与 clang-format 版本钉扎（本机 19 与基线漂移，属既有问题）。

## 最终核对
- [x] 接口、配置、路径与当前代码一致。
- [x] 已实现与规划内容清楚区分（M1 已实现 / M2 规划中）。
- [x] 外部来源、版本和实际采用内容可追溯（models.dev 2026-12-29 实测；survey §6 输入 1）。
- [x] 验证结果有证据，未执行事项如实标明。
- [x] 索引与架构总览按需更新（design/README 已登记 027；无模块边界变化，architecture.md 不需更新）。
