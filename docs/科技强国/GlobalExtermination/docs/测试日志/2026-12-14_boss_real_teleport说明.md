# 2026-12-14 首领真实传送测试记录（0.21.0）

> 版本：0.21.0
> 原始事件日志：`2026-12-14_boss_real_teleport_events.jsonl`
> 设置：新芽山谷 + 灭杀首领（真实传送，非 AOI）

## 1. 第一次运行（15:01 本地时间）

路线 `live boss route scene 100 visits=2`：500231 铁鬃霸主、500042 角斗蜥。

### 铁鬃霸主 500231

```text
boss story playing=0 id=0
boss target found routePet=500231 pet=500231 routeDist=2.959861
  playerDist=2.959861 pos=-156.624969,103.429893,-328.089905
boss story playing=1 id=6110003
boss story playing=0 id=0
boss refine teleport to -154.038803,-326.918030
spot end still-alive=0 gone=1
```

### 角斗蜥 500042

```text
boss target found routePet=500042 pet=500042 routeDist=0.046616
  playerDist=26.996781 pos=92.285995,133.291382,-477.743011
boss refine teleport to 92.285995,-477.743011
boss story playing=1 id=6110004
boss story playing=0 id=0
boss refine teleport to 92.285995,-477.743011
boss refine teleport to 91.401299,-476.780945
spot end still-alive=0 gone=1
地图 新芽山谷 已清空 累计击杀 2
```

用户确认：两只首领均已击杀，地图提示累计击杀 2。

## 2. 第二次运行（15:12）

路线仍为 2 个点，但两只首领已击杀，服务端对象仍 active：

```text
boss encounter did not start at scene 100 position 92.285995,-477.743011 nearby=none
boss encounter did not start at scene 100 position -154.110001,-326.540009 nearby=none
地图 新芽山谷 已清空 累计击杀 2
```

## 3. 第三次运行（15:14）

```text
boss target found routePet=500231 pet=500231 routeDist=0.000000
  playerDist=0.953255 pos=-154.110001,103.612999,-326.540009
boss story playing=1 id=6110003
boss story playing=0 id=0
boss refine teleport to -154.347366,-326.807922
spot end still-alive=0 gone=1
boss target found routePet=500042 pet=500042 routeDist=0.000000
  playerDist=1.143987 pos=92.285995,133.337997,-477.743011
boss story playing=1 id=6110004
```

## 4. 结论

1. 真实传送可以正常击杀两只首领，累计击杀 2。
2. 各首领的强制 CG 是 `StoryManager` 剧情：
   - 铁鬃霸主 500231：story id `6110003`
   - 角斗蜥 500042：story id `6110004`
   - 剧情播放时插件暂停 refine/Strike，剧情结束后继续；现在用 `StoryManager`/`PageStory` 跳过。
3. 最近观测到的首领位置：
   - 500231 铁鬃霸主：`-154.110001, 103.612999, -326.540009`
   - 500042 角斗蜥：`92.285995, 133.337997, -477.743011`
   - 500231 最后一次 refine 的 x,z：`-154.347366, -326.807922`（refine 日志只打印 x,z）
   - 500042 15:02 那次最后一次 refine 的 x,z：`91.401299, -476.780945`；15:15 那次剧情前目标位置为 `92.285995, 133.337997, -477.743011`
   - `kBossCenterSeeds` 先写入带完整 x/y/z 的最后一次 `boss target found` 位置；refine 日志缺 y，不补猜。
4. 本插件还没有覆盖巨刺凶鸟；它不是奇波，需从 BossKibo 的 FixedEnemies/spawner 规则补充（见 `docs/灭杀首领模块开发.md`）。
5. 本轮日志没有记录每日挑战次数 5/5 的变化，待后续确认。
