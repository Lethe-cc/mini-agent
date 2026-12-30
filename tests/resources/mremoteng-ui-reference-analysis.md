# mRemoteNG 界面设计参考分析

本文记录对 mRemoteNG 连接树、属性面板和连接交互实现的源码分析，并给出将这些设计适配到 Mini Remote Client（MRC）的建议。目标是借鉴信息架构和交互，不复制 mRemoteNG 的 WinForms 控件或全部功能。

## 分析范围

- 参考项目：[`mRemoteNG/mRemoteNG`](https://github.com/mRemoteNG/mRemoteNG)
- 分析版本：`7621cfce`（本地分析时的 HEAD）
- 当前项目：C++20、Dear ImGui、GLFW/OpenGL 的 SSH 终端与 SFTP 客户端
- 本文仅为设计分析；不代表界面功能已实现。

## mRemoteNG 的界面组成

截图中左侧的 Connections 和 Config 实际上是两个独立的可停靠面板，主窗口将它们安排在左侧；右侧是连接会话的标签页。树的选中项驱动 Config 属性面板显示对应对象。

```text
┌───────────────────┬──────────────────────────────────────────┐
│ Connections       │ 会话标签页                                │
│ 工具栏 / 搜索      ├──────────────────────────────────────────┤
│                   │ 当前终端                                  │
│ 分组和连接树       │                                          │
├───────────────────┤                                          │
│ Config            │                                          │
│ 选中项属性         │                                          │
└───────────────────┴──────────────────────────────────────────┘
```

主窗体通过 DockPanel 将 Tree 和 Config 放在左侧，并将错误/信息面板设为底部自动隐藏：[frmMain.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/UI/Forms/frmMain.cs)、[ConnectionTreeWindow.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/UI/Window/ConnectionTreeWindow.cs)。

## 从源码观察到的设计

### 1. 树形数据与树控件分离

`ConnectionTreeModel` 管理根节点和集合变化通知；`ContainerInfo` 通过 `Children` 形成文件夹层级，连接与文件夹共用 `ConnectionInfo` 节点体系。树控件绑定模型，负责显示、选择、拖放、展开/折叠和节点操作。

- [ConnectionTreeModel.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Tree/ConnectionTreeModel.cs)
- [ContainerInfo.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Container/ContainerInfo.cs)
- [ConnectionTree.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/UI/Controls/ConnectionTree/ConnectionTree.cs)

这种分层使连接树的排序、重命名、文件夹操作和持久化针对同一份模型，而不是分别维护 UI 行与连接记录。

### 2. 树操作和连接动作

Connections 面板提供添加连接、添加文件夹、展开/折叠、排序、收藏和搜索。连接节点可按设置在单击或双击时打开；键盘 Enter 也能打开选中节点。右键菜单提供连接/断开、复制主机名、重命名、删除、复制节点及其他操作。

- 面板工具栏、搜索、单/双击行为：[ConnectionTreeWindow.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/UI/Window/ConnectionTreeWindow.cs)
- 树节点新增、复制、重命名、删除：[ConnectionTree.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/UI/Controls/ConnectionTree/ConnectionTree.cs)
- 右键菜单：[ConnectionContextMenu.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/UI/Controls/ConnectionContextMenu.cs)
- 由节点发起会话：[ConnectionInitiator.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/ConnectionInitiator.cs)

### 3. 状态图标及选择联动

树节点图标区分文件夹、根节点、协议类型和连接状态。连接打开后会在连接图标上叠加状态标记；状态根据连接对象的打开会话集合计算。

选择树节点时，树控件将该对象传给 Config 面板；Config 再将选中对象设置为属性网格的数据源。

- 状态图标：[StatusImageList.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/UI/StatusImageList.cs)
- 树选择更新属性面板：[ConnectionTree.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/UI/Controls/ConnectionTree/ConnectionTree.cs)
- 属性面板选中对象：[ConfigWindow.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/UI/Window/ConfigWindow.cs)

### 4. 属性按对象和协议调整

属性面板不是一组固定字段。它基于选中连接的属性动态显示字段，并依据协议隐藏不适用项；还支持普通属性、继承属性、默认连接属性等视图。属性变更后会更新相关字段，例如协议变化时重设默认端口。

- 属性过滤及视图：[ConnectionInfoPropertyGrid.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/UI/Controls/ConnectionInfoPropertyGrid/ConnectionInfoPropertyGrid.cs)
- Config 面板模式和同步：[ConfigWindow.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/UI/Window/ConfigWindow.cs)

MRC 目前只有 SSH 连接，因此第一版属性面板只需呈现并编辑其已有字段，不需要照搬协议过滤、继承和默认属性系统。

### 5. 持久化与编辑保存

mRemoteNG 的连接结构可递归序列化为 XML；它也支持其他数据提供方式。保存策略通过模型属性/集合变化事件触发，而不是由每个控件单独负责写文件。

- XML 序列化：[XmlConnectionsSerializer.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Config/Serializers/ConnectionSerializers/Xml/XmlConnectionsSerializer.cs)
- 编辑保存监听：[SaveConnectionsOnEdit.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Config/Connections/SaveConnectionsOnEdit.cs)

## 对 MRC 的适配建议

### 界面布局

在 MRC 的 ImGui 主窗口中实现单个左侧栏和现有右侧标签区，不引入 WinForms 或 DockPanel：

1. 左侧栏上部为连接树，包含简洁工具栏、搜索框、分组和连接节点。
2. 左侧栏下部为可编辑属性区，通过 ImGui 分隔条调整树区与属性区高度。
3. 左侧栏与右侧会话区之间使用可拖动分隔条调整宽度；提供隐藏/显示左栏的入口。
4. 右侧保留现有 SSH/本地会话标签及 Terminal/Files 页面，不改变会话终端的核心交互。

### 连接树交互

- 分组和连接都由一份共享的树模型表示；树绘制只是该模型的视图。
- 双击 SSH 连接节点时创建会话标签并使用节点中的连接设置自动发起连接。
- 右键菜单提供新增文件夹、新增连接、重命名、删除和连接/打开。
- 选择连接节点时，左下属性区显示并编辑名称、主机、端口、用户名、认证方式和密钥路径。
- 节点状态图标与实际会话状态同步；断开或连接失败时及时更新。
- 保留现有 `+ New connection`、本地 PowerShell/WSL 标签创建路径，避免新面板取代已有能力。

### 数据与保存

目前的保存连接列表是扁平记录，包含主机、端口、用户名、认证方式和密钥路径；保存逻辑位于 `Session`，而界面 Tab 和会话由 `App` 管理：

- [app.hpp](../../src/app.hpp)
- [app.cpp](../../src/app.cpp)

引入树形导航后，建议由 `App` 维护唯一的连接树模型，避免不同 Session 各自加载、保存一份连接清单。模型变更后统一持久化；连接 Tab 持有其会话状态，树节点负责可复用的连接配置。

保存格式需要兼容已有 `saved_connections.txt`：将旧的扁平条目导入根分组；新格式应明确版本，并保存文件夹层级、连接名称、连接字段和必要的展开状态。具体采用扩展现有 quoted 行格式还是单独的结构化文件，可在实现时结合当前解析器和错误处理方式确定。迁移时不要静默丢弃无法识别的记录。

连接树不应保存明文密码。密码继续在用户连接时输入；密钥路径可以作为连接配置保存，私钥内容和 passphrase 不应写入此列表。

## 建议的实现顺序

1. 定义共享的分组/连接模型及加载保存逻辑，先验证旧列表导入和新格式往返。
2. 绘制左侧树、文件夹展开状态、搜索、选中态和基础工具栏。
3. 添加右键菜单及双击连接流程，将已保存连接配置转换为现有 Session 表单字段并启动连接。
4. 增加选择联动的可编辑属性面板，验证保存、重命名以及节点删除后选择状态正确。
5. 接入真实连接状态图标，调整左右与上下分隔比例，并验证窄窗口和 UI 缩放。

## 验收关注点

- 旧版保存连接可以加载到根分组，且连接字段不丢失。
- 创建/重命名/移动分组及连接后，重启仍保留结构。
- 双击连接可创建标签并连接；本地终端标签和已有标签切换行为不受影响。
- 连接属性编辑后能更新树标签与持久化数据；删除或重命名节点不影响已打开会话。
- 连接/断开/失败状态的树图标能正确更新。
- 不持久化明文密码、私钥内容或 passphrase。
- 左栏可调整大小、可隐藏；小窗口下终端区域仍可使用。

## 多协议支持分析：SSH、RDP、VNC

### 统一抽象：配置共享，协议执行分开

mRemoteNG 在连接记录中保存公共身份字段（名称、主机、端口、用户名等）和多组协议专属属性。`Protocol` 是枚举值，属性通过协议注解标记适用范围；Config 属性网格据此只显示当前协议相关字段。默认端口同样由协议映射决定。

- 协议枚举：[ProtocolType.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/ProtocolType.cs)
- 公共记录与协议属性：[AbstractConnectionRecord.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/AbstractConnectionRecord.cs)
- 协议默认端口：[ConnectionInfo.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/ConnectionInfo.cs)
- 属性网格过滤：[ConnectionInfoPropertyGrid.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/UI/Controls/ConnectionInfoPropertyGrid/ConnectionInfoPropertyGrid.cs)

连接打开时，`ConnectionInitiator` 统一创建会话容器、处理外部凭据读取、构造界面控制器、绑定通用事件，再调用具体协议实例的初始化和连接。协议实例都继承 `ProtocolBase`，但协议实现和内部视图由具体类负责。

- 工厂分发：[ProtocolFactory.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/ProtocolFactory.cs)
- 通用生命周期与事件：[ProtocolBase.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/ProtocolBase.cs)
- 创建/初始化/连接顺序：[ConnectionInitiator.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/ConnectionInitiator.cs)

简化后的调用关系：

```text
Connection tree node
       │ (Protocol + shared and protocol-specific settings)
       ▼
ConnectionInitiator ── creates tab/container and wires lifecycle events
       │
       ▼
ProtocolFactory ── selects SSH / RDP / VNC implementation
       │
       ├── SSH → PuTTY process hosted in the connection panel
       ├── RDP → version-selected Microsoft Remote Desktop ActiveX control
       └── VNC → VncSharpCore RemoteDesktop control
```

### SSH：PuTTY 后端，终端嵌入会话面板

SSH1/SSH2 的工厂分支创建 `ProtocolSSH1` / `ProtocolSSH2`，二者继承 `PuttyBase`；SSH2 默认端口为 22。`PuttyBase.Connect` 组装 PuTTY 命令行并启动外部进程，再把 PuTTY 窗口嵌入当前连接的 UI 容器。它能沿用已命名 PuTTY Session 设置，也可传入用户名、端口、密码、私钥和额外 SSH 参数。

- SSH2 类型：[Connection.Protocol.SSH2.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/SSH/Connection.Protocol.SSH2.cs)
- PuTTY 创建与宿主嵌入：[PuttyBase.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/PuttyBase.cs)
- SSH 专属字段包括 PuTTY Session、SSH options 和终端后端：[AbstractConnectionRecord.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/AbstractConnectionRecord.cs)

凭据路径比简单命令行拼接复杂：凭据可由外部提供程序读取；可用密码通过命名管道交给 PuTTY，而不是直接拼入参数；外部提供的私钥可临时写入文件，并在进程退出时清理。连接模型还允许指定 SSH tunnel 连接，由启动流程先建立隧道再打开目标会话。

**对 MRC 的启示：** MRC 已有原生 SSH/libssh2、终端模拟、SFTP 和主机密钥验证，没必要为 SSH 改用 PuTTY。应保留现有 SSH 实现及其安全检查，把它包装成统一会话/状态接口；SSH 仍然拥有 Terminal、Files、known-hosts 和 SFTP 等专属能力。

### RDP：Windows ActiveX 控件和版本工厂

RDP 工厂根据连接配置中的 RDP 版本构造不同的 `RdpProtocol` 子类。`Highest` 会依次检查本机可用的客户端版本，选择可支持的版本；RDP 默认端口为 3389。RDP 会创建 Microsoft Remote Desktop ActiveX 控件并嵌入会话容器，通过控件事件报告 Connecting、Connected、登录完成、错误和断开等状态。

- 版本工厂：[RdpProtocolFactory.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/RDP/RdpProtocolFactory.cs)
- ActiveX 控件生命周期、凭据和分辨率：[RdpProtocol.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/RDP/RdpProtocol.cs)
- 不同版本的控件子类：[RdpProtocol7.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/RDP/RdpProtocol7.cs)、[RdpProtocol8.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/RDP/RdpProtocol8.cs)
- RDP 属性字段：[AbstractConnectionRecord.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/AbstractConnectionRecord.cs)

RDP 的配置远超主机、端口、用户名：凭据和网关、RDP 版本、认证/Restricted Admin/Remote Credential Guard、显示分辨率与自动缩放、剪贴板/磁盘/音频等重定向都可能参与启动。工厂还会给不同版本配置不同的 ActiveX 类型和能力。UI 也提供 RDP 专属的全屏、智能缩放、视图模式等会话动作。

**对 MRC 的启示：** RDP 不是“另一个 SSH 终端”。若要支持，需选择可用的 RDP 客户端库/系统 API，定义桌面画面控件、鼠标键盘输入、缩放和全屏交互，并单独处理凭据、授权/证书提示及重连状态。Windows ActiveX 的做法与 MRC 当前跨平台的 ImGui/GLFW 窗口并不直接兼容，不能只调用一个通用连接函数就认为已完成 RDP。

### VNC：独立远程桌面控件

VNC 分支创建 `ProtocolVNC`，使用 `VncSharpCore.RemoteDesktop` 控件；默认端口为 5900。初始化阶段设置目标端口，连接时先对主机端口做限时探测，再启动 VNC 连接。密码通过控件的密码回调提供；连接成功/丢失事件更新通用连接状态。已有的交互包括 view-only、智能尺寸、特殊按键、剪贴板同步和全屏刷新。

- VNC 协议实现：[Connection.Protocol.VNC.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/VNC/Connection.Protocol.VNC.cs)
- VNC 字段及默认值：[AbstractConnectionRecord.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/AbstractConnectionRecord.cs)、[ConnectionInfo.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/ConnectionInfo.cs)
- VNC 标签动作：[ConnectionWindow.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/UI/Window/ConnectionWindow.cs)

源码中还有一个值得注意的限制：压缩、编码、认证模式和代理等 VNC 属性虽有记录与序列化定义，但在 `AbstractConnectionRecord` 中标记为 `Browsable(false)`；同一代码附近也注明这些属性可能没有接入 VNC 协议或属性 UI。也就是说，模型里存在配置字段不一定意味着实际协议实现会使用它们。

**对 MRC 的启示：** VNC 同样需要远程桌面像素画面、键鼠输入和专用画面控件，不能复用 MRC 的 VT 终端模拟器；需另行选择 VNC 客户端库并验证其认证/加密能力、服务器兼容性及剪贴板行为。属性面板应只展示已经真正接入的 VNC 选项，未实现项要隐藏或明确标记，避免保存了却不起作用。

### 三种协议的差异对照

| 维度 | SSH | RDP | VNC |
| --- | --- | --- | --- |
| mRemoteNG 后端 | PuTTY / PuTTYNG 进程 | Microsoft Remote Desktop ActiveX，按版本选择 | VncSharpCore `RemoteDesktop` |
| 默认端口 | 22（SSH2） | 3389 | 5900 |
| 会话内容 | 终端；可另有 SFTP、隧道、命令 | 远程 Windows 桌面 | 远程桌面画面 |
| 常见专属配置 | SSH 版本、PuTTY Session、SSH options、终端后端、凭据/密钥 | RDP 版本、网关、身份验证、分辨率、设备重定向 | 密码、view-only、缩放；部分更深配置当前未显示或未接入 |
| 当前活动反馈 | PuTTY 进程窗口及退出事件 | ActiveX 控件的连接/登录/错误事件 | VNC 控件的连接完成/丢失事件 |
| 对 MRC 的主要成本 | 已具备核心 SSH/终端/SFTP 能力 | 新增远程桌面控件、输入、缩放、平台集成 | 新增 VNC 解码/渲染、键鼠、认证与兼容性 |

这里的端口是 mRemoteNG 当前源码中的默认值，不应假设远端服务一定使用默认端口；每条连接仍可配置端口。

## 如果 MRC 后续增加 RDP/VNC

### 建议的数据模型

把“连接身份/树节点”与“协议设置”分开。概念上可使用：

```text
ConnectionProfile
  id, parent_id, display_name
  protocol: ssh | rdp | vnc
  host, port, username
  protocol_settings: typed settings for the selected protocol

SshSettings
  auth method, private-key path, SSH options, known-host policy

RdpSettings
  display size, scaling, gateway/authentication options

VncSettings
  view-only, scaling, supported authentication options
```

`protocol_settings` 应使用有类型的协议分支（例如 `std::variant`），而不是无约束的键值表或把大量 SSH/RDP/VNC 字段混进同一个表单。协议枚举变更时，应从该分支刷新属性面板，并用对应默认端口；改协议前应明确如何处理旧协议专属设置，避免字段被静默重解释。

### 建议的运行时边界

共享层只负责连接标签、名称、连接状态、通用错误与生命周期；协议适配层负责连接/断开及协议控制；展示层按能力选择不同内容：

```text
Connection profile
       │
       ▼
Protocol adapter ── Connect / Disconnect / status / protocol actions
       │
       ├── SSH adapter → existing terminal + SFTP views
       ├── RDP adapter → remote desktop view
       └── VNC adapter → remote desktop view
```

SSH 当前 `Session` 紧密包含 `Remote`、`Terminal` 和 SFTP 页面，不宜把 RDP/VNC 的显示解码塞入 `Terminal`。可让 Tab 持有协议会话类型与对应 view；共用 Tab 标题/关闭/连接状态，保留各协议的专属控件和动作。RDP/VNC 不应显示无意义的 Files 标签，SSH 则继续提供 Files。

### 建议推进顺序

1. 先完成当前的连接树和 SSH 属性编辑，但将连接配置与 Tab 会话状态分开。
2. 定义协议 ID、默认端口、配置分支和持久化兼容规则；此阶段仍只启用 SSH。
3. 抽取最小的连接生命周期接口，并确认 SSH 的 host-key 拒绝、断开清理和 SFTP 生命周期仍然正确。
4. 在选定 RDP/VNC 库并通过平台与许可证评估后，一次实现一种协议，包括桌面 view、输入、缩放、凭据提示、错误/断开和测试。
5. 最后将协议设置接入属性面板与保存文件；只暴露该协议真正实现的选项。

**结论：** mRemoteNG 支持多协议的关键不只是连接树上的 `Protocol` 下拉框，而是“统一连接记录与会话生命周期 + 按协议选择独立实现、配置字段、视图和事件处理”。MRC 可借鉴这层架构，但 SSH 的终端/SFTP、RDP 桌面和 VNC 桌面必须维持不同的运行时与 UI 边界。

## 其他协议分析

`ProtocolType` 中除 SSH、RDP、VNC 外，还包含传统终端协议、Web 页面、本地/远程命令行、第三方远程控制及外部程序等类型。它们并不都属于同一种“网络协议”：有些只是复用终端控件，有些直接启动本机程序，另一些则由插件提供实现。

### Telnet、Rlogin、RAW：复用 PuTTY 进程宿主

这三种协议与 SSH 一样继承 `PuttyBase`，通过 PuTTY/PuTTYNG 进程建立连接并嵌入会话面板，但指定的传输模式不同：

- Telnet：默认端口 23，使用 `Putty_Protocol.telnet`。
- Rlogin：默认端口 513，使用 `Putty_Protocol.rlogin`。
- RAW：默认端口 23，使用 `Putty_Protocol.raw`，不进行 Telnet/SSH 等应用层握手。

源码：[ProtocolTelnet](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/Telnet/Connection.Protocol.Telnet.cs)、[ProtocolRlogin](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/Rlogin/Connection.Protocol.Rlogin.cs)、[RawProtocol](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/RAW/RawProtocol.cs)、[PuttyBase](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/PuttyBase.cs)。

它们复用进程托管和终端显示层，但连接语义、认证方式和安全特性并不等价于 SSH。Telnet/Rlogin 不应被 UI 标成安全连接；RAW 则要由目标服务自行定义上层通信。对 MRC 来说，目前没有必要仅为“协议数量更多”而实现这些模式；若有明确使用场景，应分别确定明文风险提示、身份验证行为及 SSH host-key 校验是否不适用。

### HTTP/HTTPS：嵌入网页浏览器

HTTP 与 HTTPS 共用 `HTTPBase`，不是终端会话。它们在会话容器内加载 `WebBrowser` 或 WebView2（Edge Chromium）控件；默认端口分别为 80 和 443。WebView2 模式为每个连接实例创建独立的用户数据目录，并在连接关闭后清理临时目录。浏览器页面标题还可以更新标签标题。

- 公共浏览器实现：[HTTPBase](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/Http/Connection.Protocol.HTTPBase.cs)
- 协议及端口：[ProtocolHTTP](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/Http/Connection.Protocol.HTTP.cs)、[ProtocolHTTPS](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/Http/Connection.Protocol.HTTPS.cs)
- 浏览器引擎配置：[AbstractConnectionRecord.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/AbstractConnectionRecord.cs)

对 MRC 而言，若要加入 Web 页面类型，应视为嵌入式浏览器 Tab，而非 SSH Session；需要评估浏览器运行时依赖、每连接的 Cookie/Profile 隔离、弹窗导航策略与清理行为。当前 MRC 的目标是 SSH/SFTP 客户端，因此无需为复刻连接树而引入 WebView 依赖。

### PowerShell、WSL、Terminal：本机进程或 OpenSSH 客户端

这组类型使用 Windows `ConsoleControl` 承载控制台子进程，再把窗口嵌入会话容器。它们与 mRemoteNG 的 SSH/PuTTY 路径不同，也不使用其 RDP/VNC 桌面协议控件。

- **PowerShell**：主机为空或 `localhost` 时启动本地 `pwsh.exe`；有主机时生成脚本并尝试用 PowerShell Remoting 的 `Enter-PSSession` 登录。默认端口字段为 5985。当前实现将凭据插入启动参数；MRC 若实现类似流程，应单独设计凭据传递，避免照搬明文命令行参数。实现：[ProtocolPowerShell](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/PowerShell/Connection.Protocol.PowerShell.cs)。
- **WSL**：本机启动 `wsl.exe`，主机字段用作发行版名称、用户名字段传给 `-u`；不使用传统网络端口，默认端口为 0。实现：[ProtocolWSL](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/WSL/Connection.Protocol.WSL.cs)。
- **Terminal**：主机为空或 `localhost` 时启动本地命令处理器；有远端主机时启动系统 OpenSSH `ssh.exe`，默认端口 22。远程参数直接传给 `ssh.exe`，没有经过 shell，并对主机/用户名 token 做限制；SSH1/SSH2 连接若选择 Windows Terminal 后端，也会经工厂切到这一实现。实现：[ProtocolTerminal](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/Terminal/Connection.Protocol.Terminal.cs)、[ProtocolFactory](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/ProtocolFactory.cs)。

这些类型说明 `Protocol` 在 mRemoteNG 里同时承担“连接方式”和“会话启动目标”的作用；WSL/本地 Shell 甚至不是远程网络协议。MRC 已有自己的本地 PowerShell/WSL 实现，后续模型应明确区分本地会话与远程 SSH 配置，避免将发行版名、SSH 主机和协议端口混为一类。

### AnyDesk：发现并嵌入第三方远程控制程序

AnyDesk 实现会在常见安装路径或 `PATH` 中查找 `AnyDesk.exe`，要求 Hostname 字段为 AnyDesk ID/别名，然后启动本机程序并尝试将其窗口嵌入连接容器。其客户端侧默认端口为 0，因为它不通过该连接记录的传统主机端口建立会话。若提供密码，代码通过 AnyDesk 命令行选项和标准输入传递；进程/窗口关闭会参与会话清理。

源码：[ProtocolAnyDesk.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/AnyDesk/ProtocolAnyDesk.cs)。

这不是 MRC 可直接复用的远程桌面协议实现；它依赖用户本机安装的第三方应用、该应用的 CLI 行为及窗口嵌入兼容性。若未来纳入类似功能，应把它归类为外部集成，并将外部程序存在、启动失败和窗口不可嵌入作为独立状态处理。

### Apple Remote Desktop（ARD）：协议插件入口

ARD 在核心协议枚举和工厂中有类型，但工厂不会直接 new 一个独立的 ARD 协议实现，而是从插件服务查找提供者；没有已加载的 provider 时显式报错。当前仓库中的 ARD provider 返回 `ProtocolVNC`，所以它复用了 VNC 控件/协议代码，而不是单独的核心传输实现。

- 核心工厂调用插件：[ProtocolFactory.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/ProtocolFactory.cs)
- Provider 接口：[IProtocolProviderPlugin.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/IProtocolProviderPlugin.cs)
- Provider 查找：[PluginService.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Plugins/PluginService.cs)
- 当前 ARD provider：[ArdProtocolPlugin.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG.Plugins.ARD/ArdProtocolPlugin.cs)

这个例子展示了协议扩展点：核心层定义协议 ID 和 provider 接口，插件负责提供实例；插件属性也可以按支持的协议过滤。MRC 暂不需要完整插件框架；若将来确实要允许第三方接入，应先稳定连接配置、会话生命周期及 UI 能力接口，再设计插件 ABI。

### External Tool（IntApp）：把已配置程序作为会话

IntApp 根据连接的 `ExtApp` 名称从外部工具服务取配置。工具可选择嵌入式启动，参数会基于连接记录解析，并尝试将其进程窗口嵌入会话；如果配置为不集成，则只启动外部工具，不创建真正的嵌入会话。

源码：[IntegratedProgram.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/IntegratedProgram.cs)、[ProtocolFactory.cs](https://github.com/mRemoteNG/mRemoteNG/blob/7621cfce/mRemoteNG/Connection/Protocol/ProtocolFactory.cs)。

IntApp 适合作为“工具启动器”理解，不应和 SSH/RDP/VNC 这类协议放在同一个能力预期里：连接成功可能只表示程序已启动，而不是远端服务已完成协议握手。MRC 若只需要可复用连接配置，暂时没有必要将本机任意进程集成进会话标签。

### 其他类型总览

| 类型 | 默认端口 | 实际实现方式 | 是否远程网络会话 |
| --- | ---: | --- | --- |
| Telnet | 23 | PuTTY/PuTTYNG 子进程 | 是 |
| Rlogin | 513 | PuTTY/PuTTYNG 子进程 | 是 |
| RAW | 23 | PuTTY/PuTTYNG 子进程 | 是，原始传输 |
| HTTP | 80 | 内嵌 WebBrowser/WebView2 | 是，网页导航 |
| HTTPS | 443 | 内嵌 WebBrowser/WebView2 | 是，网页导航 |
| PowerShell | 5985 | 本地 pwsh 或远程 PowerShell Remoting | 取决于主机字段 |
| WSL | 0 | 本地 `wsl.exe` 发行版/用户 | 否 |
| Terminal | 22 | 本地 shell 或 Windows OpenSSH `ssh.exe` | 取决于主机字段 |
| AnyDesk | 0 | 本机 AnyDesk 程序和窗口嵌入 | 通过第三方服务，不直接用此端口 |
| ARD | VNC 默认值 | 插件 provider；当前 provider 返回 VNC 实现 | 是，复用 VNC |
| IntApp | 0 | 已配置本机外部工具 | 取决于外部程序 |

这里的默认端口只描述 mRemoteNG 连接记录的默认值；0 表示本地/外部工具或该类型没有传统端口字段语义，并不表示底层服务必然没有网络通信。

### 对 MRC 多协议范围的影响

这些“其他协议”进一步说明 mRemoteNG 的 `Protocol` 枚举是一个通用连接类型注册表，不是所有分支都应该塞进同一连接表单或终端视图。对于 MRC，可按明确需求分期：

1. **当前优先**：SSH 远程会话 + 现有本地 PowerShell/WSL 会话。
2. **网络终端扩展**：若确有设备管理需求，再评估 Telnet；UI 必须明确告知其传输安全性，不把它冒充为 SSH。
3. **远程桌面**：RDP/VNC 使用单独桌面 view，并先解决渲染、输入和平台依赖。
4. **浏览器/外部程序/插件**：仅在目标用户需要时再引入；它们带来运行时隔离、外部进程治理或插件兼容性问题，和连接树 UI 本身无关。

最小可维护的协议体系应区分 `RemoteTransport`、`LocalShell`、`EmbeddedWeb` 与 `ExternalApplication` 等会话能力。至少应通过类型或 capability flags 明确“是否网络连接、是否有终端、是否有文件页、是否支持断开/重连、如何报告 ready/exit”，而不是假设每种类型都实现 SSH 式的 `connect + terminal`。
