# 2026-12-15 小首领空路线仍传送与地图不切换（插件 0.24.2）

## 现象

```text
地图：新芽山谷 + 弗利斯城邦
模式：灭杀小首领
插件：0.24.2
```

新芽山谷的 10 个小首领挑战都已消耗完，但插件仍然：

- 显示 `boss route scene 100 visits=10`；
- 依次传送到 10 个静态点位；
- 每个点等待 30 秒，目标 0；
- 长时间不进入第二张图（弗利斯城邦）。

日志关键行：

```text
18:06:20  live boss route scene 100 visits=0
18:06:20  boss route scene 100 visits=10
18:06:20  route scene 100 mode=full source=static groups=10 visits=10
18:06:20  teleport target=-253.170000,170.185000,-741.990000
18:06:50  teleport target=203.610000,177.240000,-614.080000
18:07:20  teleport target=-641.510000,119.580000,-267.180000
```

`live boss sample` 显示这些精英/首领对象已经是 `done=1 active=0`，所以
`live boss route scene 100 visits=0` 是正确的“无可用首领”结果。

## 根因

`StartScene` 在 live boss 路线为空时有静态回退：

```cpp
c.route = BuildLiveBossRoute(c, runtime, scene, s, player);
if (c.route.empty() && c.liveBossSkipped == 0)
    c.route = BuildBossRoute(c, scene, s, player);
```

`c.liveBossSkipped` 在 `BuildLiveBossRoute` 中只由 `skippedNoCount` 累加，而该变量实际上
从不递增，因此它恒为 0。结果：

```text
live boss 路线 visits=0
  -> liveBossSkipped == 0
  -> 调用静态 BuildBossRoute
  -> boss route scene 100 visits=10
  -> 依次传送所有静态 b 点
```

另外，`BuildLiveBossRoute` 内部的 `fallback` 向量在 `if (isDone || !isActive) continue;`
之后才可能被填充，所以它实际上永远为空；真正的回退是 `StartScene` 里的静态
`BuildBossRoute`。

这条静态回退路径由小首领、首领、每周首领共用，因此三个模块都会在“live 路线为空”
时回到静态点位，没有自动跳过。

## 关于挑战次数

`GetBossRefreshCount` 的日志仍然存在，但候选 key 在所有首领上都读到 0，当前没有用它判断
是否耗尽。实际用来判断可用首领的是 live 的 `done` / `active` 标记；本轮日志里
`live boss route scene 100 visits=0` 已经正确反映了“没有可用小首领”。

因此这次不是“完全不检查”，而是“live 路线已经正确为空，但静态回退又把它填回来了”。

## 0.24.3 修复

- `BuildLiveBossRoute` 新增 `liveBossDataOk`：
  - 进入时先置 false；
  - 只有成功读完 live 数据（`OpenWorld`、对象列表、`complete/active` 调用）后才置 true。
- `StartScene` 改为：

```cpp
c.route = BuildLiveBossRoute(c, runtime, scene, s, player);
if (c.route.empty() && !c.liveBossDataOk)
    c.route = BuildBossRoute(c, scene, s, player);
```

- 如果 live 数据读取成功且路线为空，不再使用静态回退，直接跳过该地图并切换到下一张图。
- 增加日志：

```text
live boss data ok; skip scene 100
```

修复对小首领、首领、每周首领共用路线同时生效。只有 live 数据本身不可用时才保留
静态回退。

> 本次卡住时运行的还是 0.24.2；0.24.3 已部署在后面。当前跑着的旧路线不会自动重建，
> 需要先点“停止循环”，再重新开始。

原始日志：[2026-12-15_smallboss_emptyroute_events.jsonl](2026-12-15_smallboss_emptyroute_events.jsonl)。
