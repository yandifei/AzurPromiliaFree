# 2026-12-15 第二张图仍有 live 小首领：挑战次数检查（0.24.3 → 0.24.4）

## 0.24.3 现象

0.24.3 已修复第一张图的静态回退：scene 100 小首领挑战耗尽时
`live boss route scene 100 visits=0`，地图被跳过。

但第二张图（弗利斯城邦）仍然：

```text
18:15:41  live boss ids=627
18:15:41  boss count sample object=200456 ... byObject=0 byPet=0 byConfig=0
18:15:41  live boss route scene 101 visits=8
18:15:41  route scene 101 mode=full source=static groups=8 visits=8
18:15:42  teleport target=-142.053391,265.593231,1314.670044
...
18:19:43  地图 弗利斯城邦 已清空 累计击杀 0
```

第二轮日志里这些对象仍然是 `active=1`、`done=0`，所以
`BuildLiveBossRoute` 的 `done/active` 判断把它们当成可用首领，生成了 8 个点；这不是
0.24.3 的静态回退问题，而是挑战次数没有真正参与判断。

## 0.24.4 改动

0.24.4 开始使用真正的刷新次数接口，并记录服务器刷新字典：

```text
TryGetBossRefreshCount(int scene, uint bossId, out uint count)
```

候选 bossId：

```text
objectId
petId
config / expandId
spawnerId
dynamicRefreshPosId
```

每个对象会调用 `TryGetBossRefreshCount`。只有当某个候选键**确实存在**且返回次数为 0 时，
该点才跳过；如果所有候选键都不存在，则保留路线，避免把“没有数据”误当成“次数耗尽”。

同时读取 MapService 的 `m_bossRefreshInfo.m_refreshInfos` 并记录前 16 个字典 key：

```text
boss refresh dict scene=101 keys=...
boss refresh key=... high=... low=...
```

用来确认服务器真正的 `bossId` 映射。`TryGetBossRefreshCount` 的 `present` 结果和候选值
同时写入 `boss count sample` 日志。

## 当前状态

0.24.4 已构建、validate、部署。它是否已经能在第二张图正确跳过，取决于上面五个候选
bossId 是否命中服务器实际键。需要重启一次循环后查看：

```text
boss count sample ... tryObject=... tryPet=... trySpawner=... tryDyn=...
boss refresh dict ...
boss refresh key ...
```

如果命中候选，`live boss route scene 101` 会变成 0 并跳过；如果全部 `try*=0:0`，则用字典
key 确认真正的 bossId 后再补上。

小首领、首领、每周首领共用 `BuildLiveBossRoute` 和 `StartScene`，本次检查对三个模块、
两张图同时生效；只有 live 数据本身不可用时才保留静态回退。

原始日志：[2026-12-15_smallboss_scene101_count_events.jsonl](2026-12-15_smallboss_scene101_count_events.jsonl)。

## 0.24.4 实测结果

0.24.4 跑出日志后确认：五路候选仍然全部未命中。

```text
boss refresh dict scene=100 keys=27
boss refresh key=429497049610 high=100 low=320010
boss refresh key=429497129662 high=100 low=400062
boss refresh key=433792016917 high=101 low=320021
boss count sample object=200456 ... tryObject=0:0 tryPet=0:0 tryConfig=0:0
  trySpawner=0:0 tryDyn=0:0
live boss route scene 101 visits=8
```

服务器实际使用的 key 是：

```text
high = scene（100 / 101）
low  = 320xxx（小首领）/ 400xxx（日常或每周）
```

这些 low 值不是 objectId、petId、expandId、spawnerId、dynamicRefreshPosId。按文档中
一直未确认的映射，下一步应取 `TDEnemy.bossId`。0.24.5 已把该值作为第六路候选加入
`TryGetBossRefreshCount`，并记录 `enemyBossId` / `tryEnemy`。

原始日志：[2026-12-15_smallboss_count_0.24.4_events.jsonl](2026-12-15_smallboss_count_0.24.4_events.jsonl)。
