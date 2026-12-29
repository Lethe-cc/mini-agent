# 外部参考资料索引

先读索引，再按任务加载资料。这里的 URL 是来源定位，不代表资料已经抓取、阅读、许可核实或自动进入 AI 上下文。

## 当前来源

| ID | 来源说明 | 适用任务 | 阅读要求 |
| --- | --- | --- | --- |
| python-tooling | [Python 官方文档](python-tooling.md) | 修改模板脚本或 Python 应用 | 涉及相关 API 时核对 |
| cpp-tooling | [C++ 与构建工具](cpp-tooling.md) | C++、CMake、分析工具相关任务 | 按当前标准、工具版本和任务核对，不默认读取全部 |
| agent-frameworks | [多智能体编排框架](agent-frameworks.md)（AutoGen、LangGraph、CrewAI、MetaGPT、OpenHands） | 设计编排层、消息/状态模型、可中断性 | 未读；借鉴模式不引入依赖，引用前按当天源码核对 |
| coding-agents | [终端编码 Agent 实现](coding-agents.md)（mini-swe-agent、SWE-agent、Aider、Goose、Crush、opencode、Hermes Agent、Codex CLI、Pi、Codewhale（原 deepseek-tui）、DeepSeek Harness） | 实现工具层、编辑协议、会话循环、错误恢复；TUI 交互借鉴（维护者确认的主要借鉴范围） | 部分核对（2026-11-01 许可证层；2026-11-05 增补 Codewhale/dsh 元数据+许可证层）：Hermes/Pi/Codewhale/dsh=MIT、codex=Apache-2.0 可合规借鉴思路，Crush=FSL 禁代码复制 |
| agent-protocols | [协议与极简实现](agent-protocols.md)（MCP 规范/官方 SDK 组/官方 servers+inspector/C++ 与 Go/Rust 社区实现/OpenMCP 调试平台/deepwiki 对端/smolagents） | 设计工具接口契约、MCP client/server 实现对照、conformance 验收选型、与外部 AI 工具互通 | MCP 规范层核对（2026-11-02，stdio+lifecycle+tools+Streamable HTTP，支撑 008）；开源实现元数据+许可证核对（2026-11-05）；源码仍未精读；涉及"符合规范"的表述必须核对当天官方文本 |
| cli-as-tools | [CLI-as-tools / Code Mode](cli-as-tools.md)（MCP→CLI 转换器、Code Mode 沙箱、Agent Skills、趋势论证博客） | v3 tool discovery / `search_tools` / 懒注册设计；"CLI 是否取代 MCP"类问题的事实来源 | 部分核对（2026-11-05：Anthropic 博客全文实读；仓库清单 GitHub API 元数据+许可证实读；Cloudflare 博客正文与仓库源码未精读；mcpx 许可证未核实） |
| diff-tools | [开源 diff 工具与库](diff-tools.md)（git --no-index 借用法、delta、difftastic、libXDiff、similar、diff-match-patch、kdiff3/Meld/colordiff） | 审批 diff 渲染增强、diff.cpp 算法升级、评估引入任何 diff 依赖时 | 部分核对（2026-11-05：delta/difftastic/git/xdiff/diff-match-patch 许可证层实读或 API 核实 + git --no-index 本机实测；similar LICENSE 当日不可达待补核；源码均未精读；引入依赖必须先记 ADR） |
| agent-benchmarks | [评测基准与环境](agent-benchmarks.md)（SWE-bench、AgentBench、WebArena） | 设计验收标准与可自动执行的完成判据 | 未读；不复制数据集内容，不执行基准脚本 |
| md-renderers | [终端 Markdown 渲染库](md-renderers.md)（md4c、cmark、glamour、glow、termimad、rich） | md 模块扩展表格/复杂语法、评估切换 md4c 时 | 许可证层已核对（2026-11-01）：md4c/glamour/glow/rich=MIT、cmark 需读原文、termimad 未核实；引入依赖必须先记 ADR |
| tui-ui-survey | [TUI 界面调研](tui-agent-ui-survey.md)（Codewhale、Pi、opencode、Codex CLI 四家终端 Agent 交互界面横向对比） | TUI 布局/流式刷新/审批 UI/状态栏设计与取舍 | 源码层调研（2026-11-06，本机 checkout 实读：Codewhale@4df5d291、pi@2c8d1fe、opencode@69269e4、codex 快照；关键结论已抽查复核）；未运行被调研项目，动态行为未实测；opencode 许可证本轮未重核 |
| ctx-reasoning-survey | [Context 窗口与 Reasoning 级别判定调研](context-reasoning-survey.md)（Codewhale、Codex CLI、opencode、Pi 四家 + pi-agent-book 旁证） | context_window 解析链/reasoning 档位策略设计参考、`/context probe` 与 caps 缓存的取舍论证、未来压缩与 clamp 特性评估 | 源码层调研（2026-11-08，本机 checkout 实读：Codewhale@4df5d291、pi@2c8d1feb1、opencode@69269e4、codex 快照、pi-agent-book@c0544bc；结论附 file:line 证据）；未运行被调研项目；opencode 许可证未重核；两处未验证项已在文中标注 |
| ctx-compaction-survey | [Context 计量与压缩机制调研](context-compaction-survey.md)（Codewhale、Pi、Codex CLI、OpenCode、Claude Code、Zed 六家横向对比 + mini-agent 基线） | 017 上下文管理增强设计输入：锚点计量/压缩触发/溢出恢复/保留尾部/摘要 prompt 纪律/历史保全的取舍论证 | 源码层调研（2026-11-15，本机 checkout 实读，修订表见文首；claude-code 仅 CHANGELOG 文档层，无实现源码；Zed 同日增补）；未运行被调研项目；opencode 许可证未重核；只借设计不抄代码 |
| file-attachment-survey | [文件/图片附件机制调研](file-attachment-survey.md)（Codex、opencode、Pi、Codewhale、Zed、Claude Code 六家横向对比 + mini-agent 026 定位） | 026 图片输入修订与后续附件/能力门禁设计输入：入口形态、resize/预算常数、能力降级时机、历史生命周期、非图文件通道 | 源码层调研（2026-12-29，本机 checkout 实读：codex@cfbdbdcc4a、opencode@d432a06b9c、pi@d5c6ac060b、Codewhale@431c4c6c3、zed@703b5ac3f4；claude-code 仅 CHANGELOG 文档层；结论附 file:line）；未运行被调研项目；Zed=GPL 系仅描述行为零代码参考；opencode/pi 许可证沿用 coding-agents 结论未重核；2026-12-29 并入入口语义/TUI 链路视角分析报告（原文件 agent-file-attachment-analysis.md，并入后已删除；文中 [合并] 标记，无修订钉扎；opencode 新版与旧修订分层表述，引用前需复核） |
| learning-path | [AI Agent 学习资源总汇](../ai-agent-learning.md)（文章/论文/开源/厂商/协议/安全 + 4 步学习路径） | 建立心智模型、选型线索、评测与安全清单；中文旧稿已并入本文，不再单独维护 | 已逐条核对（2026-11-05）；星标/下载量为相对参考；选型以当天官方文档为准 |

新增来源请复制 [参考资料模板](../../templates/reference.md) 到本目录，并在上表登记用途和阅读要求。不要将模板中的示例字段视为真实来源。agent-* 四条为设计参考登记，均未在线核对；许可证未核实前不复制任何代码。

## 调研文档放哪里

按文档性质归类，不另建目录：

| 内容 | 位置 | 命名与登记 |
| --- | --- | --- |
| 只描述**别人怎么做**：跨项目/外部实现的横向对比、源码层证据收集 | 本目录 | `xxx-survey.md`，在本索引登记一行 |
| 决定**我们自己怎么做**：调研结论 + 本项目方案、接口、验证 | [`docs/design/NNN-功能名.md`](../design/README.md) | 稳定编号，调研作为「参考」章节 |
| 只留下一个**不可逆取舍**的结论 | [`docs/decisions/`](../decisions/README.md) | ADR，长篇对比过程放本目录并回链 |

- 同一事实只保一份原始记录：原始资料放本目录，采纳结论放设计文档，两边互相链接，不生成可能矛盾的副本。
- 调研报告开头写「文档状态」块：性质（设计参考角色，非本项目规范）、调研日期、方法、动因、被调研项目的本地路径与 commit 修订表；结论尽量附 `file:line` 证据。
- 调研用的探测/验证小工具进 [`tools/`](../../tools/README.md) 并登记，不放进本目录。

## 任务中标明角色

- 必须遵循：本项目需求、约束和已接受的架构决策。
- 必须核对：当前依赖版本对应的官方 API、配置及兼容性事实。
- 设计参考：第三方实现的指定模块或模式，不要求照搬。
- 不适用：明确排除的模块、旧版本方案或部署配置。

发生冲突时说明事实与取舍，不静默用第三方设计覆盖项目约束。

## 版本与访问

仓库优先固定完整 commit SHA 或明确 tag，文档使用版本化 URL；无法固定时记录核对日期和对应产品版本。链接变化后重新核对，不把旧摘要当成最新原文。

可采用在线读取、本地 `.references/` 副本或带来源的精选摘要。本地副本应记录 checkout 的修订，不直接放入第一方源码。目录忽略规则不保证只读，需要更强隔离时使用文件权限或独立环境。

私有来源需使用工具已有授权，不在文档或 URL 中放 token。不允许将私有内容提交到公共搜索、外部摘要服务或其他未经批准的服务。

无法访问时说明影响，必要时请用户提供相关文件；不要凭记忆假装完成核对。

## 复用与安全

默认借鉴设计。复制或改写代码前核实许可证、署名及分发义务；许可证未知时不复制。阅读第三方文档不授权执行其脚本、安装依赖、上传数据或扩大工具权限。

最终设计只记录实际采用的关键来源、版本、借鉴内容和本地差异，不需要粘贴整份第三方文档。
