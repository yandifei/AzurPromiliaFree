# Cabbird 源码审计与国服风险评估

2026-12-07 · Windows x64 · [审计提交 16cf426](https://github.com/CabbirdAP/Cabbird/tree/16cf426a8e5f62a11553d453fcfe13389d51b0b9) · [构建与核验记录](构建核验.md) · [37 个插件清单](插件清单.csv) · [国服官方材料](官方证据.md)

**官方在技术上可以识别这套框架，公开材料无法证明官方已经部署了针对 Cabbird 的规则。** 最直接的证据来自启动器自身。它能在目标进程的私有内存中认出已经装入的核心，核心还会按进程号建立具名互斥量。即便未启用玩法插件，也可能出现框架层特征。识别框架、证明某个功能执行过、把证据关联到登录账号，是三个独立结论。

**公开代码覆盖默认产品的主要实现。** 本地取到了完整 Git 历史、启动器、跨进程映射器、汇编引导、核心、进程内插件加载器和插件源文件。本机已编译链接全部 41 个目标产物，上游同一提交的 Windows CI 也通过了。构建依赖需要另取。没有启动游戏、附加进程、登录账号或运行第三方发布包。游戏更新后的兼容性、服务器是否采纳客户端变化、发布包与源码是否逐字节一致，均未得到验证。

## 1. 谁在什么时候执行代码

```mermaid
flowchart TD
  A[桌面启动器] --> B[启动官方启动器并识别新游戏进程]
  B --> C[校验目标与核心 PE]
  D[可选开发工具 / 已有进程] --> C
  C --> E[在游戏进程中手动映射 Core]
  E --> F[汇编引导与 CabbirdStart]
  F --> G[异步 RuntimeSession]
  G --> H[DX11 渲染与界面]
  G --> I[Unity 帧回调与游戏服务]
  G --> J[插件管理器]
  J --> K[在同一进程映射已启用的原生插件]
  H --> L[绘制回调]
  I --> M[游戏线程任务]
  K --> L
  K --> M
```

### 入口有两条，默认交付只有一条启动路径

[桌面控制器](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/apps/launcher/main.cpp#L881-L922)把启动任务放入工作队列，交给 `LaunchAndManualMapRuntimeCore`。它会尝试结束同目录匹配的原有官方启动器，记录已存在的目标 PID，再创建官方启动器进程。因此，单击启动可能影响已经打开的启动器。[启动逻辑](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/launcher/manual_map.cpp#L1969-L2048)和[进程清理](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/launcher/manual_map.cpp#L485-L519)可核对这一副作用。

[目标识别](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/launcher/manual_map.cpp#L636-L700)排除旧 PID，核对实际获授的句柄权限和可执行文件名。随后校验同一用户、x64 架构和基础模块就绪状态，再把取得的句柄交给公共映射函数。进程名出现在列表中，不能证明跨进程操作已获授权。源码对保护软件的归因属于作者判断，权限不足本身无法确定原因。

[开发用命令行入口](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/injector/main.cpp#L234-L283)也支持对已有进程发起映射，经 [ManualMapRuntimeCore](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/launcher/manual_map.cpp#L1925-L1967)汇入同一实现。它受 [默认关闭的测试选项](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/cmake/CabbirdProject.cmake#L78-L81)和[目标定义](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/cmake/CabbirdApplications.cmake#L23-L65)控制。默认产物里没有独立开发注入器，符合构建配置。

### 第一层映射跨越进程边界

| 阶段 | 源码行为 | 为什么重要 |
| --- | --- | --- |
| 重复检查与输入验证 | [入口检查](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/launcher/manual_map.cpp#L1545-L1597)先查现有核心，再解析 PE、检查启动和异常桥导出，拒绝需要加载器分配静态 TLS 数据的映像 | 存在 TLS 回调和依赖静态 TLS 存储是两件事 |
| 构造内存映像 | [映射器](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/launcher/manual_map.cpp#L1598-L1675)分配目标内存、处理基址重定位、解析目标模块导入、写入映像并按节设置保护 | 由项目承担系统加载器通常执行的部分工作，不能仅靠常规模块列表判断核心是否存在 |
| 依赖与异常 | [依赖装载](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/launcher/manual_map.cpp#L1027-L1107)可调用远端 LoadLibraryW 补齐缺失依赖。核心的 C++ 抛出入口另有桥接，映射器会拒绝缺少预期导入的构建 | 看到 LoadLibraryW 不能推断核心 DLL 本身走常规加载。异常桥和 x64 栈展开表各有职责 |
| 引导 | [上下文准备](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/launcher/manual_map.cpp#L1676-L1864)传递运行目录、日志目录和启动结构，创建远端线程。[汇编](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/launcher/manual_map_remote.asm#L7-L102)按条件注册展开表、调用 TLS 回调、PE 入口和 CabbirdStart | PE 入口负责 CRT 等初始化。[DllMain](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/app/core_main.cpp#L1553-L1562)只做少量模块状态管理 |
| 回执与回滚 | [线程结果](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/launcher/manual_map.cpp#L1865-L1918)同时检查等待结果、上下文错误和退出码，成功后保留核心。启动失败时汇编尝试分离和注销 | 超时分支显式保留多块远端分配，无法把超时理解成目标已经恢复原状 |

[启动路径末尾](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/launcher/manual_map.cpp#L2092-L2139)还有一项关键区别。基础加载器未就绪时会让游戏继续运行。一旦已经进入映射函数，失败且持有清理句柄时会尝试终止新目标。因此，游戏退出有可能来自启动器自己的清理分支，单凭闪退不能归因于官方拦截或封号。直接附加入口也没有这一层新进程清理。

### 附加成功之后还有三个可独立失败的环节

1. **会话启动。** [CabbirdStart](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/app/core_main.cpp#L1452-L1482)检查输入、加锁并取得进程所有权。[Start](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/runtime/runtime_session.cpp#L107-L157)进入 BOOTSTRAPPING 并创建生命周期线程后即可返回成功。[后续线程](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/runtime/runtime_session.cpp#L426-L475)再启动服务和工作线程，尝试进入 RUNNING。启动器的成功回执没有等待一帧游戏回调。
2. **渲染与游戏线程。** [DX11 层](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/render/dx11/overlay.cpp#L497-L537)使用 MinHook 接管 Present，还尝试处理 ResizeBuffers，后者失败允许继续。另一路由 [Azur 适配器](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/game/azur/azur_unity_adapter.cpp#L857-L928)重试安装帧时钟。[DispatchThunk](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/game/unity/dispatch_tick_hook.cpp#L62-L85)先执行原游戏帧，再核对回调代次并运行插件回调。菜单可见只证明部分渲染链路工作。
3. **第二层映射。** [插件管理器](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/plugin/plugin_manager.cpp#L5213-L5289)在游戏内部调用 MappedPluginImage，解析 CabbirdPluginEntryV1 并核对描述符。[插件加载器](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/plugin/plugin_manual_map.cpp#L1082-L1205)在本进程分配内存并处理导入、保护、展开信息和入口。这里无需再次从桌面进程注入。原生代码在 ABI 检查前就可能执行初始化，接口版本和服务声明无法提供进程隔离。

### 为什么游戏更新后可能只有部分功能失效

国服、国际服、日服的 [Profile 目录](https://github.com/CabbirdAP/Cabbird/tree/16cf426a8e5f62a11553d453fcfe13389d51b0b9/profiles)各含一个构建描述，标识分别为 `ap-1.0.1.1`、`ap-global-1.0`、`ap-jp-1.0.2`，各列 5 个方法。这是仓库记录，不能代替当前游戏文件的版本测量。

容易误读的是[帧时钟解析](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/game/unity/dispatch_tick_hook.cpp#L130-L155)。尽管注释提及元数据，它实际调用 `Resolve`。[实现](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/game/unity/unity_build_profile.cpp#L379-L413)里只有 `ResolveInGame` 会优先尝试元数据。此路径依赖 [Profile 中的地址范围、执行权限和函数开头字节校验](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/game/unity/unity_build_profile.cpp#L156-L207)。如果更新改变对应代码，配置文件仍能通过格式检查，帧时钟却可能无法安装。另一些插件还各自带兼容性数据，因此同一次更新也可能只影响个别功能。

## 2. 官方能否按特征锁定

以下按证据能回答的问题排列。除[公开声明和隐私政策](官方证据.md)外，均为源码支持的技术可能性。没有官方客户端遥测、后台规则、命中样本或处罚日志可验证实际部署。

| 可观察信号 | 最多能支持什么判断 | 误判来源或限制 |
| --- | --- | --- |
| 磁盘文件、进程名、已知样本哈希 | 文件存在、程序运行或特定样本一致 | 下载、研究、编译都能留下文件，不能证明进入游戏 |
| 外部进程访问、远端内存写入、权限变化和线程执行 | 同一目标上连续发生时支持跨进程执行判断 | 调试器和诊断工具也有相似操作，单个事件归属较弱 |
| 私有内存中存在可解析 PE 与 CabbirdStart 导出 | 对该框架或派生版本的归属较强 | 需要可读且结构仍完整的映像。相同代码派生项目可能共享导出 |
| 按 PID 命名的 Core 互斥量 | 支持核心进入所有权申请阶段 | 名称可被其他程序创建，且存续期可能超过活跃会话 |
| Present、Unity Dispatch 入口变化和调用目标 | 能区分渲染层与游戏逻辑层的干预 | 录屏、显卡覆盖层也可能修改渲染调用，无法凭 Present 指认产品 |
| 日志、诊断管道、可选本地服务 | 可辅助核对版本、进程和时间线 | 受配置、初始化状态和留存影响。历史日志不能证明本次运行 |
| 后台位置、交互、战斗和收益记录 | 若服务器保留这些事件，可复核某次行为及其收益 | 无法单凭行为命名工具，需排除合法传送、同步修正、活动增益等情况 |

**最有价值的交叉验证**来自 [HasPrivateMappedCore](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/launcher/manual_map.cpp#L1359-L1429) 和 [CoreInstanceClaim](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/app/core_instance_claim.hpp#L9-L35)。前者按内存分配基址检查已提交的私有区，识别 PE 导出。后者建立 `Local\Cabbird.Core.Owner.<PID>`。前者回答映像是否存在，后者回答是否尝试占有当前进程。两者均命中仍无法列出运行过的插件。它们是 Cabbird 自身的防重逻辑，没有证据显示官方直接采用这段代码。

**账号归属还需要会话关联。** 在可信采集的前提下，客户端事件需要和同一游戏实例、启动时间、登录会话及服务端角色记录对应，还应处理 PID 复用、换号和共享设备。例如 [FakeUID](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/FakeUID/plugin.cpp#L73-L107)保存并提交的是显示文本，未见其改变服务器认证身份的证据。[PlayerTeleport](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/PlayerTeleport/plugin.cpp#L511-L541)会向宿主发请求并读取状态，服务调用成功同样不足以证明服务端接受了位移。两者的取证方式不同。

## 3. 如果运营方采取措施

国服已公开提到后台监控、玩家举报、扣除违规收益、冻结或封停账号，详见[官方证据](官方证据.md)。下面是可能的工程选择，顺序不代表已上线时间或触发阈值。

| 措施 | 预期效果 | 如何控制误伤 |
| --- | --- | --- |
| 收紧游戏进程访问权限并检查初始化完整性 | 使目标访问、写入或执行阶段失败 | 把兼容性拦截与处罚分开，为辅助功能、诊断工具提供复核渠道 |
| 关联私有映像、进程所有权和关键代码变化 | 区分一般覆盖层与特定框架活动 | 按客户端构建维护基线，记录命中证据和采集失败状态 |
| 由服务端核对移动、技能状态、交互前置条件和奖励唯一性 | 即使工具来源未知，也能拒绝不成立的状态变化 | 结合地图切换、合法技能、延迟重试和发奖流水重放核查 |
| 汇总举报、会话和收益记录，分级处理 | 对证据充分的违规行为追溯处理 | 保存可申诉的时间线，避免用单个文件、设备或渲染信号直接定责 |

没有可用于估计检出率、处罚概率或追溯周期的分母。仅克隆和编译不能证明游戏内使用。反过来，界面隐藏、未启用玩法插件或暂时未收到处罚，也不能证明运行框架符合国服规则。
