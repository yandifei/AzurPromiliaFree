# 首领巡回（BossKibo）传送与触发调研

> 作者：yandifei
> 参考源码：
> `Cabbird-0a24815a79e91909564e1120a5c9e48c7ae8f6ea/plugins/BossKibo`
> 及 `plugins/RouteCapture/native_route.hpp`

## 1. 首领点从哪里来

BossKibo 的 stop 不是“打到哪算哪”的实体坐标，而是：

```text
BossKibo/boss_plan.hpp
  -> points[] 里 kind == kKiboBoss 的静态首领点
  -> boss_live.hpp Stops()
     - FixedEnemies 对象
     - AffixBoss 每日首领
```

`boss_live.hpp` 负责判断该 boss 今天是否在场（killed 等 respawn），但 stop 使用的是**目录首领点坐标**，不是首领实体当前坐标。

## 2. 传送判定

`RouteCapture/native_route.hpp`：

```cpp
static constexpr double kArrive = 6, kArriveHeight = 80;
bool AtStop(Vec3 stop) const {
    const double x = origin_.x - stop.x;
    const double z = origin_.z - stop.z;
    return x*x + z*z <= kArrive*kArrive &&
           std::abs(origin_.y - stop.y) <= kArriveHeight;
}
```

含义：

- 只要求水平距离 <= 6m；
- 高度差 <= 80m；
- 不需要落在 boss 脚底；
- 不需要 refine 到 boss 当前坐标。

传送失败会重试：

```text
tpRetries 默认 3
每次重试间隔 tpRetryGap
仍未到 6m 内则跳过该 stop
```

## 3. 落地后等待

```text
spotLandSeconds  = 2
spotSettleSeconds = 10
新地图首个 stop = max(spotSettleSeconds, kFreshSettle=20)
```

落地后等扫描开始时间晚于 landing，再用 settle 窗口等实体加载。

## 4. 击杀范围

BossKibo 使用范围捕获，不追实体：

```text
spotRadius = 40
spotKillRadius（特定模式）
```

`BossRow`：

```cpp
bool BossRow(const Row& row, const Settings& s) const {
    return Planned(row, s) || daily_stop_;
}
```

每日首领 stop 时 `daily_stop_ = true`，附近所有怪都是目标。

它没有“第二段传送到首领脚下”的步骤；只要 stop 的 40m 内有目标就捕获/击杀。

## 5. 为什么它一次就做好

因为它：

```text
固定 stop
-> 允许 6m 水平误差、80m 高度差
-> 等 10/20 秒
-> 杀掉 40m 范围内目标
```

不是瞄准更准，而是**用固定点 + 范围捕获**，所以移动首领不需追。

## 6. 我们为什么容易出错

我们的实现额外做了：

```text
第一段 -> 实时 stop
第二段 -> refine 到实体坐标
每秒重复 refine
```

问题：

- 实体列表里的最近目标可能是旁边小怪；
- `player.position` 快照传送后滞后；
- 移动首领 refine 后继续移动；
- 旧区域实体仍留在 `Access.Monsters()`；
- 于是出现传送到小怪、跳回旧点、追不上移动首领。

0.19.23 已把 refine 候选限制为：

```text
Wanted 分类目标
或 route.petId == info.petId
```

普通小怪不再进入 refine 候选。

## 7. 若要完全对齐 BossKibo

需要：

1. 取消首领第二段 refine；
2. 传送只到 stop 的 6m 水平范围；
3. 等待 10/20 秒；
4. 用 40m 范围选取并击杀目标；
5. 击杀方式也要改为范围捕获/服务器认可的范围攻击。

当前插件的 `aura.Strike` 依赖玩家与目标距离；如果只站 stop 中心而不 refine，移动首领飞到 20m 外时 Strikes 可能打不到。所以完全对齐需要同时移植 BossKibo 的捕获半径逻辑，或者保留 refine 但限定候选。

## 8. 当前结论

- BossKibo 的“准”来自固定 stop + 40m 范围捕获，不来自跟踪实体；
- 我们的“准”依赖 refine 到实体；
- 0.19.23 已修复 refine 选中小怪的问题；
- 若还要完全复刻 BossKibo，需要把击杀层也改成范围捕获，不能只改传送。

## 9. 每日首领、目录外首领与巨刺凶鸟（0.22.0 复核）

来源：本地 Cabbird 仓库 commit `0a24815a79e91909564e1120a5c9e48c7ae8f6ea` 的
`plugins/BossKibo/boss_live.hpp`（作者 Sakuya，AGPL-3.0-only）。该 commit 在本地仓库对象中存在，
可用 `git show 0a24815...:plugins/BossKibo/boss_live.hpp` 读取。

```text
FixedEnemies:
  MapService.GetObjectsIdByType(city, FixedEnemies)
  -> TDWorldmapTable.GetData(id, city)
  -> Position / spawnerId

Present(id):
  !IsObjectComplete(id) && IsDynamicObjectActive(city, id)

目录外的同 spawner 首领（巨刺凶鸟）:
  已知 b 点 3m 内的 FixedEnemies 的 spawner 组成 bossSpawners
  bossSpawners 内、但位置不在 b 点 3m 内的 FixedEnemies
  且 Present(id)

每日首领:
  1. TDWorldSpawnerTable.GetData(spawner).spawnerReborn 首项 == 5
     且不在目录内的 FixedEnemies
  2. GetObjectsIdByTypeFromRebornPos(AffixBoss)
     -> GetDynamicData(id).mapId == city
     -> GetDynamicData(id).pos
```

`boss_live.hpp` 注释写明：

```text
// A boss with no kibo species (the beast 巨刺凶鸟) is missing from the catalog;
// it is found as a FixedEnemies object of the same spawner as the catalog's boss points.
```

所以巨刺凶鸟不是 Kibo 表里的 petId，而是 `FixedEnemies` 对象；必须按 spawner 关系找，
不能只按 petId 名单或 `kibo_points.tsv` 的 b 点找。
