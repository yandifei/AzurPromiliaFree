# 《蓝色星原：旅谣》游戏模组调查

核对日期为 2026 年 12 月 1 日。本文以 AzurLua 0.2.19 的在线目录、各模组的发布版资料，以及 Cabbird 1.1.0 的发布说明和源码为依据。AzurLua 目录中的 9 个模组均有独立发布的 ZIP，GitHub 资产页公布的 SHA-256 与目录逐项一致。本次调查未在游戏客户端逐项运行。 [AzurLua 发布页](https://github.com/horizon8964/AzurLua/releases/tag/v0.2.19) · [模组目录](https://github.com/horizon8964/AzurLua/blob/main/catalog/mods.json) · [Cabbird 发布页](https://github.com/CabbirdAP/Cabbird/releases/tag/v1.1.0)

## AzurLua 在线目录

AzurLua 是 Windows 客户端的 Lua 模组加载器。安装包本身的模组列表为空。下表的 9 个模组都可以在管理器的 **获取模组** 窗口下载，也可以下载各自发行页上的模组 ZIP，再通过 **导入 Lua 模组** 导入。新导入的模组默认关闭，需要回主列表勾选启用。 [加载器安装与使用说明](https://github.com/horizon8964/AzurLua#readme)

| 模组 | 模块 ID | 用途与范围 | 版本说明 |
| --- | --- | --- | --- |
| 第一人称 | `camera.firstperson` | 默认 **F7** 切换第一／第三人称。第一人称可调视野、眼位高度、水平前移和机位稳定。默认 **F9** 独立切换 HUD，在两种视角中都可用，也可以同时隐藏世界标记、名字和血条。旧独立 `hud.hide` 的功能已合并。 | [0.1.2](https://github.com/horizon8964/AzurLua-FirstPerson/blob/v0.1.2/README.md) |
| 角色反虚化 | `camera.nofade` | 镜头贴近或从上方看时，自己的角色和宿舍人物保持可见，原有物理碰撞保留。退出宿舍后恢复大世界 NPC 的原有遮挡行为。 | [0.1.2](https://github.com/horizon8964/AzurLua-NoFade/blob/v0.1.2/README.md) |
| UID 与玩家名称 | `uid.display` | 隐藏或替换本机显示的 UID，也能替换本机显示的玩家名，适合截图和录屏。真实账号标识保持原样。0.2.4 通过缓存减少重复扫描 UI。 | [0.2.4](https://github.com/horizon8964/AzurLua-UID/blob/v0.2.4/README.md) |
| 部件显隐 | `parts.hide` | 默认 **F10** 打开编辑器，点选头饰、飘带等部件切换显隐。编辑模式冻结角色、切换为黑色背景并启用自由相机。每个角色的每套装扮有 5 个命名预设位，能编辑的部件取决于模型。 | [0.8.4](https://github.com/horizon8964/AzurLua-PartsHide/blob/v0.8.4/README.md) |
| 本地皮肤装扮 | `wardrobe.local` | 给当前队伍角色试穿客户端已有的皮肤，部分皮肤还有专属技能表现。作者实测涂山小玉「桃兔绮乐」和阿比「羽梦颂歌」。账号皮肤拥有状态保持原样。 | [0.1.2](https://github.com/horizon8964/AzurLua-Wardrobe/blob/v0.1.2/README.md) |
| 试用编队 | `trial.party` | 在已有队员的位置上试用其他角色，最多配置 3 个位置，可设置等级、临阶、定弦和五槽装备。默认 **F8** 应用或还原。账号角色拥有状态保持原样。服务端最终伤害计算仍待验证。 | [0.3.4](https://github.com/horizon8964/AzurLua-TrialParty/blob/v0.3.4/README.md) |
| 载具本地试用 | `vehicle.local` | 选择客户端已有模型，体验地面骑乘或飞行，默认 **T** 下车。作者当时从客户端识别出 16 个模型，实测了神辉圣蒜鸟和砂糖面团号。 | [0.1.0](https://github.com/horizon8964/AzurLua-Vehicles/blob/v0.1.0/README.md) |
| 搭建必定成功 | `puzzle.jenga` | 在图腾搭建小游戏中辅助对齐并改变成功判定。玩家仍手动点击，游戏沿用原有计分和结算流程。 | [0.1.0](https://github.com/horizon8964/AzurLua-Jenga/blob/v0.1.0/README.md) |
| 宿舍角色与专属内景 | `dorm.local` | 利用客户端已有资源安排本地入住和房间风格。米砂、涂山小玉、佩佩的专属内景、视角和移动有实测记录。模组会借用客户端原有宿舍请求流程，服务端是否接受或持久化具体操作仍需另行验证。 | [0.1.4](https://github.com/horizon8964/AzurLua-Dorm/blob/v0.1.4/README.md) · [宿舍请求源码](https://github.com/horizon8964/AzurLua-Dorm/blob/v0.1.4/mod/engine.lua#L124-L146) |

### 目录外的 AzurLua 模组

- **沉浸无 UI（Hide UI）0.1.4**。Micorolty 发布，默认按 **]** 隐藏或恢复大世界界面、标记、血条及部分屏幕特效，支持自定义按键。已静态核对发布 ZIP，包内有 `mod.ini`、`api=azlua1` 和模块 ID `ui.hide`，作者要求 AzurLua 0.2.19+。它与第一人称模组内置的 HUD 隐藏用途重叠。 [GameBanana 发布页](https://gamebanana.com/mods/747868)
- **桃兔绮乐配件开关 0.8.4**。Micorolty 发布的 PartsHide 原版，针对涂山小玉「桃兔绮乐」逐项隐藏配件。作者目录中的扩展版增加了通用编辑、预设和自由相机。两份发布 ZIP 共用 `parts.hide` 模块 ID，管理器一次只能导入其中一份。 [原版发布页](https://gamebanana.com/mods/746778) · [目录扩展版](https://github.com/horizon8964/AzurLua-PartsHide)

第三方 AzurLua ZIP 的基本条件是含有且仅含一个 `mod.ini`，声明 `api=azlua1`，并提供清单指定的 Lua 入口。拿到发布 ZIP 后可直接导入，无需先解压。 [模组接口说明](https://github.com/horizon8964/AzurLua/blob/v0.2.19/docs/MODULE-API.md) · [导入校验源码](https://github.com/horizon8964/AzurLua/blob/v0.2.19/manager/Core.cs#L140-L203)

## 超视距、FOV 和自由相机

在核对过的公开 AzurLua 发布记录中，未找到独立的「超视距」模组。要在正常第三人称跑图时将镜头拉远，公开项目里最吻合的是 **Cabbird 1.1.0 的相机工具**。它是 Cabbird 的内建插件，使用 Cabbird 自己的插件管理界面。 [AzurLua 模组目录](https://github.com/horizon8964/AzurLua/blob/main/catalog/mods.json) · [Cabbird 相机工具说明](https://github.com/CabbirdAP/Cabbird/blob/v1.1.0/docs/user-guide/built-in-plugins.md#相机工具camera-tools)

| 设置 | 实际效果 |
| --- | --- |
| Cabbird 额外视距 | **0–100 米**。源码显示，它沿视线方向向后移动主相机，拉开镜头与角色的距离。 [位置计算源码](https://github.com/CabbirdAP/Cabbird/blob/v1.1.0/plugins/CameraTools/camera_math.hpp#L83-L90) |
| Cabbird FOV | **15–170°**，设为 **0** 时使用游戏默认值。FOV 决定画面取景角度。 [相机说明](https://github.com/CabbirdAP/Cabbird/blob/v1.1.0/docs/user-guide/built-in-plugins.md#相机工具camera-tools) |
| Cabbird 自由相机与场景跟随加载 | 可独立移动镜头。启用场景跟随加载后，游戏的场景加载区域随自由相机位置更新。 [相机说明](https://github.com/CabbirdAP/Cabbird/blob/v1.1.0/docs/user-guide/built-in-plugins.md#相机工具camera-tools) |
| AzurLua 第一人称 FOV 与部件显隐自由相机 | 第一人称的 FOV 设定范围为 **50–110°**。部件显隐的自由相机主要用于冻结角色后的近距离观察和部件编辑。 [第一人称配置](https://github.com/horizon8964/AzurLua-FirstPerson/blob/v0.1.2/mod/config.ui.json) · [部件编辑说明](https://github.com/horizon8964/AzurLua-PartsHide/blob/v0.8.4/README.md#编辑操作) |

## Cabbird 1.1.0 其他内建插件

Cabbird 采用独立的插件格式。按 1.1.0 的插件源码目录和文档，可核实 **19 项内建插件**，包括相机工具和开发用的 IL2CPP 导出。 [发布版插件目录](https://github.com/CabbirdAP/Cabbird/tree/v1.1.0/plugins) · [发布版插件说明](https://github.com/CabbirdAP/Cabbird/blob/v1.1.0/docs/user-guide/built-in-plugins.md)

| 用途 | 插件及作用 |
| --- | --- |
| 拍摄与显示 | **反虚化**让镜头贴近时模型保持可见。**自定义 UID**替换本地水印。**BetterPose**可编辑角色骨骼姿态、环绕预览和播放 MMD 动作。 |
| 观察与诊断 | **玩家坐标**显示世界位置。**状态条**显示帧率和硬件指标。**实体透视**显示实体框和标签。**IL2CPP 导出**供开发者检查类型及元数据。 |
| 移动与探索 | **玩家传送**、**实体传送**调整位置。**移动速度**改变角色或坐骑的移动速度。**自由飞行**用于自由移动、升降或悬停。 |
| 剧情与交互 | **剧情工具**提供跳过、自动播放或调速。**收集物**用于扫描和收集地图目标。**自动解谜**与**自动拾取**分别处理支持的谜题和附近交互。 |
| 战斗 | **倍攻**改变伤害行为。**无敌**影响当前角色受到伤害的结果。**技能无冷却**移除角色或奇波的冷却限制。 |

Cabbird 主分支文档还列有 **特殊奇波标记**，可以显示特殊奇波的引导图标。该项未列入已核对的 1.1.0 发布版。 [主分支文档](https://github.com/CabbirdAP/Cabbird/blob/main/docs/user-guide/built-in-plugins.md#special-kibo-markers)

## 客户端与服务端的边界

AzurLua 本体在游戏进程里调用客户端的 IL2CPP 接口。模组可以修改本地对象，也可能调用游戏客户端自己的请求方法。管理器用于下载模组的 HTTP 请求访问 GitHub。涉及战斗、搭建结算或宿舍等功能时，客户端效果和服务端接受、结算或持久化的结果需要分别验证。作者目前的实机验证主要面向中文客户端。 [本地接口绑定](https://github.com/horizon8964/AzurLua/blob/v0.2.19/native/game.cpp#L244-L272) · [目录下载代码](https://github.com/horizon8964/AzurLua/blob/v0.2.19/manager/ModCatalog.cs#L6-L27) · [测试范围](https://github.com/horizon8964/AzurLua/blob/v0.2.19/docs/VALIDATION.md)
