# 《蓝色星原：旅谣》国服相机资源包的结构与解码算法

2026-11-29 检查本机 Windows 国服客户端，资源清单编号 `3292500`。样本是与社区记录的原版 MD5 匹配的相机资源 `AzurPromilia_Data/.res/default_package/BundleFiles/rjmh704fkrsjimysndpsg.r`，SHA-256 为 `786284aeb79f764f98e790b9fbc08547dc63b5582656cfa7ee4547ee9a9bcfc9`。[角色虚化机制调查](角色虚化原理与公开反虚化方法调查.md)

**本次验证的读取路径采用 UnityCN Archive Storage 方案，并适配蛮啾的包头验证标识。** 算法分三层。AES-128 处理包头向量，得到用于验证和解码的信息。读取器按半字节查表还原压缩流的控制字节，最后由 LZ4 解压得到 Unity 资源数据。在这份国服文件上，子包边界、目录和压缩类型都已实测。2026-11-30 已用 AnimeStudio 内置的蓝原预设解出这份国服样本的全部内容，再由 UnityPy 按对象回读。[蓝原汉化工具的读取实现](https://github.com/xiayuan0817/This-is-an-empty-repository/blob/e9c3e0025e8bf62fc789f77712529a7564721299/CRC%E5%B7%A5%E5%85%B7/resource_decode/nofog.py#L39-L90) · [EndfieldStudio 的蓝原分支](https://github.com/EIHRTeam/EndfieldStudio/blob/2bdf7c609bf19e47d371c64997cd90780889f4b1/AnimeStudio/BundleFile.cs#L665-L687)

## 11 月 29 日的子包边界与对照实验

| 核查项 | 实测结果 |
| --- | --- |
| 物理文件 | 4,744,175 字节。首段声明长度为 5,411 字节；从该位置确实读到下一个 `UnityFS` 包头。按每段声明长度走到第 666 段后，正好到达文件末尾 |
| 子包头 | 666 个，全是 UnityFS 格式版本 8，标志均为 `0x643`。头内版本字符串为 `5.x.x` 和 `0.0.0`。本机 Unity `2022.3.62f3` 取自客户端运行记录 |
| 块表与目录 | 所有子包的压缩元数据合计 46,132 字节，普通 LZ4 全部解出，共 67,564 字节。目录列出 666 个 `CAB-…` 节点和 99 个 `.resS` 节点。每段目录都恰好读完，节点范围均落在本段声明的展开长度内 |
| 内容块 | 748 块，全部标记 `0x103`。634 个子包只有一个内容块，其余 32 个各有多块。内容块压缩长度总计 4,603,647 字节，块表声明展开后合计 21,262,917 字节 |
| 对照实验 | 对这 748 块逐一使用标准 LZ4 块解码器，输入块表声明的输出容量，**748 块全部报解压错误**。同一套解码器成功读出了全部 666 份目录元数据 |

这里按长度走边界，又对每段核对了目录范围和块长度之和。666 是独立 UnityFS 子包数，765 是目录节点数，均不能拿来当作相机或组件数量。765 个导出文件实测总长为 21,262,917 字节，恰与各块声明的展开总量相等。

11 月 29 日的普通 LZ4 对照实验到此为止。直接用未配置密钥的 UnityPy 打开原包时，它在初始化解密器时就停止，尚未开始解内容块。次日改用内置蓝原预设后，才取得下面可由第二个解析器独立回读的文件。[UnityPy 的初始化顺序](https://github.com/K0lb3/UnityPy/blob/43a8d0e014969a8b152590cd152a0e1badc3d35a/UnityPy/files/BundleFile.py#L96-L141)

## 11 月 30 日的国服原包验收

输入是上文标明 SHA-256 的 4,744,175 字节原包。分段工具依据每段声明长度生成输入切片与预期目录，用 AnimeStudio 的 `AzurPromiliaCBT2` 预设读取各段，用另一个解析器 UnityPy 1.25.4 重新打开磁盘上的导出文件。使用了上游 Windows .NET 10 构建，提交为 `76234e9f6f5a839504f41f9612719529fe2309a5`，下载物的 SHA-256 与 GitHub Actions 公布的摘要一致。这个预设对本国服样本的适用性由下列结果验证。[上游发布和使用说明](https://github.com/Escartem/AnimeStudio/blob/76234e9f6f5a839504f41f9612719529fe2309a5/README.md#L13-L36) · [本次验证记录](../../test/camera-bundle-3292500/verification.json)

| 验收项 | 结果 |
| --- | --- |
| 块解码与导出 | 666 / 666 个子包成功，覆盖 748 / 748 个内容块。666 个 CAB 加 99 个 `.resS`，按段逐项核对文件名和长度，缺失、额外、长度不符均为 0 |
| SerializedFile 结构 | 666 个 CAB 全部为 v22、小端、含内嵌类型树。独立检查元数据边界、对象类型索引、文件内对象 ID 与数据区间，8,616 个对象均在界内，无重叠 |
| 对象和流回读 | 按内嵌类型树严格解析成功 8,616 / 8,616 个对象。117 条识别到的资源流引用均落在对应导出文件的有效区间 |
| 小样本交叉核对 | 首段由 AnimeStudio CLI 额外导出 6 个 MonoBehaviour 的原始对象。对照 UnityPy 从完整 CAB 取出的同组对象，6 项 SHA-256 全部相同 |
| 相机字段 | 51 个预制体中各有一个组件包含淡出字段。51 个组件都能经 GameObject 的组件表反向核对。各相机的距离和角度读数见[国服角色淡出阈值表](角色虚化原理与公开反虚化方法调查.md) |

中间文件保存在本机项目的 `test/camera-bundle-3292500/`。其中 `segments/` 是按边界切出的原包，`nodes/` 是完整解包结果，`nodes-sha256.csv` 是每个节点的实测摘要，`camera-fields.json` 是 51 个组件的原始读数。原包目录中的明文哈希字段全为零，逐节点 SHA-256 可用于比对后续导出。此次独立验收依据是原包目录、严格对象解析和跨读取器的字节比对。GitHub 上的验证记录保存了节点清单和字段明细各自的 SHA-256，分别对应 `node_manifest_sha256` 和 `camera_fields_file_sha256`。

## 包头验证、块还原和 LZ4 各做什么

| 阶段 | 公开实现做了什么 | 对本机样本的意义 |
| --- | --- | --- |
| 1. 选择读取方式 | 按 Unity 版本解释归档标志。对本机这一代，`0x643` 可拆成 `0x400` 加密标志、`0x200` 数据起点对齐、`0x40` 块表与目录合并、低位 `3` 表示表以 LZ4HC 压缩 | 容器启用了保护，并不妨碍直接读取此样本的目录。目录和每个内容块分别有自己的标志 |
| 2. 验证包头并生成表 | UnityPy 要求 16 字节密钥，使用 AES 的 ECB 单块加密运算处理包头向量，将得到的 16 字节与对应数据异或。一组结果用于比对固定标识，另一组拆成高、低半字节，形成两张各 16 项的表 | AES 在这里处理固定长度的包头数据。蓝原工具单独适配了蛮啾标识。这种固定标识用于检查解码是否符合预期，不涉及公钥数字签名 |
| 3. 还原压缩流 | 内容块的 `0x103` 中，`0x100` 触发受保护块处理，低位 `3` 表示 LZ4HC。读取器依照块和序列的位置，用上一步的表还原 LZ4 token、扩展长度及匹配偏移等控制字节；遇到直接存储的字面量区就按长度跳过 | 不需要对整个内容块逐字节做 AES。少数控制字段决定后续字节如何解释，这与直接解压 748 块全部失败的现象一致 |
| 4. 解压并读取资源 | 控制流还原后，使用普通 LZ4 块解码器，检查输出长度，再按目录切出 Unity 序列化文件及资源流 | LZ4HC 表示压缩端使用高压缩率模式；读取端仍按 LZ4 块格式解码。只有拿到内容块明文并解析目标对象，才能读取国服相机字段 |

包头标志和解码顺序取自 UnityPy 1.25.4。本机安装的三个相关源文件与下面固定提交的 Git 文件内容逐一相同。半字节变换涉及 LZ4 控制字段的结论还可用 LZ4 格式规范交叉核对。[标志定义](https://github.com/K0lb3/UnityPy/blob/43a8d0e014969a8b152590cd152a0e1badc3d35a/UnityPy/enums/BundleFile.py#L4-L26) · [包头向量及 AES 运算](https://github.com/K0lb3/UnityPy/blob/43a8d0e014969a8b152590cd152a0e1badc3d35a/UnityPy/helpers/ArchiveStorageManager.py#L16-L37) · [固定标识、查表和块变换](https://github.com/K0lb3/UnityPy/blob/43a8d0e014969a8b152590cd152a0e1badc3d35a/UnityPy/helpers/ArchiveStorageManager.py#L84-L143) · [解密与解压的调用顺序](https://github.com/K0lb3/UnityPy/blob/43a8d0e014969a8b152590cd152a0e1badc3d35a/UnityPy/files/BundleFile.py#L515-L523) · [LZ4 块格式](https://github.com/lz4/lz4/blob/v1.10.0/doc/lz4_Block_format.md)

## 开源项目的读取能力与适用版本

| 项目与核对版本 | 源码或发行资料能证明什么 |
| --- | --- |
| 简中汉化开发工具 v6.1，`e9c3e00` | `resource_decode/nofog.py` 中的 `walk` 按每段声明长度遍历拼接包，`meta` 调用 UnityPy 解块表、逐块解内容并检查长度。初始化区明确注明蛮啾使用自定义标识。这个版本标注台服 `3273850`、日服 `3273853`。即使项目首页后来改名，固定提交中仍可查到读取代码。[读取实现](https://github.com/xiayuan0817/This-is-an-empty-repository/blob/e9c3e0025e8bf62fc789f77712529a7564721299/CRC%E5%B7%A5%E5%85%B7/resource_decode/nofog.py#L39-L90) · [适用版本](https://github.com/xiayuan0817/This-is-an-empty-repository/blob/e9c3e0025e8bf62fc789f77712529a7564721299/README.md#L64-L73) |
| EndfieldStudio，`2bdf7c6` | C# 源码明确有 `IsAzurPromiliaCBT2()` 分支。该分支识别包头加密位，为带保护标志的块调用 `UnityCN.DecryptBlock`，随后调用 LZ4。其读取器同时接受标准 UnityCN 标识和蛮啾标识。这里直接证明的是蓝原二测支持。[包头分支](https://github.com/EIHRTeam/EndfieldStudio/blob/2bdf7c609bf19e47d371c64997cd90780889f4b1/AnimeStudio/BundleFile.cs#L392-L395) · [块处理顺序](https://github.com/EIHRTeam/EndfieldStudio/blob/2bdf7c609bf19e47d371c64997cd90780889f4b1/AnimeStudio/BundleFile.cs#L665-L687) · [标识检查](https://github.com/EIHRTeam/EndfieldStudio/blob/2bdf7c609bf19e47d371c64997cd90780889f4b1/AnimeStudio/Crypto/UnityCN.cs#L25-L45) |
| 国服切换器，`006f550` | 前一份报告引用的国服相机补丁，可用来核对原文件身份。安装函数实际复制已生成的资源文件；仅看这份安装端源码，无法推断制作端怎样解包。[安装端的复制操作](https://github.com/username-1234567/azurpromilia-switcher/blob/006f5507674926635ab3504da62d9143f28c6dd3/azp/nofade.py#L267-L285) |

同一读取器在整份国服安装中的覆盖范围，见[资源解包覆盖率与复验结论](国服资源解包覆盖率与复验结论.md)。
