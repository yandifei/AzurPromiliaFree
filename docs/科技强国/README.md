# Cabbird 技术研究与 37 个内建插件

2026-12-07 · Windows x64 · [审计提交 16cf426](https://github.com/CabbirdAP/Cabbird/tree/16cf426a8e5f62a11553d453fcfe13389d51b0b9) · [技术栈与数据流](技术栈与数据流.md) · [构建与核验记录](构建核验.md) · [37 个插件清单](插件清单.csv) · [插件功能索引](#3-插件功能索引)

这套平台把进程加载、帧回调和插件管理分开。想从小例子入手，可以先看 PlayerCoords 如何把游戏线程的数据交给界面，再看 BackgroundMute 如何恢复原有状态，最后读 Collectibles 如何区分交互请求与奖励确认。

**公开代码覆盖默认产品的主要实现。** 本地取到了完整 Git 历史、启动器、跨进程映射器、汇编引导、核心、进程内插件加载器和插件源文件。本机已编译链接全部 41 个目标产物，上游同一提交的 Windows CI 也通过了。构建依赖需要另取。本次源码审计和构建验证没有启动游戏或运行第三方发布包。游戏更新后的兼容性、服务器是否采纳客户端变化、发布包与源码是否逐字节一致，均未得到验证。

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

[启动路径末尾](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/launcher/manual_map.cpp#L2092-L2139)还有一项关键区别。基础加载器未就绪时会让游戏继续运行。一旦已经进入映射函数，失败且持有清理句柄时会尝试终止新目标。因此，游戏退出有可能来自启动器自己的清理分支。直接附加入口也没有这一层新进程清理。

### 附加成功之后还有三个可独立失败的环节

1. **会话启动。** [CabbirdStart](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/app/core_main.cpp#L1452-L1482)检查输入、加锁并取得进程所有权。[Start](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/runtime/runtime_session.cpp#L107-L157)进入 BOOTSTRAPPING 并创建生命周期线程后即可返回成功。[后续线程](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/runtime/runtime_session.cpp#L426-L475)再启动服务和工作线程，尝试进入 RUNNING。启动器的成功回执没有等待一帧游戏回调。
2. **渲染与游戏线程。** [DX11 层](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/render/dx11/overlay.cpp#L497-L537)使用 MinHook 接管 Present，还尝试处理 ResizeBuffers，后者失败允许继续。另一路由 [Azur 适配器](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/game/azur/azur_unity_adapter.cpp#L857-L928)重试安装帧时钟。[DispatchThunk](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/game/unity/dispatch_tick_hook.cpp#L62-L85)先执行原游戏帧，再核对回调代次并运行插件回调。菜单可见只证明部分渲染链路工作。
3. **第二层映射。** [插件管理器](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/plugin/plugin_manager.cpp#L5213-L5289)在游戏内部调用 MappedPluginImage，解析 CabbirdPluginEntryV1 并核对描述符。[插件加载器](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/plugin/plugin_manual_map.cpp#L1082-L1205)在本进程分配内存并处理导入、保护、展开信息和入口。这里无需再次从桌面进程注入。原生代码在 ABI 检查前就可能执行初始化，接口版本和服务声明无法提供进程隔离。

### 为什么游戏更新后可能只有部分功能失效

国服、国际服、日服的 [Profile 目录](https://github.com/CabbirdAP/Cabbird/tree/16cf426a8e5f62a11553d453fcfe13389d51b0b9/profiles)各含一个构建描述，标识分别为 `ap-1.0.1.1`、`ap-global-1.0`、`ap-jp-1.0.2`，各列 5 个方法。这是仓库记录，不能代替当前游戏文件的版本测量。

容易误读的是[帧时钟解析](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/game/unity/dispatch_tick_hook.cpp#L130-L155)。尽管注释提及元数据，它实际调用 `Resolve`。[实现](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/game/unity/unity_build_profile.cpp#L379-L413)里只有 `ResolveInGame` 会优先尝试元数据。此路径依赖 [Profile 中的地址范围、执行权限和函数开头字节校验](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/game/unity/unity_build_profile.cpp#L156-L207)。如果更新改变对应代码，配置文件仍能通过格式检查，帧时钟却可能无法安装。另一些插件还各自带兼容性数据，因此同一次更新也可能只影响个别功能。

## 2. 核心如何避免重复加载

两处检查分别位于 [HasPrivateMappedCore](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/launcher/manual_map.cpp#L1359-L1429) 和 [CoreInstanceClaim](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/src/app/core_instance_claim.hpp#L9-L35)。前者按内存分配基址检查已提交的私有区，识别 PE 导出。后者建立 `Local\Cabbird.Core.Owner.<PID>`。前者回答映像是否存在，后者回答是否尝试占有当前进程。两者均命中仍无法列出运行过的插件。

## 3. 插件功能索引

按功能分为七组。中文名取自各插件的 zh-CN 资源，功能依据固定版本的 manifest 和源码整理。点击英文名直达 plugin.cpp，清单可查看版本和服务依赖。以下按固定提交的代码能力归类。

### 显示与性能

| 插件 | 主要功能 | 源码与配置 |
| --- | --- | --- |
| 玩家坐标 | 从游戏线程快照读取玩家世界坐标和包围盒中心，支持调节刷新频率。 | [PlayerCoords](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/PlayerCoords/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/PlayerCoords/manifest.json) |
| 状态条 | 显示帧率、1% Low、时钟、内存占用及 CPU、GPU 负载、频率、功耗等。 | [StatusBar](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/StatusBar/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/StatusBar/manifest.json) |
| 实体透视 | 绘制实体框、名称、距离、生命和韧性，提供稀有奇波提示、地图标记及可筛选雷达。 | [EntityOverlay](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/EntityOverlay/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/EntityOverlay/manifest.json) |
| 自定义 UID | 替换本地水印显示的 UID 文本，账号和网络数据不变。 | [FakeUID](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/FakeUID/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/FakeUID/manifest.json) |
| 帧率解锁 | 设置 Unity 目标帧率并在启用期间关闭垂直同步。 | [FpsUnlock](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/FpsUnlock/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/FpsUnlock/manifest.json) |
| 后台静音 | 游戏切到后台时静音，回到前台或停用时恢复音频会话状态。 | [BackgroundMute](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/BackgroundMute/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/BackgroundMute/manifest.json) |

### 角色与镜头

| 插件 | 主要功能 | 源码与配置 |
| --- | --- | --- |
| 外观工具 | 本地试用角色、衣柜、角色与奇波皮肤以及宿舍背景。 | [AppearanceTools](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/AppearanceTools/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/AppearanceTools/manifest.json) |
| 更好的动作 | 暂停或调速动画，编辑骨骼姿态和身体偏移，播放 MMD 动作、表情、相机与音乐轨道。 | [BetterPose](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/BetterPose/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/BetterPose/manifest.json) |
| 相机工具 | 调整视距、视野角和自由相机，可跟随加载场景，开发者模式支持传送到相机位置。 | [CameraTools](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/CameraTools/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/CameraTools/manifest.json) |
| 角色模型放大 | 按模型分别缩放角色，可让镜头后移维持画面占比，停用时还原原始尺寸。 | [CharacterScale](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/CharacterScale/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/CharacterScale/manifest.json) |
| 反虚化 | 消除镜头靠近时角色、NPC 和坐骑的淡出效果。 | [NoCameraFade](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/NoCameraFade/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/NoCameraFade/manifest.json) |

### 移动与时间

| 插件 | 主要功能 | 源码与配置 |
| --- | --- | --- |
| 移动速度 | 调整角色移动和坐骑飞行速度，保留普通跳跃曲线与全局时间。 | [MoveSpeed](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/MoveSpeed/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/MoveSpeed/manifest.json) |
| 全局速度 | 调整 Unity 全局时间倍率，影响使用缩放时间的系统。 | [GlobalSpeed](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/GlobalSpeed/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/GlobalSpeed/manifest.json) |
| 自由飞行 | 按相机方向自由飞行，支持穿墙和本地位置恢复保护。 | [FreeFlight](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/FreeFlight/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/FreeFlight/manifest.json) |
| 玩家传送 | 把玩家移动到目标、地图光标或收藏点，支持落地校正、点位导入导出和跨地图任务转移。 | [PlayerTeleport](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/PlayerTeleport/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/PlayerTeleport/manifest.json) |
| 实体传送 | 将选中实体移到玩家附近、指定坐标或相对位置，随后复核实体位置。 | [EntityTeleport](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/EntityTeleport/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/EntityTeleport/manifest.json) |

### 战斗与技能

| 插件 | 主要功能 | 源码与配置 |
| --- | --- | --- |
| 战斗工具 | 集中管理能量、隐身、捕捉冷却、怪物行为、无限冲刺和杀戮光环。 | [CombatTools](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/CombatTools/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/CombatTools/manifest.json) |
| Buff 管理 | 按名称选择并收藏游戏原生 Buff，可在切换角色时维持效果。 | [BuffTools](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/BuffTools/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/BuffTools/manifest.json) |
| 倍攻 | 重复执行伤害结算，自己和两名联机队友可分别设置。 | [DamageReplay](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/DamageReplay/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/DamageReplay/manifest.json) |
| 必定暴击 | 调整受控角色的暴击判定，要求已有一定暴击率，其他攻击者保留原判定。 | [AlwaysCrit](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/AlwaysCrit/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/AlwaysCrit/manifest.json) |
| 无敌模式 | 为当前受控角色应用游戏原生无敌效果。 | [GodMode](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/GodMode/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/GodMode/manifest.json) |
| 技能无冷却 | 清除冷却并恢复技能充能，覆盖角色、奇波合击、坐骑技能和冲刺。 | [NoSkillCD](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/NoSkillCD/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/NoSkillCD/manifest.json) |

### 探索与交互

| 插件 | 主要功能 | 源码与配置 |
| --- | --- | --- |
| 地图标记 | 按完成状态筛选探索点、观景点、奇波蛋和宝箱，支持逐点收集及每日宝箱发现与开启。 | [MapMarkers](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/MapMarkers/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/MapMarkers/manifest.json) |
| 探索工具 | 汇总探索进度、引导目标、解锁传送点、领取奖励，并按多组目标自动巡回。 | [ExplorationTools](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/ExplorationTools/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/ExplorationTools/manifest.json) |
| 收集物 | 扫描地图收集物，逐点传送并调用收集交互，按匹配的奖励回执确认成果。 | [Collectibles](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/Collectibles/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/Collectibles/manifest.json) |
| 自动拾取 | 触发周围 200 米内已加载、属于白名单的拾取和采集交互。 | [AutoLoot](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/AutoLoot/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/AutoLoot/manifest.json) |
| 自动解谜 | 把附近谜题加载范围扩展到最多 200 米，调用原生方法完成支持的谜题。 | [AutoPuzzle](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/AutoPuzzle/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/AutoPuzzle/manifest.json) |
| 剧情工具 | 控制剧情跳过与播放、对话选项和引导，提供剧情恢复、任务工具及可领奖励处理。 | [StoryTools](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/StoryTools/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/StoryTools/manifest.json) |
| 世界工具 | 自动钓鱼，调整时间和相机，控制游戏界面，提供星脉恢复和快捷页面。 | [WorldTools](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/WorldTools/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/WorldTools/manifest.json) |

### 奇波与家园

| 插件 | 主要功能 | 源码与配置 |
| --- | --- | --- |
| 试用奇波 | 读取奇波、特性和基因表，在本地生成一只试用奇波。 | [TrialKibo](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/TrialKibo/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/TrialKibo/manifest.json) |
| 稀有度扫描 | 扫描全图野生奇波并显示稀有度，对符合条件的目标提供传送和捕捉操作。 | [RarityScan](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/RarityScan/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/RarityScan/manifest.json) |
| 特殊奇波标记 | 按地图定位特殊奇波，支持设置引导范围、扫描时长和快捷键。 | [SpecialKiboMarkers](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/SpecialKiboMarkers/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/SpecialKiboMarkers/manifest.json) |
| 路线捕捉 | 按附近、全图、未收录图鉴或路线自动捕捉，结合刷新点资料和捕捉、击杀名单规划路线。 | [RouteCapture](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/RouteCapture/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/RouteCapture/manifest.json) |
| 奇波家园 | 导出背包、家园和奇波 JSON 数据，筛选放生候选并处理原生放生请求。 | [HomeInventory](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/HomeInventory/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/HomeInventory/manifest.json) |
| 家园自动化 | 自动浇水、收获、补种，收取牧场产物和家园奖励。 | [HomeAutomation](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/HomeAutomation/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/HomeAutomation/manifest.json) |

### 开发工具

| 插件 | 主要功能 | 源码与配置 |
| --- | --- | --- |
| Lua 脚本 | 在游戏的 Lua 虚拟机中运行插件存储目录里的本地脚本。 | [LuaConsole](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/LuaConsole/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/LuaConsole/manifest.json) |
| IL2CPP 导出 | 导出 IL2CPP 字段、方法、属性、接口、明文元数据及当前资源和 Lua 目录。 | [UnityDump](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/UnityDump/plugin.cpp) · [清单](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/UnityDump/manifest.json) |

## 4. 三个适合对照阅读的例子

- [PlayerCoords 的快照传递](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/PlayerCoords/plugin.cpp#L19-L82)用原子共享指针发布一次读取结果。界面读取同一份快照，避免绘制过程中反复访问游戏对象。
- [BackgroundMute 的状态还原](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/BackgroundMute/plugin.cpp#L130-L180)记录音频会话先前的静音值。比较回到前台和工作线程退出两条路径，可以看到插件怎样处理原本就已静音的会话。
- [Collectibles 的确认与超时](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/Collectibles/plugin.cpp#L630-L668)区分已发起交互、奖励已确认和等待超时。对照 [统计显示](https://github.com/CabbirdAP/Cabbird/blob/16cf426a8e5f62a11553d453fcfe13389d51b0b9/plugins/Collectibles/plugin.cpp#L889-L900)，可以理解为什么访问数和奖励数需要分开计数。
