# 游戏模组研究资料

这两个上游项目用于研究《蓝色星原：旅谣》的 Lua 模组加载流程，以及独立模组从配置到游戏客户端的调用关系。源码按 2026 年 12 月 1 日核对时的上游 `main` 提交固定为 Git 子模块。

| 项目 | 上游地址 | 本地目录 | 固定提交 |
| --- | --- | --- | --- |
| AzurLua | [horizon8964/AzurLua](https://github.com/horizon8964/AzurLua) | `docs/游戏模组/AzurLua` | [`4098b9e`](https://github.com/horizon8964/AzurLua/commit/4098b9e6c9483b303d014a309934343ffdd0b3ce) |
| AzurLua-TrialParty | [horizon8964/AzurLua-TrialParty README](https://github.com/horizon8964/AzurLua-TrialParty#readme) | `docs/游戏模组/AzurLua-TrialParty` | [`63e7d3e` · v0.3.4](https://github.com/horizon8964/AzurLua-TrialParty/commit/63e7d3e348e9c23bf60e97a7c7f0500777418ba8) |

## 研究入口

- **AzurLua** 提供加载器、Windows 模组管理器和 Lua 运行时。可从模组接口说明了解清单格式和生命周期，再对应本地源码的 `native/`、`runtime/` 和 `manager/` 目录阅读。 [固定版本 README](https://github.com/horizon8964/AzurLua/blob/4098b9e6c9483b303d014a309934343ffdd0b3ce/README.md) · [模组接口说明](https://github.com/horizon8964/AzurLua/blob/4098b9e6c9483b303d014a309934343ffdd0b3ce/docs/MODULE-API.md)
- **AzurLua-TrialParty** 是独立的试用编队模组。可用它对照 AzurLua 的模组清单、生命周期、配置读取和状态报告。本地 `mod/` 存放实现，`tests/` 存放测试。 [固定版本 README](https://github.com/horizon8964/AzurLua-TrialParty/blob/63e7d3e348e9c23bf60e97a7c7f0500777418ba8/README.md) · [模组源码目录](https://github.com/horizon8964/AzurLua-TrialParty/tree/63e7d3e348e9c23bf60e97a7c7f0500777418ba8/mod)
- AzurLua 目录内外的模组、Cabbird 的插件以及视距功能见 [AzurLua 与 Cabbird 模组调查](AzurLua与Cabbird模组调查.md)。

## 获取固定版本的源码

克隆本仓库后，在仓库根目录运行以下命令，即可检出上表记录的两个版本。

```powershell
git submodule update --init --recursive -- 'docs/游戏模组/AzurLua' 'docs/游戏模组/AzurLua-TrialParty'
```
