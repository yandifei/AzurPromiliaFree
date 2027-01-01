# Keep One HP

把选中的敌对奇波压在最后一点血上，按 BOSS、稀有变体、普通奇波分别开关。

- 插件 id：`laoyb114514.keep-one-hp`
- 版本：`1.0.0`
- 作者：`laoyb114514 / yandifei`

## 机制

两条锁血通道：

- 原生 `AliveProperty.AddLockHpData`：本地字典，本机扣血时 clamp，普通怪足够；
- `LockHpElement`：游戏自带的锁血元素（友爱团子同一机制），元素注册在目标身上
  并参与同步，用于服务器驱动的多段血 BOSS。

BOSS 的下限是最大血量的 5%，普通/特殊奇波是万分之一（1 个单位）。
多段血目标锁总血，避免锁死第一段。

## 构建

见 [docs/README.md](docs/README.md#构建与部署)。

## 文档

- [原理与修复](docs/原理与修复.md)
- [友爱团子锁血链路](docs/友爱团子锁血链路.md)
- [探针与验证](docs/探针与验证.md)

## 目录

```
KeepOneHp/
  manifest.json
  plugin.cpp
  locales/zh-CN.json
  locales/zh-TW.json
  docs/
    README.md
    原理与修复.md
    友爱团子锁血链路.md
    探针与验证.md
    tools/rva_disasm.py
    tools/find_callers.py
```
