# 科技强国

《蓝色星原：旅谣》相关研究、插件文档与成品留档。

## 目录

| 目录 | 内容 |
| --- | --- |
| [Cabbird 研究](Cabbird研究/README.md) | Cabbird 平台源码研究、技术栈与数据流、构建核验、插件索引，以及上游仓库 |
| [插件研究](插件研究/) | 自研插件与相关机制的研究文档 |
| [研究成品](研究成品/) | 可直接放入 Cabbird `plugins` 目录使用的插件包 |
| [ButterflyLoop](ButterflyLoop/) | 蝴蝶循环原型工程（研究文档见 `插件研究/蝴蝶循环.md`） |
| [GlobalExtermination](GlobalExtermination/) | 全图灭绝计划完整工程，保持原样 |
| [KeepOneHp](KeepOneHp/) | 保留一滴血：BOSS 锁血修复、友爱团子锁血链路与探针留档 |

## 研究文档

- [蝴蝶循环](插件研究/蝴蝶循环.md)：蝴蝶点位循环刷怪原型，设计、开发记录与完整源码
- [赌狗的命](插件研究/赌狗的命.md)：保护型刷怪与超视距显示，机制、实验结论与 2.14.2 源码
- [奇波擂台原理](插件研究/奇波擂台原理.md)：真人 PvP 擂台的开局秒杀链路
- [战斗工具原理](插件研究/战斗工具原理.md)：CombatTools 1.1.0 的静态调查
- [保留一滴血原理与修复](KeepOneHp/docs/原理与修复.md)：BOSS 多段血被服务器覆盖的原因与元素锁修复

## 成品

| 插件 | 版本 | 目录 |
| --- | --- | --- |
| ButterflyLoop | 0.0.1 | [研究成品/ButterflyLoop](研究成品/ButterflyLoop/) |
| GamblersLife | 2.14.2 | [研究成品/GamblersLife](研究成品/GamblersLife/) |

## 说明

- Cabbird 上游仓库位于 [Cabbird研究/Cabbird](Cabbird研究/Cabbird/)，当前工作树固定在 `16cf426`；`origin/main` 已更新到 `2988ebe`。
- Cabbird 的插件索引与 GitHub 链接已按 `2988ebe` 更新；构建与运行验证记录仍对应 `16cf426`。
- 成品包只含运行所需文件：`plugin.dll`、`manifest.json`、`locales/`、`profile/`、`assets/`（按插件需要）。
- GamblersLife 原始工程当前不在本目录；研究文档见 [赌狗的命](插件研究/赌狗的命.md)，成品见 [研究成品/GamblersLife](研究成品/GamblersLife/)。
