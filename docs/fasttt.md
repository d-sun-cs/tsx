# FastTT 设计与开发指南

修订 **r92** · 2026-12-24 · Ceph v18.2.7 · AVX2

**当前只推进 FastTT-LRC 的系统级优化。** 先看[论文边界](#1-论文范围与下一步)，读实现从[一次修复](#2-一次修复怎样用到四份校验)开始。修改解码前先看[跨窗依赖](#3-初始化与消元的进度)。接手工作区时核对下表，再按[构建与测试](#5-工作区与复现)复现，已有结论见[验证记录](#6-验证记录)。

## 0 当前状态

| 项目 | 接手时要知道的事实 |
| --- | --- |
| 父仓库 | 官方 Ceph `v18.2.7@6b0e988052ec84cf2d4a54ff9bbbc5e720b621ad`，detached HEAD。父树只改 `src/erasure-code/CMakeLists.txt` |
| 插件仓库 | `src/erasure-code/tsx` 是独立 Git 仓库 `d-sun-cs/tsx`，分支 `research/ceph-v18.2.7`。接手时用 `git status --short --branch` 核对本地与远端跟踪分支 |
| 迁移提醒 | r92 包含独立解码文件 `ErasureCodeTsxLrcDecode.cc`、组级 TPS、六段 CodeTour 细节和本指南。r75（`0f04c01`）缺少这些更新 |
| 实现进度 | r92 已在 `fasttt_reef` 构建、安装并复测。局部校验只接收本组更新。混合解码时联合组逐片代入，独立组按列求解。第 6 节区分分片读写与实测耗时 |
| 实验边界 | 单机内存 benchmark，k 取 4～16 的偶数。每实例串行，整次恢复所有模拟丢失片。每片主区 2 MiB，符号 256 位（32 B）。不启动集群，不假设真实 OSD 部分请求、同实例并发或持久化已验证 |

## 1 论文范围与下一步

| 论文部分 | 研究问题 | 当前决策 |
| --- | --- | --- |
| 第一部分 | FastTT 对 Two-tone Shift-XOR 纠删码的系统级优化 | CFWP、NMA、EPM、TPS 已满足论文需要。保留本体作为基线，可做复现和正确性维护，停止深挖新策略 |
| 第二部分 | FastTT 扩展至 LRC 后的系统级优化 | 当前唯一研究重点。每个创新点都要说明局部组、局部校验或局部与全局的协作带来了什么独有的优化机会 |

**研究边界。** 去掉局部组，换回普通 FastTT 的同列校验 P0，方法还能原样成立吗？若能，归入通用实现技巧。分窗、寄存器暂存和 Two-tone 消元本身不单列。多线程 `tsx_mt` 暂缓。非研究重点保留能说明方法、验证正确性和公平计时的最小实现，例如只提前一窗。

### 创新点一 · 用局部校验缩小联合解码的更新范围

**观察。** 本组 L 单独解不了多片时，仍能参与全局求解。[Azure LRC §2.2.1](https://www.usenix.org/system/files/conference/atc12/atc12-final181_0.pdf#page=3) 也使用局部方程。这里要利用的是 L 只覆盖本组，因而在移位消元的代入和反馈中都能省去组外更新。分层过滤决定谁独立修复、谁参与联立。

**已实现。** 以同组缺 D0、D1、D2 为例。**Init** 将 G+、L0、G− 分别对齐到 D0、D1、D2 的最终地址。**Subs** 仅将 D3 代入 L0，D4～D7 仍参与 G。**Elim** 从 G± 取到两端后，只在所属组的 L 中消去它们，得到 `D1[t] = L0[t] ⊕ D3[t] ⊕ D0[t] ⊕ D2[t]`。两组各缺两片时，两份 L 分别接收本组端点。见 [组内代入](../ErasureCodeTsxLrcDecode.cc#L315) 和 [同组反馈](../ErasureCodeTsxLrcDecode.cc#L498)。

**证据边界。** 与 P0 对照，k=8 时仅这条同列方程由每符号 7 次 XOR 降至 3 次。D1 槽实测每符号 2 读 3 写，两个端点在 Elim 合并为一次读改写。组外输入仍需读取，整体访存和耗时要单测。跨组缺 D0、D1、D4 时，指定 G± 和 L0 也能解出三片，但默认会先用 L1 独立修 D4。不要把指定选片的结果当成默认路径。

### 创新点二 · 按局部组选择遍历方式（组级 TPS）

**观察。** 缺 D0、D1、D4 时，组 0 有移位依赖，组 1 的每一列却可独立求解。同一次 Subs 可以给两组选择不同的遍历方式。

| 阶段 | r92 怎样处理 D0、D1、D4 同缺 |
| --- | --- |
| Init | G+ → D0、L0 → D1。`sources[4]` 指向 L1，`local[1].output` 指向 D4。D4 不清零、不预拷 L1 |
| Subs | 组 0 水平遍历，逐片代入 D2、D3。组 1 垂直遍历，按列在寄存器求 `D4[t] = L1[t] ⊕ D5[t] ⊕ D6[t] ⊕ D7[t]`，只写一次。D4～D7 各自按移位贡献给 G+，L1 不进 G |
| Elim | 前一窗用 G+ 和 L0 联立求 D0、D1。D4 已在 Subs 完成，无需回读。若还缺 G−，两个阶段的新数据都要补到 G− |

**实现与边界。** [按组分派](../ErasureCodeTsxLrcDecode.cc#L463) 复用选片决定，独立任务走[垂直遍历](../ErasureCodeTsxLrcDecode.cc#L358)，其余组走[水平遍历](../ErasureCodeTsxLrcDecode.cc#L311)。独立重建 L 时只把原数据送给 G。独立输出每符号 0 读 1 写，联合方程和待重建的 G 仍要反复更新。第 6 节给出 r90 对照。下一步若要分别归因，需单测四输入展开带来的收益。

### 继承自普通 FastTT 的实现

| 优化 | 普通 FastTT | LRC实现 |
| --- | --- | --- |
| EPM | `ErasureCodeTsx.cc` 中 `decode_chunks` 以 `maperasure_ptr` 将缺数据关联到幸存校验，缺校验映射到自身输出，校验按窗初始化该缓冲后原地代入 | `maperasure[row].output` 直接指向联合求解或重建的目标槽。幸存校验按窗拷入，丢失校验从零累加。独立任务直接写 `local[group].output` |
| CFWP | 编解码按 16 个符号划窗，按需初始化，代入领先消元一窗以覆盖移位 | 同样以 16 个符号为一窗，联合解码固定先代入第 i 窗，再消元第 i−1 窗 |
| NMA | 编码相邻数据块成对读取，保留上一个符号并在寄存器合并，再更新校验 | 只在编码的 `write_parities` 中配对。解码中幸存片号与目标行随缺片变化，两种遍历均按数据片号更新 G±，双 G 重建也不调用编码器 |
| TPS | 单擦除使用垂直遍历快速路径。多擦除使用窗口代入和消元。`decode_one_data_chunk` 展开 4 个符号 | 只修局部组走 `solve_local_vertical`。只补一份 G 走 `rebuild_global_vertical`。混合请求在同一窗内按组选择遍历方式 |

## 2 一次修复怎样用到四份校验

- [ErasureCodeTsxLrc.h](../ErasureCodeTsxLrc.h) 定义片号、四行任务和内存映射。
- [ErasureCodeTsxLrc.cc](../ErasureCodeTsxLrc.cc) 负责布局初始化、编码、输出空间与可选的 Redis 尾部。
- [ErasureCodeTsxLrcDecode.cc](../ErasureCodeTsxLrcDecode.cc) 负责选片和解码。先读 `map_erasures` 和 `decode_windows`。逐行解释见 [CodeTour 导览](fasttt-lrc-codetour.md)。

### 编码确定每份校验覆盖谁

默认 `k=8`，D0～D3 属于 L0，D4～D7 属于 L1。G+、G− 覆盖所有数据。数据片 Dj 的同一个符号分别送到 G+ 的 `t+j` 和 G− 的 `t+7−j`，只送到本组 L 的 `t`。非循环移位，数据片范围外取零。普通 FastTT 8+3 的校验片号 8、9、10 依次是 G+、P0、G−，其中 `P0 = L0 ⊕ L1`。

```text
L0[t] = XOR(j=0..k/2-1) D_j[t]
L1[t] = XOR(j=k/2..k-1) D_j[t]
G+[t] = XOR(j=0..k-1) D_j[t-j]
G-[t] = XOR(j=0..k-1) D_j[t-(k-1-j)]
```

默认布局为 8+2+2。假设 **D0、D1、D4、G−** 同缺。箭头右边的地址也是结果最终所在的位置。

| 行与片号 | 编码时如何生成 | 选片决定 | 解码时写什么 |
| --- | --- | --- | --- |
| G+，8 | Dj 右移 j 个符号后异或 | G+ → D0 | 将 G+ 按窗拷入 D0 槽，原地代入和消元 |
| G−，9 | Dj 右移 7−j 个符号后异或 | G− → G− | 在 G− 槽累加两组的贡献和新解出的数据 |
| L0，10 | D0～D3 同列异或 | L0 → D1 | 将 L0 拷入 D1 槽，异或 D2、D3，等 D0 |
| L1，11 | D4～D7 同列异或 | L1 → D4 | 独立解 D4，同一个结果直接参与两个 G |

`write_parities` 每窗处理 16 个符号。编码时相邻数据片成对加载，利用固定的移位差在寄存器合并贡献，同时更新本组 L。解码时未知片和目标行随请求变化，按组选择遍历方式，不用 NMA。FastTT-LRC 独立实现，不嵌套 ISA 子码，也无需配置 Ceph LRC 的 `layers`。

### 选片先定任务，再取输入

[`map_erasures`](../ErasureCodeTsxLrcDecode.cc#L23) 分配任务，[`collect_helpers`](../ErasureCodeTsxLrcDecode.cc#L74) 决定读取哪些片。

1. **L0 → L1。** 每组把 L 自己也计入缺片。只缺一片就登记独立任务。L0 组有两个未知量，留下 D0、D1。L1 组只缺 D4，取走它，记 `vertical[1]=true`。
2. **G+ → L0 → L1 → G−。** 顺序匹配剩余数据，已用的行跳过，L 只能认领本组数据。丢失校验映射到自己，不占用数据编号。若仍有数据无人认领，返回 `-EIO`。
3. **合并输入。** 用到 G 就读全部幸存数据，否则只读相关组。再加入提供方程的幸存校验。本例读 `{2,3,5,6,7,8,10,11}`。

按物理行序 `[G+,G−,L0,L1]`，`recovery.target={0,9,1,4}`。值为 −1 的行直接跳过。选片时记录的 `want` 和 `helpers` 都与解码实参一致时，复用这次决定一次。若未选片或输入变化，重新映射。

### 如何在最终地址恢复四片

`bind_local_repairs` 让 `local[1].output` 指向 D4，输入表 `sources` 中 D4 的位置临时指向 L1。`bind_maperasure` 跳过独立的 L1 任务，只绑定 G+、L0、G− 三行。每行的 `output` 直接指向最终结果，`pivot` 是目标数据在这份校验里的字节移位。

**Init · 准备输出。** `decode_windows` 每窗处理 16 个 32 B 符号。`initialize` 从 `pivot` 对齐的位置复制幸存校验，丢失的校验从零累加。本例第一窗最远写到 G 的第 22 号符号，下一窗从 23 开始初始化。

**Subs · 两组怎样共用全局方程。** `destinations` 按片号和 `pivot` 算出目标偏移。两组依次更新同一窗中已经初始化的 G 槽，随后才消元。

- **组 0 按片。** 跳过 D0、D1。读取 D2[2] 一次，分别异或到 D0 槽的下标 4、D1 槽的下标 2 和新 G−[7]。处理完本窗的 D2 再处理 D3。
- **组 1 按列。** 第一窗第 4 列读 L1、D5～D7 各一个符号。D5～D7 参与同列 XOR，同时各自更新两个 G。L1 只参与同列 XOR。算出的 D4[4] 写到最终地址，并用同一份值更新 D0 槽下标 8 和新 G−[7]。
- **远离片首片尾的窗口。** 默认每组四片，离两端至少 7 列时，[直接展开四输入](../ErasureCodeTsxLrcDecode.cc#L367)。先用求出的 D4 替换寄存器里的 L1，再将四份数据按正序、反序异或到两个 G 的连续位置。其他组宽和两端窗口[逐项检查移位范围](../ErasureCodeTsxLrcDecode.cc#L408)。两条路径均不借 D4 槽保存部分和。

**Elim · 联合求解 D0、D1。** 本例 G− 已丢，只有 G+ 提供端点。代入后两条方程如下。

```text
D0 槽 a[t] = D0[t] ⊕ D1[t−1]
D1 槽 b[t] = D0[t] ⊕ D1[t]
```

从 D1[−1]=0 开始。`two_tone_elimination` 取已消元的 a[t]，用它求出 b[t]，再把 b[t] 异或到 a[t+1]。两份恢复值还要立刻补到 G−。完整的 G−[7] 可以逐项核对。

```text
组 0       D2[2] ⊕ D3[3]
组 1     ⊕ D4[4] ⊕ D5[5] ⊕ D6[6] ⊕ D7[7]
全局消元  ⊕ D0[0] ⊕ D1[1]
```

**为什么这个顺序成立？** G+ 对齐最小编号，G− 对齐最大编号。已代入幸存和独立恢复的数据后，每个端点只依赖更早的其他缺片符号。取完两端，同组至多还剩一个未知量，可以用 L 求出。为避免遗漏来自后窗的已知项，默认先代入第二窗，再消元第一窗。

### 换一组擦除

| 擦除 | 处理方式 |
| --- | --- |
| D2 或 L0 | `solve_local_vertical` 仅读组内四片，同列 XOR 直接写回 |
| D2、G+ | 组 0 解出的 D2[5] 直接加入 G+[7]，组 1 处理到 D6[1] 时再更新这个位置 |
| G+、G−，数据齐全 | 逐片代入两份 G，跳过联合消元 |
| D0、L0 | G+ 解 D0，L0 先累加 D1～D3，随后直接加上 D0，不再回读 D0 |
| D0、D1、G+ | G− 对齐 D1，先取右端，再用 L0 解 D0，同步补 G+ |
| D0、D1、D2、D4 | L1 修 D4，剩下的三片按 G+、L0、G− 映射 |
| D0、D1、D4、D5 | G+、G− 解 D0、D5，L0、L1 各自求 D1、D4 |
| D0、D1、G+、G− | 只剩 L0 约束两个未知量，拒绝恢复 |

## 3 初始化与消元的进度

**先保证写入位置已有初值，再保证求解位置已收到全部已知贡献。** 前者防止跨窗异或写到未准备的槽，或下一窗初始化时覆盖已有贡献。后者防止消元读取还会被后窗代入修改的值。以下用符号下标和左闭右开区间，LRC 代码里的长度、`pivot` 和进度均以字节计，1 符号为 32 B。

**普通 FastTT 8+3。** [`ErasureCodeTsx.cc`](../ErasureCodeTsx.cc#L515) 先准备两份 G 的起始区间。多片路径在第 i 轮初始化并代入第 i 窗，然后[消元第 i−1 窗](../ErasureCodeTsx.cc#L617)。第一轮只准备，最后一轮只消元。固定窗宽 16，足以覆盖 k=8 时最大 7 个符号的移位。

**FastTT-LRC。** [`decode_windows`](../ErasureCodeTsxLrcDecode.cc#L455) 采用相同的顺序。纯局部修复和单份 G 重建走垂直路径。下面以 k=8、缺 D2 和 D3 为例。G+ 对齐 D2，D2 槽下标 t 对应 G+ 的下标 `t+2`。

- **为什么要提前初始化？** 第一窗读第 0～15 列，D7[15] 会写到 D2 槽下标 `15+7−2=20`。两个 G 的目标槽统一多准备 `k−1=7` 列，第一窗准备 `[0,23)`，第二窗从 23 接着准备。每个位置只初始化一次。[`initialize`](../ErasureCodeTsxLrcDecode.cc#L290) 按目标长度截断，`pivot` 只影响校验取数和贡献位置。参与联立的 L 无移位，只准备本窗。独立输出由 Subs 直接写出。
- **为什么先代入下一窗？** 第二窗的 D0[16] 还会写到 D2 槽下标 `16−2=14`。等两组都完成第二窗代入，再[消元第一窗](../ErasureCodeTsxLrcDecode.cc#L472)。实验中最大移位不超过 15 个符号，第三窗最早从 `32−15=17` 开始影响输出，已碰不到第一窗。
- **怎样收尾？** 末窗之后再走一轮，只消元。`min(begin, size)` 截到片尾。若只有一窗，第一轮代入，第二轮消元。

每片 65 个符号时，最后一窗只有一个符号。下表列出**本轮新增**的范围。

| 代入输入 | 初始化 G+ 映射槽 | 联合消元 |
| --- | --- | --- |
| `[0,16)` | `[0,23)` | 等待 |
| `[16,32)` | `[23,39)` | `[0,16)` |
| `[32,48)` | `[39,55)` | `[16,32)` |
| `[48,64)` | `[55,65)` | `[32,48)` |
| `[64,65)` | 已准备完 | `[48,64)` |
| 无 | 无 | `[64,65)` |

## 4 Ceph 接口与实验约定

### 参数从哪里来

入口是 [`ErasureCodePluginTsxLrc.cc`](../ErasureCodePluginTsxLrc.cc)。插件继承 Ceph 的 `encode`、`decode` 和 `decode_concat`，实现选片和分片计算。未改 OSD 和 ECUtil。两种模式都只允许内存工具，守护进程会拒绝该 profile。

`bash coding_benchmark_lrc.sh 2048 20` 中的 `local-and-joint` 就是主例。TSX 版 benchmark 请求完整的 12 片。`--decode-only-erased` 先固定目标，`--use-minimum` 只传选中输入，`--verify` 逐片比较长度和字节。

[`ceph_erasure_code_benchmark.cc`](../ceph_erasure_code_benchmark.cc) 的 `decode_once` 从模拟擦除生成 `want`。官方接口 `minimum_to_decode` 调插件的 `_minimum_to_decode`。以第 2 节的请求为例，`want={0,1,4,9}`，`available` 是擦除后实际可用的片。只把选中的 `helpers` 传给解码。`want` 与输入键集都匹配时，`decode_chunks` 复用一次 `recovery`，否则重新映射。以 `want` 减实际输入确定擦除，避免把健康但未读的片视为缺片。

| 低层参数 | 进入函数时的内容 |
| --- | --- |
| `encode_chunks(want, encoded*)` 的 `want` | 要交回的片号，默认写入为全部 12 片 |
| `encoded` | 0～7 已有数据，8～11 由基类预分配。插件写入 8、9 前扩展全局输出。基类最后按 `want` 保留结果 |
| `decode_chunks(want, chunks, decoded*)` 的 `want` | 选片前确定的全部擦除编号，选片后原样传入 |
| `chunks` | 实际送入解码的片号和字节。没收到某片也可能只因本轮无需读它 |
| `decoded` | 基类引用输入并按首个输入片长分配缺片空间。FastTT 按实际目标重新确定片长，恢复结束后移除未填条目 |

调用公开的 `encode` 或 `decode` 时，输出 map 初始为空。基类在进入 `encode_chunks` 或 `decode_chunks` 前准备空间。`chunks` 与 `decoded` 是两个 map，已读片通常共享底层字节，对齐重建可能产生复制。函数返回 0 或负错误码，实际结果写进 `bufferlist`。

**少读不等于少分配。** 单缺 D2 时只读四片，基类仍给未传入的八片留空间。解码结束后只保留输入和目标。

### 对象、条带和片长

`k` 从 profile 读入，插件默认 8，实验脚本也显式传 `-P k=8`。实验插件接受 4 到 16 的偶数 `k`，每个局部组有 `k/2` 个数据片。`m=2` 固定为两份全局校验，加两份局部校验一共 `k+4` 片。数据片编号为 `0..k−1`，G± 为 `k,k+1`，L0/L1 为 `k+2,k+3`。例如 `k=6` 时，D0～D2 属于 L0，D3～D5 属于 L1，每份全局尾部为 160 B。

`get_chunk_size(object_size)` 接收一次编码的原始长度 `raw.length()`。每片主区 `B = 32 × max(1, ceil(object_size / (32 × k)))`。多一列符号要给 k 片各加 32 B，基类补零到 `k × B`。例如 k=8 时 257 B 放不进一列 256 B，故每片 64 B。`decode_concat` 返回补齐的 k 片数据。

- **内存测试。** `-s 16777216` 是一次 16 MiB 输入，含 8 个 2 MiB 数据片。每片 65,536 个符号，Di 内偏移 b 对应原始偏移 `i × B + b`。
- **Ceph 通用语义。** 对象可以跨多条带。`stripe_unit` 是池配置的单片条带单元，MON 用候选条带宽度 `k × stripe_unit` 检查插件算出的片长，显式配置时应相符。举例取每片 4 KiB、k=8，64 KiB 对象分两条 32 KiB 条带，`ECUtil::encode` 每次交给插件 32 KiB。4 KiB 来自此处的池配置示例，内存测试用 `-s` 确定长度。

### 全局校验的额外空间

`plugin=tsx_lrc` 需显式传 `mode`。每个 G 比主区多 `(k−1) × 32 B`，k=8 时多 224 B。D 和 L 始终等长。

| 模式 | 输出与解码 |
| --- | --- |
| `fasttt`（脚本默认） | G 直接包含主区和尾部，无需 Redis |
| `fasttt-redis` | 先以 MSET 保存尾部，再用 bufferlist 引用主区，所有输出片等长。只 GET 选中的 G，分开读取主区和回复中的尾部。重建 G 也要写回尾部 |

Redis 默认回环端口 6379，profile 用 `redis-port` 覆盖。键为 `fasttt:lrc:raw-tail:v1:<片号>:` 加该 G 首个 32 B 原始符号，同键可覆盖。按调用建连和释放，缺键返 ENOENT，长度或连接错误返 EIO。只模拟尾部开销。旧摘要格式需重编码。普通 TSX 使用 P0 首个符号作键。官方 v18.2.7 的 `ErasureCode::encode` 未使用 `encode_chunks` 的返回值，调试写失败时还要查插件和 Redis。

## 5 工作区与复现

### 现有机器

本机宿主 Ceph 根为 `/home/dsun/ceph`。先在 TSX 根分别核对两棵树。文内 `local_workspace/` 路径均相对 Ceph 根。

```bash
TSX_ROOT=$(git rev-parse --show-toplevel)
CEPH_ROOT=$(cd "$TSX_ROOT/../../.." && pwd)
git status --short --branch
git -C "$CEPH_ROOT" status --short --branch
git rev-parse HEAD
git -C "$CEPH_ROOT" rev-parse HEAD
```

已有容器 `fasttt_reef` 使用 Ubuntu 22.04、GCC 11.4、CMake 3.22.1，Ceph 挂载为 `/ceph`。先核实挂载和构建缓存。宿主运行 `docker exec -it fasttt_reef bash`，容器内进入 `/ceph/src/erasure-code/tsx`。

<details>
<summary>新工作区首次准备</summary>

按下面的命令取得 Ceph v18.2.7 和 TSX 研究分支。若分支已有新进展，可在 TSX 根用 `git log -1 --format=%H --grep='^FastTT-LRC r92 '` 定位本次实验版本。复现实验时记录两个仓库的实际提交号。

```bash
git clone --branch v18.2.7 --depth 1 --recurse-submodules https://github.com/ceph/ceph.git
cd ceph
git clone --branch research/ceph-v18.2.7 https://github.com/d-sun-cs/tsx.git src/erasure-code/tsx
cd src/erasure-code/tsx
```

在支持 AVX2 的宿主上，可选 `bash setup_container.sh` 创建并挂载工作区，之后用 `docker start -ai fasttt_ec` 进入。在新容器内以 root 安装依赖，已有环境跳过。

```bash
apt-get update
DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
  ca-certificates git build-essential gcc-11 g++-11 cmake ninja-build \
  autoconf automake libtool pkg-config nasm curl python3 python3-dev \
  python3-setuptools python3-pip cython3 python3-yaml python3-prettytable python3-sphinx \
  libssl-dev libcurl4-openssl-dev libsnappy-dev zlib1g-dev liblz4-dev libzstd-dev \
  libaio-dev libudev-dev libblkid-dev libkeyutils-dev xfslibs-dev \
  libgoogle-perftools-dev libexpat1-dev libcap-ng-dev libatomic-ops-dev \
  libsqlite3-dev uuid-dev libxml2-dev valgrind libhiredis-dev redis-server
```

如挂载目录的所有权导致 Git 拒绝访问，在专用容器内只把已核实的仓库路径加入 `safe.directory`。首次构建需要 Ceph 子模块和 Boost 1.79.0 归档。已验证现有容器，尚未验证公共空镜像从零安装。

</details>

### 构建和复测 LRC

在 TSX 根执行。只改文档时可以直接复测已安装插件。

```bash
bash recmake.sh 8
bash check_lrc.sh
bash coding_benchmark_lrc.sh 2048 20
```

- [`recmake.sh`](../recmake.sh) 调 [`update_cmake.sh`](../update_cmake.sh) 应用 `ceph-v18.2.7.patch`。父仓库接入集中在此脚本，当前只需 CMake 一处。迁移旧接入时会复原脚本可识别的基类、benchmark 和 BuildBoost 改动，遇冲突先核对。只构建所需纠删码目标并安装 TSX、ISA、Jerasure，构建列表仍含历史多线程目标。
- [`check_lrc.sh`](../check_lrc.sh) 运行 [接口测试](../TestErasureCodeTsxLrc.cc)。[`coding_benchmark_lrc.sh`](../coding_benchmark_lrc.sh) 使用 `build/bin/ceph_erasure_code_benchmark_tsx`。官方 v18.2.7 工具按 `k+m` 请求输出，默认布局会漏掉 10、11 号 L。TSX 工具用 `get_chunk_count()` 取全部片并支持选片和逐字节校验。
- 参数依次为每片 KiB、每项迭代次数和模式，默认 `2048 2000 fasttt`。脚本穷举一至三擦除并测典型四擦除。输出 `checks.csv`、`results.csv`、`commands.log`。`stripe_GiB_s` 按 8 个数据片的总量计算，`helper_bytes` 仅统计选片字节，不含 Redis 流量。
- 构建目录可设绝对路径 `BUILD_DIR`。安装目录默认为 `/usr/local/lib/ceph/erasure-code`，可统一设置绝对 `INSTALL_PREFIX` 或用 `PLUGIN_DIR` 指定测试插件。脚本可设 `CPU` 和 `RESULT_DIR`，默认取可用最小 CPU、单线程，结果写入 `local_workspace/ec-tests/` 下独立目录。

**单独复现第 3 节的 D2、D3 跨窗例子。** 输入 `8 × 65 × 32 = 16640 B`，每片 65 个符号，末窗只剩一个符号。这是正确性测试。

```bash
../../../build/bin/ceph_erasure_code_benchmark_tsx \
  --erasure-code-dir /usr/local/lib/ceph/erasure-code \
  -p tsx_lrc -P mode=fasttt -P k=8 -P m=2 -P locality=4 \
  -w decode -s 16640 -i 1 --erased 2 --erased 3 \
  --use-minimum --decode-only-erased --verify -v --input-pattern random --input-seed 10
```

检查实验上限时，改为 `k=16`、`locality=8`、`-s 33280` 和 `--erased 14 --erased 15`，每片仍为 65 个符号。

<details>
<summary>可选的 Redis 复测与第一部分复现</summary>

FastTT Redis 模式和普通 TSX 对照先用 `redis-cli ping` 检查 PONG。仅在独立环境没有 Redis 时执行下面第一行。

```bash
redis-server --bind 127.0.0.1 --port 6379 --save '' --appendonly no --daemonize yes
bash coding_benchmark_lrc.sh 2048 20 fasttt-redis
bash check_correctivity.sh
bash coding_benchmark_cases.sh 8 3 2048 2000
```

Redis 模式用 `REDIS_PORT` 选端口，计时包括建连和命令。仅在可丢弃的 Redis 上运行 `LRC_REDIS_TEST_PORT=16379 bash check_lrc.sh` 做故障测试。普通插件脚本 `check_correctivity.sh` 对照 ISA Cauchy、Jerasure cauchy_good，默认 4 组、48 命令、6522 种组合。8+3 另含 naive/map/win/merge。单组示例为 `bash check_correctivity.sh 6 2 64 random`。

完整性能矩阵 163 项，每项预热两次，再对相同位置测常量输入。记录 `results.csv` 和 `summary.csv`。本机 Xeon 8358 与论文 i9-14900K 不同，ISA-L 也会选择 SIMD 路径，已有数据仅部分复现原论文趋势。

```bash
for pair in '6 2' '6 3' '8 3' '10 4'; do
  read -r k m <<< "$pair"
  bash coding_benchmark_cases.sh "$k" "$m" 2048 2000
done
```

</details>

### 工作区约定

- 新执行脚本放 TSX 根，不恢复 `repro/` 包装或旧集群脚本。保留 docs、archive 和编辑器配置。不要自动应用 AVX512 stash。旧 build、论文、备份和实验产物放在 `local_workspace/`，不混入构建或推送。
- 旧构建在 `local_workspace/build-archives/ceph-v20.2.0-avx512-20261101`，环境备份在 `local_workspace/environment-backups/` 下。不要复用旧缓存、清理其他工作区容器或改动已有 Redis。
- 远端 `git@github.com:d-sun-cs/tsx.git`。本机仓库局部 `core.sshCommand` 使用专用 Deploy key 和独立 known_hosts。新机器单独配置凭据。不要迁移私钥。旧令牌文件留空。文档和代码不会自动提交或推送。

## 6 验证记录

以下证据均在本机 Ceph 根的 `local_workspace/ec-tests/`。缺少本地日志时按第 5 节复测。记录 CPU、绑核、编译器、SIMD、输入与种子、预热和轮次、擦除目标、选片集合、尾部模式、计时范围及吞吐分母。随机数据验证与常量输入计时分开。ISA-L 对照使用独立插件，限双方可恢复的相同用例，普通 8+4 的容错口径不同。

### 当前验证与实验边界

**r92 组级 TPS。** 本机目录 `tsx-lrc-group-tps-20261224-q16GADwy/` 保留 r90 与 r92 代码、插件、计时和跟踪记录。`installation.log` 核对构建、安装和实测插件一致。r90 基线另见 `tsx-lrc-one-window-20261220-jhVyYh7Z/`，k=32 仅提前一窗的反例见 `tsx-lrc-window-20261220-MjBJrfW1/trace.log`。

- **正确性。** `r92/checks.log` 中 k=8、2 MiB/片，片内和 Redis 各 793 种一至四擦除，723 种逐字节正确、70 种预期拒绝，选片与 r90 一致。两模式均通过 `coding_benchmark_lrc.sh 2048 20`。片内偶数 k=4～16、1 和 33 符号共 31,136 例与 r90 一致。[接口测试](../TestErasureCodeTsxLrc.cc#L427) 另覆盖两个方向、每个独立缺片位置、重建 L 和只剩一列的末窗。
- **访存。** Lackey 只计 `decode_chunks` 内预分配的分片数据区，片内模式、k=8。每片 65 符号，723 种可恢复组合均通过 Memcheck。5,744 份输入未见重复读。512 份独立数据输出和 128 份独立 L 输出均为每符号 0 读 1 写，其中 580 份较 r90 减少，60 份纯局部输出原本就只写一次。其余 1,864 份输出逐符号读写量不变。见 `extra-counts.log` 和 `trace-r92/shards.csv`。
- **交叉验证。** 另测 144 条路径，含强制改选 G± 的对照，65 符号和 2 MiB 均通过直接与公开解码。`r92/short/shards.csv` 中 48 种默认跨组 2+1 的独立输出均为每符号 0 读 1 写。
- **2 MiB 实例。** 缺 D0、D1、D4，D4 从读 8 MiB、写 10 MiB 降至只写 2 MiB。其余输入和 D0、D1 槽访问量不变。少 16 MiB 指分片缓冲区加载与写回，不能推算 DRAM 流量。对照 `r92/large/shards.csv` 与 `tsx-lrc-memory-20261223-Y3Kmrinh/large/shards.csv`。
- **计时。** `measure.py`，片内、2 MiB/片、CPU 63 单线程。随机种子 1 验证选片和内容。常量输入预热后交替 6 轮 × 64 次，含选片与分配。按组合比较两版耗时中位数，48 种 2+1 全部下降，降幅中位数 7.71%（3.76%～12.10%，286/288 对更快）。D0、D1、D4 从 1.029 降至 0.915 ms。再缺 G− 时从 1.264 降至 1.153 ms。同组 D0、D1、D2 只变化 −0.16%。见 `r92/{all,ctrl}/summary.csv` 和 `times.csv`。
- **归因限制。** 初版通用按列循环在八个抽测组合中耗时增幅中位数 13.83%（`v1/quick/`）。r92 的结果包含默认组宽的四输入展开和移位地址计算简化。r90 已有创新点一，以上计时不能证明第一项的独立收益。

- **r87 三数据片观察。** `tsx-lrc-3data-20261219-Z5eDkDWF/verify.py` 使用 r73 诊断工具在选片前屏蔽另一组 L。r84 片内模式、8+2+2、2 MiB/片、种子 1。`verify.csv` 中 8 种同组、48 种跨组均读 5 份幸存数据、G± 和中间片的 L，逐字节通过。只验证可行性。
- **r85 双组各缺两片。** `tsx-lrc-2plus2-20261218-TOVBDkaW/` 的 `scheduling.diff` 仅推迟消元至整条带代入后，保留 r84 映射、16 符号窗和方程。两版 36 组随机数据验证通过，选片一致。片内、2 MiB/片、CPU 11 单线程、含选片，常量输入交替 6 轮 × 80 次。分窗消元各组中位耗时均降低，降幅中位数 12.46%（204/216 对更快）。仅反映调度收益。见 `compare.py`、`summary.csv`、`masks.csv`。
- **r84 正式实现。** `tsx-lrc-direct-20261218-TRsh80Tj/final/`。片内和 Redis 各 793 种 2 MiB 擦除。一至四片分别正确 12、66、220、425 种，与 r83 选片和判定一致。四数据片 68/70，无法恢复同组四片。相对 r72，r75 补齐两组各缺两份数据的 36 种，编码未变。两模式非整窗 Memcheck 通过。当时另测偶数 k=4..32，当前范围以第 0 节为准。见 `contract.log`、`audit-layouts.log`、`*-masks.txt`。
- **访存与时间分开看。** r84 的 `buffer-io.csv` 中 71 个短片用例未见输入字节重读，目标槽仍可能多次读写。移除解码 NMA 后，D0+D1+D2 的 D0[7] 从 4 读 4 写升到 8 读 8 写。`timing-summary.csv` 中该组合 1.209 → 1.162 ms，但 D0+D1 从 0.885 → 0.944 ms，第 2 节主例从 1.279 → 1.338 ms。选择逐片代入以简化实现，未取得普遍加速。指令级访问量不能直接当作 DRAM 流量。

<details>
<summary>历史对照、复现线索和暂缓工作</summary>

| 要核查的问题 | 证据与边界 |
| --- | --- |
| 可恢复性 | `tsx-lrc-funnel-review-20261213-MDrhghAn/` 的显式分派与移位多项式秩在默认布局一致。`fasttt-lrc-full-20261209-xZNnCXH6/coverage-algebra.csv` 的独立可解性列可复核。该目录的历史 ISA 组合实现不代表所有 RS 类 LRC |
| 不同选片的代价 | `tsx-lrc-planner-review-20261213-2zJcwv6N/` 有 `benchmark-with-helper-filter` 和 `positions.csv`。旧插件中 48 种跨组三缺片改选 G± 与中间片的 L，耗时降幅中位数 14.78%。同为 8 个输入，多一份 G 尾部。勿套用到当前实现 |
| 旧解码路径 | `tsx-lrc-local-reuse-20261217-AAsuLcmV/final/` 保留解码合并版。`tsx-lrc-maperasure-20261217-DzzAMHJZ/final/` 中独立任务也占映射槽。当前分开绑定、共用加载。`tsx-lrc-members-20261217-Rx4pB11R/final/` 记录选片结果复用 |
| 旧 Redis 基线 | `19bd227` 用整片摘要。`bb11837af1547de13cd8124e530b7d918e0071cf` 已换原始符号键。`3c6be659a14a48cb87247b028c1ef87800b33c95` 含分窗原地解码和输入复用。见 `fasttt-lrc-published-3c6be65-20261123-1yDTPD5I/comparison.csv`。旧格式计时分开报告 |
| 第一部分 | 各优化阶段见 `fasttt-lrc-avx2-stages-20261122-VXD12nyj/`（旧 LRC 摘要版）。普通插件对照见 `fasttt-perf-initial-UzUXGWio/report.md`。原论文附录复测记录在 `local_workspace/paper-reproduction/appendix-report-20261102.md` |
| 暂缓的多线程 | `bda0421` 的 `tsx_mt` 为 8+3 原型，按输出范围划分线程，同一实例共享预算。已测编码、P0 可用的单数据片恢复和校验重建。历史入口 `bash coding_benchmark_mt.sh 4 4 30` 会创建独立 Redis，默认端口 16379。结果在 `tsx-mt-prototype-20261124-weacYSqB/`。当前无需运行 |

</details>

## 7 维护约定

本文同时服务读代码的人和接手的 agent。只维护这一份设计与进度说明。[CodeTour 导览](fasttt-lrc-codetour.md) 保留逐步读代码的索引。更新时替换旧结论，保留例子、复现条件和仍影响决策的反例。临时问答、周报和逐轮流水不写入正文。

- 设计先逐点确认。将研究观察、待验证设计、现有代码、已构建产物、正确性、性能和集群验证分开。每次实质更新联动第 0、1、6 节及相关实现。代码按小步构建和测试，文档修改核对链接、示例和实际状态。
- 主 agent 独占写入。排他创建 `docs/.fasttt.lock`，写入维护者、开始时间和基于的修订号。持锁重读最新文件，遇修订变化重新合并。已有锁先核实持有者，不按时间直接删除。
- 先写同目录唯一的 `.fasttt.*.tmp`，检查 UTF-8、围栏、相对链接和工作区状态。原子替换 `docs/fasttt.md` 后释放自己的锁。依当次授权提交或推送，核实远端提交号后再标为已发布。
