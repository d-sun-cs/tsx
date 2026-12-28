# FastTT-LRC 源码导览

从 [核心流程](../.tours/fasttt-lrc.tour) 开始。把 `src/erasure-code/tsx` 作为工作区文件夹打开，或在 Ceph 工作区用 **File → Add Folder to Workspace…** 加入它。在 VS Code 资源管理器的 **CodeTour** 中选择导览。基类源码取自相邻的 Ceph v18.2.7。

## 先记住这一次请求

同一条带丢失 **D0、D1、D4、G−**。读代码时始终看四份校验。箭头右边是最终写入的分片。

| 校验 | 编码时收集哪些数据 | 本次解码往哪里写 |
| --- | --- | --- |
| L0 | D0～D3 同位置异或 | L0 → D1。和 G+ 联立，收到 D0 后得出 D1 |
| L1 | D4～D7 同位置异或 | L1 → D4。单独写出 D4，同一份值供两个 G 使用 |
| G+ | Dj 向后移 j 个符号 | G+ → D0。在 D0 槽里代入、消元 |
| G− | Dj 向后移 7−j 个符号 | G− → G−。累加幸存数据和刚修出的数据 |

导览跟随脚本的正确性检查，包含公开接口和选片。默认测速直接调用分片函数，无需 Redis，输出提前分配。想看两次执行的区别，见第 06 段的「默认测速如何复用长片」。

核心流程第 6 步从 `coding_benchmark_lrc.sh` 的 `local-and-joint` 开始解码。只想看解码细节，直接从第 03 段进入。**03 到 05 是同一次调用**，第 06 段才换请求。

| 顺序 | 问题 | 读完时程序走到哪里 |
| --- | --- | --- |
| [01 编码入口与切片](../.tours/fasttt-lrc-details-01-encode-entry.tour) | k、分组和片长从哪里来 | 确定分组范围，基类切片，进入 `encode_chunks` |
| [02 分窗编码与校验输出](../.tours/fasttt-lrc-details-02-encode-windows.tour) | 一对数据怎样同时写 L 和两份 G | 跟到共享的 `FastTTEncode.h`，理解窗口重叠、相邻合并和尾部 |
| [03 四份校验怎样选片](../.tours/fasttt-lrc-details-03-parity-selection.tour) | 哪份校验独立工作，哪份参与联立 | `recovery.target` 定下四行目标，benchmark 取得八个读片 |
| [04 绑定输出与代入幸存数据](../.tours/fasttt-lrc-details-04-maperasure.tour) | 局部输出和联合方程如何分开 | 第 5～10 步把 D4 交给 `local[1]`，其余三行交给 `maperasure`。第 17～21 步准备校验初值，第 22～24 步跟 D2[2] 进入三行 |
| [05 局部求解与全局消元](../.tours/fasttt-lrc-details-05-two-tone.tour) | D4、D0、D1 各在何时补进 G− | 第 1～3 步看组 1 如何按列求出 D4[4]、只写一次并补入两份 G。第 12 步核对 G−[7] 的八项，最终比对四个目标 |
| [06 其他擦除如何走同一流程](../.tours/fasttt-lrc-details-06-other-erasures.tour) | 换了擦除，哪几行改变 | 第 1～6 步看单片快路径，7～8 步看选片，9～11 步看混合修复，12～13 步看双 G、带 L 和全校验重编，14～18 步看缺 L、反向解与联立，19～21 步追踪访存，22～25 步看拒绝、重选、预分配与验证 |

只看重编码，先看第 06 段第 12 步，再到第 02 段第 4～13 步看两版怎样复用分窗循环。只补两份 G 时跳过 L，若还缺 L0，仅前半组顺带更新 L0。

想对照普通 FastTT 的数据修复，读第 06 段第 11 步。只缺 D0、D1 时，两版都进 [同一个分窗循环](../FastTTDecode.h#L201)，只需看哪些幸存片的 `to.local` 有值。主例还要独立恢复 D4，按组分派后共用相同的代入与消元函数。

每步开头标出标题和调用路径。跨文件时用 `↳`，结构体注明首次使用和定义位置。段内用 **Next / Previous**。段尾用 **Next Tour** 顺接，首步也可用 **Previous Tour** 回到上一段开头。正文同名链接可跳到专题，顺读时无需点击。[CodeTour 导览接续](https://github.com/microsoft/codetour/blob/main/README.md#linking-tours) · [步骤引用](https://github.com/microsoft/codetour/blob/main/README.md#tour-references)

[FastTT 设计与开发指南](fasttt.md) 第 2 节用这笔请求说明分工，第 3 节讲跨窗依赖，第 5 节给出构建与复测命令。

## 更新导览时核对

- 每步的 `file` 和 `pattern` 在对应文件内只匹配一行。正文首行是和 `title` 相同的二级标题，跨步链接用目标的原题。
- 主线始终跟同一笔请求。新增函数、数据结构或分支时，交代它解决什么、读写哪些位置、返回哪里。替代路径在第 06 段展开。
- 段落改名或调整步骤后，核对 `nextTour`、跨段引用和本页顺序。
