# 首领 presence hook 测试方案（0.14.7）

## 实现

```text
hook NetManager.SendMsg
  -> 只在 presenceTargetValid 时处理
  -> 校验 NetMsgData.msgId / protoData 类
  -> StateUpdate.moveMsg.moves[0].info.pos
  -> 写入 presenceTarget
  -> 调用原函数
```

客户端 Transform 不变；游戏自己构造并发送 StateUpdate，hook 只改坐标。

## 预期日志

```text
presence hook active
presence walk x,z -> x,z
```

如果 hook 安装失败：

```text
presence hook unavailable
```

## 测试配置

只勾：

- 新芽山谷
- 灭杀小首领
- AOI 中心扫描

不要勾普通奇波、大首领、每周首领。

## 观察点

1. 角色本体是否移动：预期不动；
2. `presence walk` 是否出现；
3. 到达后附近是否出现 `c1` 小首领；
4. `targets` 是否 >0；
5. 是否出现 `spot kills`；
6. 地图 5/5 是否变化。

## 失败分支

| 现象 | 可能原因 |
| --- | --- |
| 没有 `presence hook active` | hook 创建失败 |
| 有 walk 但角色位置被服务器拉回 | 服务器拒绝伪造位置 |
| `targets=0` 依旧 | hook 没改到包，或 boss 仍不激活 |
| 游戏崩溃 | 包偏移不匹配，立即回退 0.14.2 |
| 5/5 不变但 boss 死亡 | 服务器不把该击杀算挑战 |

## 回退

若崩溃/异常，直接替换回 0.14.2：

```text
A:\AzurPromilia\Cabbird-runtime\Cabbird\plugins\GlobalExtermination\plugin.dll
```


