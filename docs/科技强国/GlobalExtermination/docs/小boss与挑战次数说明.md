# 小boss 与「本日剩余挑战次数」说明

> 现象：地图上小boss 显示「本日剩余挑战次数 5/5」，插件击杀后数字不变，切图再回来也不变。

## 1. 5/5 是什么

这是**首领挑战次数**，不是击杀计数。

- 每个小boss 每天 5 次挑战机会；
- 次数在**开始挑战/进入挑战**时由服务器扣除；
- 不是“在开放世界打死一只同名怪”就扣。

## 2. 插件现在打的是什么

插件现在做的是：

```text
传送到 b 刷新点 / 移动 AOI 到 b 刷新点
  -> 加载该区域的开放世界实体
  -> 按 Elite 过滤
  -> Strike 击杀
```

日志里 0.9.4 的 fixed boss route：

```text
19:29:43 fixed boss route scene 100 visits=10
19:29:43 route scene 100 visits=10
19:29:46 spot kills +2
19:29:57 spot kills +11
19:30:33 地图 新芽山谷 已清空 累计击杀 13
```

击杀的是 13 个普通/附近实体，`nearby` 里没有小boss 的 `c1`，说明：

- b 刷新点加载到的是开放世界普通怪；
- 真正的挑战boss 没有进入战斗；
- 所以 5/5 不会变。

## 3. 为什么切图回来还是 5/5

挑战次数是**服务器状态**，存在服务器角色数据里：

- 客户端切图/重载不会改变它；
- 只有服务器收到“开始挑战/完成挑战”才会扣；
- 开放世界击杀不会触发这个流程。

## 4. 要改变 5/5 需要什么

需要走**挑战入口**：

```text
找到 boss 挑战入口/NPC/传送点
  -> 交互开始挑战
  -> 服务器扣次数
  -> 进入挑战场景/生成挑战boss
  -> 击杀
```

已知相关类型/接口：

```text
EWorldObjectType.AffixBoss
EWorldObjectType.WeeklyBossEntrance
BossCoffinItem
MapService.GetBossRefreshCount(scene, bossType)
MapService.TryGetBossRefreshCount(scene, bossType, out count)
MapService.RequestRemoteBossRefreshInfos(scene)
EntityManager.CreateKiBoBossEntity(CreateKiBoBossData, ...)
```

下一步需要：

1. dump `AffixBoss` / `WeeklyBossEntrance` / `BossCoffinItem` 的交互方法；
2. 找到“开始挑战”的客户端入口；
3. 确认服务器是否接受由插件发起的挑战。

## 5. 当前结论

- 插件当前的“小boss 击杀”只是开放世界击杀，不消耗挑战次数；
- 地图 5/5 不变是正常现象，不是计数 bug；
- 要让 5/5 变化，必须实现 boss 挑战入口，而不是继续在开放世界找同名怪。
