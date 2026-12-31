# FastTT 设计与开发指南

修订 **r105** · 2026-12-31 · Ceph v18.2.7 · FastTT AVX2 / ISA-L 原生分派

**当前只推进 FastTT-LRC 的系统级优化。** 先看[论文边界](#1-论文范围与下一步)，读实现从[一次修复](#2-一次修复怎样用到四份校验)开始。修改解码前先看[跨窗依赖](#3-初始化与消元的进度)。接手工作区时核对下表，再按[构建与测试](#5-工作区与复现)复现，已有结论见[验证记录](#6-验证记录)。

## 0 当前状态

| 项目 | 接手时要知道的事实 |
| --- | --- |
| 父仓库 | 官方 Ceph `v18.2.7@6b0e988052ec84cf2d4a54ff9bbbc5e720b621ad`，detached HEAD。父树只改 `src/erasure-code/CMakeLists.txt` |
| 插件仓库 | `src/erasure-code/tsx` 是独立 Git 仓库 `d-sun-cs/tsx`，分支 `research/ceph-v18.2.7`。接手时用 `git status --short --branch` 核对本地与远端跟踪分支 |
| 插件与实验 | 普通 `tsx` 和 `tsx_lrc` 默认片内尾部，固定擦除与编码默认预分配。原生 `isa` 与 `lrc` 从 Ceph 插件目录加载，保留自动指令选择。用 `-v` 核对 `isa_policy=ceph-native` |
| 当前结论 | 8+2+2 是数据局部布局，任意三缺可修，四缺可修 425/495。r105 已完成原生插件覆盖和交集计时。普通 FastTT 对照仍区分 r101 含数据和 r104 纯校验，未混用批次 |
| 实验边界 | 单机内存 benchmark，k 取 4～16 的偶数。每实例串行，整次恢复所有模拟丢失片。每片主区 2 MiB，符号 256 位（32 B）。不启动集群，不假设真实 OSD 部分请求、同实例并发或持久化已验证 |

## 1 论文范围与下一步

| 论文部分 | 研究问题 | 当前决策 |
| --- | --- | --- |
| 第一部分 | FastTT 对 Two-tone Shift-XOR 纠删码的系统级优化 | CFWP、NMA、EPM、TPS 已满足论文需要。维护高效基线，两版同步通用实现改进，停止深挖新策略 |
| 第二部分 | FastTT 扩展至 LRC 后的系统级优化 | 当前唯一研究重点。每个创新点都要说明局部组、局部校验或局部与全局的协作带来了什么独有的优化机会 |

**研究边界。** 去掉局部组，换回普通 FastTT 的同列校验 P0，方法还能原样成立吗？若能，归入通用实现技巧。连续复制、循环展开、判断外提、寄存器复用等用于公平对照，不单列为论文创新。多线程 `tsx_mt` 暂缓。非研究重点保留能说明方法、验证正确性和公平计时的最小实现，例如只提前一窗。

**分类。** 8+2+2 的两个 G 都在局部组外。按 [Azure LRC](https://www.usenix.org/system/files/conference/atc12/atc12-final181_0.pdf#page=2) 对应 8 数据、2 局部、2 全局，按 [Gopalan 等的 data-local 定义](https://arxiv.org/pdf/1307.4150#page=3) 是 `(k,r,h)=(8,4,2)` 的分组。单数据片修复只读 4 片。整片最小距离为 4，改变 D0 只影响 D0、L0、G±。四缺能修当且仅当两个五片组各有缺片，L 也计入。实测覆盖符合该分组的最大可恢复性判据，限本配置和含尾部的整片擦除。不要外推成任意四缺、一般标量码定理或故障概率。

### 创新点一 · 分层过滤并保留局部方程参与联解

**观察。** 本组 L 单独解不了多片时，仍能参与全局求解。[Azure LRC 第 2.2.1 节](https://www.usenix.org/system/files/conference/atc12/atc12-final181_0.pdf#page=3) 也使用局部方程。这里要利用的是 L 只覆盖本组，因而在移位消元的代入和反馈中都能省去组外更新。每组最多分担一个缺片。单缺独立修，多缺保留 L 参加联解，减少不必要的组外更新。只说明这条系统设计理由，不声称所有机器上耗时最优。

**已实现。** 以同组缺 D0、D1、D2 为例。**Init** 将 G+、L0、G− 分别对齐到 D0、D1、D2 的最终地址。**Subs** 仅将 D3 代入 L0，D4～D7 仍参与 G。**Elim** 从 G± 取到两端后，只在所属组的 L 中消去它们，得到 `D1[t] = L0[t] ⊕ D3[t] ⊕ D0[t] ⊕ D2[t]`。两组各缺两片时，两份 L 分别接收本组端点。见 [组内代入](../ErasureCodeTsxLrcDecode.cc#L300) 和 [同组反馈](../FastTTDecode.h#L163)。

**证据边界。** 与 P0 对照，k=8 时仅这条同列方程由每符号 7 次 XOR 降至 3 次。D1 槽实测每符号 2 读 3 写，两个端点在 Elim 合并为一次读改写。组外输入仍需读取，整体访存和耗时要单测。跨组缺 D0、D1、D4 时，指定 G± 和 L0 也能解出三片，但默认会先用 L1 独立修 D4。不要把指定选片的结果当成默认路径。

### 创新点二 · 按局部组选择遍历方式（组级 TPS）

**观察。** 缺 D0、D1、D4 时，组 0 有移位依赖，组 1 的每一列却可独立求解。同一次 Subs 可以给两组选择不同的遍历方式。

| 阶段 | r92 怎样处理 D0、D1、D4 同缺 |
| --- | --- |
| Init | G+ → D0、L0 → D1。`sources[4]` 指向 L1，`local[1].output` 指向 D4。D4 不清零、不预拷 L1 |
| Subs | 组 0 水平遍历，逐片代入 D2、D3。组 1 垂直遍历，按列在寄存器求 `D4[t] = L1[t] ⊕ D5[t] ⊕ D6[t] ⊕ D7[t]`，只写一次。D4～D7 各自按移位贡献给 G+，L1 不进 G |
| Elim | 前一窗用 G+ 和 L0 联立求 D0、D1。D4 已在 Subs 完成，无需回读。若还缺 G−，两个阶段的新数据都要补到 G− |

**实现与边界。** [按组分派](../ErasureCodeTsxLrcDecode.cc#L422) 复用选片决定，独立任务走[垂直遍历](../ErasureCodeTsxLrcDecode.cc#L306)，其余组走[水平遍历](../ErasureCodeTsxLrcDecode.cc#L288)。独立重建 L 时只把原数据送给 G。独立求解时输出每符号 0 读 1 写，联合方程和待重建的 G 仍要反复更新。第 6 节给出 r90 对照。下一步若要分别归因，需单测四输入展开带来的收益。

**比较原则。** 普通 FastTT 对照沿用 P0 → L0 的配对和相同实现优化。对 RS 同时报告 8+3（同为任意三缺可修）和 8+4（同为四份校验），LRC 的两份 G 合计另有 448 B 尾部。先列含校验的全部恢复范围，再按双方可修的相同数据片号配对计时。Vandermonde 与 Cauchy 各自固定，报告同一批中平均更快的一种并保留另一种。只用 Ceph 安装的原生插件，不复制、改写或限制 ISA-L，不在外部另做矩阵联解。

**访存口径。** B 为每片主区字节数，k 为数据片数，r=k/2 为每组数据片数。分阶段统计分片缓冲区的逻辑读写，另列不同输入片数，不据此推算 DRAM 流量。以 D0、D1 同缺为例，Subs 中两版都读 (k−2)B 幸存数据并更新 G+。同列目标 P0 需更新 (k−2)B，L0 只需 (r−2)B，每次更新各读写一次。忽略移位边界，Subs 总量由 5(k−2)B 降到 (3k+2r−10)B，同为 Θ(kB)，省 2(k−r)B。

### 继承自普通 FastTT 的实现

| 优化 | 普通 FastTT | LRC实现 |
| --- | --- | --- |
| EPM | [普通版](../ErasureCodeTsx.cc#L231)按 G+、P0、G− 绑定 `maperasure`。幸存校验按窗拷入缺数据槽，缺校验映射到自身输出 | 联合行同样使用 `MappedParity`。同列行按组选择 L0、L1。独立任务直接写 `local[group].output` |
| CFWP | 编解码按 16 个符号划窗，按需初始化，代入领先消元一窗以覆盖移位 | 同样以 16 个符号为一窗，联合解码固定先代入第 i 窗，再消元第 i−1 窗 |
| NMA | 完整编码和多校验重编共用 [encode_windows](../FastTTEncode.h#L57)，成对读取相邻数据并在寄存器合并移位贡献 | 按输出选择 G 和 L。若还缺数据，仍逐片代入和按组求解，不在 Subs 中用 NMA |
| TPS | 单缺数据或 P0 按列异或，单缺 G 先对齐移位再按列异或 | 单片入口沿用普通版 TPS。单 G 和纯局部恢复都复用 [FastTTVertical.h](../FastTTVertical.h) 的四列循环。混合修复按组选择遍历方式，独立组在同一轮给 G 贡献 |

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

两版的 `encode_chunks` 通过 `write_parities` 绑定全部输出，再调用 [encode_parities](../FastTTEncode.h#L112)。每窗 16 个符号，相邻数据片成对加载，合并移位贡献并更新本组同列校验。FastTT-LRC 独立实现，不嵌套 ISA 子码，也无需配置 Ceph LRC 的 `layers`。

### 选片先定任务，再取输入

[`map_erasures`](../ErasureCodeTsxLrcDecode.cc#L24) 分配任务，[`collect_helpers`](../ErasureCodeTsxLrcDecode.cc#L75) 决定读取哪些片。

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
- **远离片首片尾的窗口。** 默认每组四片，离两端至少 7 列时，[直接展开四输入](../ErasureCodeTsxLrcDecode.cc#L315)。先用求出的 D4 替换寄存器里的 L1，再将四份数据按正序、反序异或到两个 G 的连续位置。其他组宽和两端窗口[逐项检查移位范围](../ErasureCodeTsxLrcDecode.cc#L356)。两条路径均不借 D4 槽保存部分和。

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

### 只缺校验时复用编码

[普通版](../ErasureCodeTsx.cc#L213)确认数据都在，[LRC](../ErasureCodeTsxLrcDecode.cc#L140)检查 `erased = targets & ~inputs` 是否只含校验。两版都把缺失的目标交给 `write_parities`。例如仅补 G+、G−、L0，选片后只读到 D0～D7。即使基类还预留了 L1 的空槽，L1 也不在目标内。健康或未读的校验都不写。

[ParityOutputs](../FastTTEncode.h#L46) 只绑定目标地址。普通版同列输出为 P0，宽度 k。LRC 为 L0、L1，宽度 k/2。共享内核按输出选择遍历方式。

- **只补 P0 或 L。** `xor_columns` 只读要重编的组。只补 L0 时只取 D0～D3。两份 L 都缺时两组各算一次。
- **只补一个 G。** 直接按列调用 `rebuild_global`，含移位尾部，每列只写一次。
- **含 G 的多校验。** 选择 `encode_windows`。前两个模板参数控制正反移位，第三个控制同列校验。双 G 用 `<true,true,false>`，再补 L0 时第三项默认为真，仅前半组有同列输出。k=6 时 D2/D3 跨组，分别判断两份 L 是否要写。首写覆盖，重叠区才异或，无需独立清零和消元。

片内模式单缺 D2 且收到其余所有片时，用 [repair_one_data](../ErasureCodeTsxLrcDecode.cc#L180) 读 D0、D1、L0、D3 直接写回。其余含数据请求走 `repair_data`，沿用上文的映射、代入和消元。

以 G+ 为例。每片有 n 个符号，前 7 列和末尾 7 列只有部分输入有效。[共享函数](../FastTTVertical.h#L43) 先完成这两段，再沿每片移动本次调用的读指针。G+[7] 对应 D0[7]、D1[6]、…、D7[0]，G−[7] 刚好反过来。下一列八个地址都前进 32 B。于是中间的 n−7 列可以直接用[四列展开的垂直 XOR](../FastTTVertical.h#L11)，每列写一次。若同时缺其他片，要结合 L 的任务决定走哪条路径。

### 换一组擦除

| 擦除 | 处理方式 |
| --- | --- |
| D2 或 L0 | [纯局部恢复](../ErasureCodeTsxLrcDecode.cc#L278)每列读本组四片、写一个结果。每轮算四列，k=6 时每列读三片，仍可一次算四列 |
| D2、G+ | 组 0 解出的 D2[5] 直接加入 G+[7]，组 1 处理到 D6[1] 时再更新这个位置 |
| 仅 G+、G− | [共享双 G 分窗循环](../FastTTEncode.h#L139)，不写 P0 或 L。若还缺 L0，同一遍遍历顺带写 L0 |
| G+、G−、L0、L1 | 四个校验地址全部绑定，执行与完整编码相同的计算，省略重新切片 |
| D0、L0 | G+ 解 D0，L0 先累加 D1～D3，随后直接加上 D0，不再回读 D0 |
| D0、D1、G+ | G− 对齐 D1，先取右端，再用 L0 解 D0，同步补 G+ |
| D0、D1、D2、D4 | L1 修 D4，剩下的三片按 G+、L0、G− 映射 |
| D0、D1、D4、D5 | G+、G− 解 D0、D5，L0、L1 各自求 D1、D4 |
| D0、D1、G+、G− | 只剩 L0 约束两个未知量，拒绝恢复 |

## 3 初始化与消元的进度

**先保证写入位置已有初值，再保证求解位置已收到全部已知贡献。** 前者防止跨窗异或写到未准备的槽，或下一窗初始化时覆盖已有贡献。后者防止消元读取还会被后窗代入修改的值。以下用符号下标和左闭右开区间，LRC 代码里的长度、`pivot` 和进度均以字节计，1 符号为 32 B。

**两版共用的水平解码。** [普通版](../ErasureCodeTsx.cc#L290)和[没有独立局部任务且至多一条同列行的 LRC](../ErasureCodeTsxLrcDecode.cc#L401) 都调用 [`decode_horizontal`](../FastTTDecode.h#L201)。每份幸存数据绑定一个 `Survivor`，只保存原地址和目标偏移。缺 D0、D1 时，D4 的 `to.local` 在普通版指向 D1 槽，在 LRC 为空。相同的 [Subs](../FastTTDecode.h#L104) 在内区按片选目标，D4 因此少更新一行。[Elim](../FastTTDecode.h#L142) 合并同列反馈，写回结果后直接用寄存器前推。

**分组处理。** [`decode_windows`](../ErasureCodeTsxLrcDecode.cc#L381) 处理含数据丢失的请求，只有独立局部任务时直接按列异或。有独立组参与全局计算，或两条 L 同时联立时，每窗按组分派，沿用相同的 Init、水平代入和 Elim。以下两版都先代入第 i 窗，再消元第 i−1 窗。以 k=8、缺 D2 和 D3 为例，G+ 对齐 D2，D2 槽下标 t 对应 G+ 的下标 `t+2`。

- **为什么要提前初始化？** 第一窗读第 0～15 列，D7[15] 会写到 D2 槽下标 `15+7−2=20`。两个 G 的目标槽统一多准备 `k−1=7` 列，第一窗准备 `[0,23)`，第二窗从 23 接着准备。每个位置只初始化一次。[`initialize`](../FastTTDecode.h#L72) 按目标长度截断，`pivot` 只影响校验取数和贡献位置。参与联立的 L 无移位，只准备本窗。独立输出由 Subs 直接写出。
- **为什么先代入下一窗？** 第二窗的 D0[16] 还会写到 D2 槽下标 `16−2=14`。等两组都完成第二窗代入，再[消元第一窗](../FastTTDecode.h#L223)。实验中最大移位不超过 15 个符号，第三窗最早从 `32−15=17` 开始影响输出，已碰不到第一窗。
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

入口是 [`ErasureCodePluginTsxLrc.cc`](../ErasureCodePluginTsxLrc.cc)。LRC 插件继承 Ceph 的 `encode`、`decode` 和 `decode_concat`，实现选片和分片计算。未改 OSD 和 ECUtil。两种模式都只允许内存工具，守护进程会拒绝该 profile。

`bash coding_benchmark_lrc.sh 2048 20` 中的 `local-and-joint` 就是主例。下面跟随脚本的随机校验和公开接口。编码请求完整的 12 片。解码时 `--decode-only-erased` 先固定目标，`--use-minimum` 只传选中输入，`--verify` 逐片比较长度和字节。

[`ceph_erasure_code_benchmark.cc`](../ceph_erasure_code_benchmark.cc) 的 `decode_once` 从模拟擦除生成 `want`。官方接口 `minimum_to_decode` 调插件的 `_minimum_to_decode`。以第 2 节的请求为例，`want={0,1,4,9}`，`available` 是擦除后实际可用的片。只把选中的 `helpers` 传给解码。`want` 与输入键集都匹配时，`decode_chunks` 复用一次 `recovery`，否则重新映射。以 `want` 减实际输入确定擦除，避免把健康但未读的片视为缺片。

| 低层参数 | 进入函数时的内容 |
| --- | --- |
| `encode_chunks(want, encoded*)` 的 `want` | 要交回的片号，默认写入为全部 12 片 |
| `encoded` | 0～7 已有数据，8～11 由基类预分配。插件写入 8、9 前扩展全局输出。基类最后按 `want` 保留结果 |
| `decode_chunks(want, chunks, decoded*)` 的 `want` | 选片前确定的全部擦除编号，选片后原样传入 |
| `chunks` | 实际送入解码的片号和字节。没收到某片也可能只因本轮无需读它 |
| `decoded` | 基类引用输入并按首个输入片长分配缺片空间。FastTT 按实际目标重新确定片长，恢复结束后移除未填条目 |

调用公开的 `encode` 或 `decode` 时，输出 map 初始为空。基类在进入 `encode_chunks` 或 `decode_chunks` 前准备空间。`chunks` 与 `decoded` 是两个 map，已读片通常共享底层字节，对齐重建可能产生复制。函数返回 0 或负错误码，实际结果写进 `bufferlist`。

**同样只缺 D2，校验和计时怎样区别？** 公开接口校验只选四片，基类仍给未传入的八片留空间。默认测速把十一份幸存片都传入，提前备好一个 D2 输出槽，进入 `repair_one_data`。插件只读取本组四片的内容，两条路径的 D2 要逐字节相同。

### 对象、条带和片长

`k` 从 profile 读入，插件默认 8，实验脚本也显式传 `-P k=8`。实验插件接受 4 到 16 的偶数 `k`，每个局部组有 `k/2` 个数据片。`m=2` 固定为两份全局校验，加两份局部校验一共 `k+4` 片。数据片编号为 `0..k−1`，G± 为 `k,k+1`，L0/L1 为 `k+2,k+3`。例如 `k=6` 时，D0～D2 属于 L0，D3～D5 属于 L1，每份全局尾部为 160 B。

`get_chunk_size(object_size)` 接收一次编码的原始长度 `raw.length()`。每片主区 `B = 32 × max(1, ceil(object_size / (32 × k)))`。多一列符号要给 k 片各加 32 B，基类补零到 `k × B`。例如 k=8 时 257 B 放不进一列 256 B，故每片 64 B。`decode_concat` 返回补齐的 k 片数据。

- **内存测试。** `-s 16777216` 是一次 16 MiB 输入，含 8 个 2 MiB 数据片。每片 65,536 个符号，Di 内偏移 b 对应原始偏移 `i × B + b`。
- **Ceph 通用语义。** 对象可以跨多条带。`stripe_unit` 是池配置的单片条带单元，MON 用候选条带宽度 `k × stripe_unit` 检查插件算出的片长，显式配置时应相符。举例取每片 4 KiB、k=8，64 KiB 对象分两条 32 KiB 条带，`ECUtil::encode` 每次交给插件 32 KiB。4 KiB 来自此处的池配置示例，内存测试用 `-s` 确定长度。

### 全局校验的额外空间

**两版省略 `mode` 都默认用 `fasttt`，尾部与主区连续。** 每份 G 长 `B + (k−1) × 32 B`，k=8 时为 2,097,376 B。其余片长 B。两份 G 合计多 448 B，两版相同。普通版 `m=3`，片内模式将 B 向上补齐到完整的 16 符号窗（512 B）。LRC 只补到整符号。2 MiB 的主区两边都无需补齐。

- **两版共用** [`prepare_output`](../FastTTDecode.h#L36)。仅当输出长度不符时换成连续对齐空间，不复制原主区。幸存 G 解数据时目标长 B，重建 G 时目标含完整尾部。越过目标的移位直接跳过。
- **兼容 Redis。** 仅显式传 `-P mode=fasttt-redis` 才走旧路径。`tsx` 连接回环 6379，以 P0 首符号为键，完整生成三份校验时打包两个尾部。片长按 32 B 符号取整，旧实验的整符号输入长度不变。需要读尾部且 P0 已丢时，先用幸存数据和两端方程求键。`tsx_lrc` 经 MSET 保存尾部再裁成主区，按需 GET，重建 G 时写回。键含片号与 G 首个符号，端口可用 `redis-port` 指定。Ceph v18.2.7 基类 `encode` 忽略 `encode_chunks` 返回值，调试写失败需核对输出与 Redis。片内模式无需 Redis 服务，构建仍链接 hiredis。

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

按下面的命令取得 Ceph v18.2.7 和 TSX 研究分支。复现 r96 前先确认有 `FastTTVertical.h`、对照脚本和 benchmark 的 `--public` 选项，r92 未包含这些改动。复现实验时记录两个仓库的实际提交号。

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
  libsqlite3-dev uuid-dev libxml2-dev valgrind libhiredis-dev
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

- [`recmake.sh`](../recmake.sh) 调 [`update_cmake.sh`](../update_cmake.sh) 应用 `ceph-v18.2.7.patch`。父仓库接入集中在此脚本，当前只需 CMake 一处。迁移旧接入时会复原脚本可识别的基类、benchmark 和 BuildBoost 改动，遇冲突先核对。只构建所需纠删码目标并安装 TSX、ISA、LRC、Jerasure，构建列表仍含历史多线程目标。
- [`check_lrc.sh`](../check_lrc.sh) 运行 [接口测试](../TestErasureCodeTsxLrc.cc)，需同时构建普通版和 LRC。[`coding_benchmark_lrc.sh`](../coding_benchmark_lrc.sh) 使用 `build/bin/ceph_erasure_code_benchmark_tsx`。官方 v18.2.7 工具按 `k+m` 请求输出，默认布局会漏掉 10、11 号 L。TSX 工具用 `get_chunk_count()` 取全部片并支持选片和逐字节校验。
- LRC 脚本默认每片 2048 KiB，每项 2000 次。穷举一至三擦除并测典型四擦除。输出 `checks.csv`、`results.csv`、`commands.log`。`stripe_GiB_s` 按 8 个数据片的总量计算。`helper_bytes` 仅指另做正确性检查时的选片字节。
- 构建目录可设绝对路径 `BUILD_DIR`。安装目录默认为 `/usr/local/lib/ceph/erasure-code`，可统一设置绝对 `INSTALL_PREFIX` 或用 `PLUGIN_DIR` 指定测试插件。脚本可设 `CPU` 和 `RESULT_DIR`，默认取可用最小 CPU、单线程，结果写入 `local_workspace/ec-tests/` 下独立目录。

### 原生 ISA-L 与 FastTT-LRC 的交集测试

在容器的 TSX 根运行，CPU 57 换成可用核。首个参数为 0 时只核对恢复范围。

```bash
export PLUGIN_DIR=/usr/local/lib/ceph/erasure-code OMP_NUM_THREADS=1
mkdir -p /ceph/local_workspace/ec-tests
out=$(mktemp -d /ceph/local_workspace/ec-tests/native-peers-XXXXXXXX)
taskset -c 57 /ceph/build/bin/ceph_erasure_code_benchmark_tsx_peers 5 24 >"$out/raw.csv" 2>"$out/peers.log"
python3 summarize_lrc_peers.py "$out/raw.csv"
```

[对照程序](../BenchLrcPeers.cc) 枚举一至四缺，`minimum_to_decode` 选片后用 `decode` 还原并逐片核对。原生 LRC 若不能一次补齐，先修数据和 G，再用已验证的分片重建 L。按 [Ceph 的 layers 配置](https://docs.ceph.com/en/reef/rados/operations/erasure-code-lrc/) 测局部组含 G 和只保护数据两种布局。不可修组合的选片失败会写日志。[汇总脚本](../summarize_lrc_peers.py) 独立检查每种组合，输出 `coverage.csv`、按角色对齐的 `four_loss.csv` 和测速时的 `paired.csv`。`1-3` 为三方同样的 92 种，`all` 为各自的交集，`encode` 单列。

### 分开测分片计算和公开接口

**计时前由 benchmark 备好每个输出。** 插件 `init` 只收到 profile，此时没有本次输入和擦除位置。即使在插件里预留长片，公开接口 [`encode_prepare`](../../ErasureCode.cc#L150) 和 [`_decode`](../../ErasureCode.cc#L205) 仍会按普通片长先分配。直接调用分片接口才能避开这一步，也能让 RS 使用同一计时范围。

在容器的 TSX 根执行。以下命令都用片内尾部。CPU 换成本机可用的核。

```bash
export CPU=63 PLUGIN_DIR=/ceph/build/lib
bash coding_benchmark_lrc.sh 2048 64
bash coding_benchmark_cases.sh 8 3 2048 64
bash check_correctivity.sh
python3 coding_benchmark_lrc_compare.py
```

- [LRC 脚本](../coding_benchmark_lrc.sh) 先用随机输入选片校验，再用全部幸存片计时，含七项映射的纯校验组合与四份校验全丢。[普通版脚本](../coding_benchmark_cases.sh) 对照 6+3 或 8+3 的 TSX、ISA reed_sol_van、ISA cauchy、Jerasure cauchy_good。[正确性脚本](../check_correctivity.sh) 默认验证这两个布局的四种配置，共 1440 例。
- **ISA 对照。** [TSX benchmark](../ceph_erasure_code_benchmark.cc) 默认加载原生插件。`--native-isa` 仅兼容旧命令。低层 LRC 配置用 `mapping` 和 `layers` 指明每层的插件、矩阵和分组，勿混传 `k/m/l`。
- **计时选择。** `tsx`、`tsx_lrc`、`isa`、`jerasure`在 TSX benchmark 编码或固定 `--erased` 时自动预分配。用 `-v` 核对 `timing=preallocated` 或 `timing=public`。两个 Shell 测速脚本也会写 `timing_scope`。旧的 `--preallocate` 仍可用。
- **例外。** `--public` 指定公开接口，仍用片内尾部。LRC 脚本此时还包括选片。随机擦除、穷举、`--use-minimum` 或 Redis 自动走公开接口。真实尾部读写仍计时。脚本里的 `--redis` 才启用外部存储。
- [8+3 对 8+2+2](../coding_benchmark_lrc_compare.py) 默认执行 `mapped`。仅改变计时范围用 `python3 coding_benchmark_lrc_compare.py --public`。以下为该套对照的规则。
- **映射。** 原版全部 11 + 55 + 165 组一至三片擦除，另测编码。D 与 G+ 编号不变，G− 从 10 变成 9，P0 从 9 映到 10 号 L0，L1 始终健康。比如 D4、P0 对应 D4、L0，L1 能修 D4。P0 覆盖八片，L0 只覆盖前四片，因此单列含 P0 的 56 种。随机正确性检查还覆盖 LRC 多出的 67 种含 L1 的一至三缺，性能不测这 67 种或四缺。
- **范围。** 两版都不开 `--use-minimum`。[`run_preallocated`](../ceph_erasure_code_benchmark.cc#L248) 按一次参考编码的实际片长分配独立输出，预热后仅计时 `encode_chunks` 或 `decode_chunks`。计时后 `--verify` 比对内容和输出地址。保留真实的尾部读写以及插件内部计算。公开接口另含 Ceph 分配和扩容。
- **日志。** `commands.log` 记录命令，`times.csv` 保留每轮，`summary.csv` 记录传入片号和字节数，`paired.csv` 同行列出两侧片名和编号。正的 `time_saved_pct` 表示节省。传入字节数不能当成 CPU 实际读取量。`single` 测单缺，`extended` 测二、三缺。`controls` 经公开接口选片，`tails` 使用全部幸存片。

**单独复现第 3 节的 D2、D3 跨窗例子。** 输入 `8 × 65 × 32 = 16640 B`，每片 65 个符号，末窗只剩一个符号。这是正确性测试。

```bash
../../../build/bin/ceph_erasure_code_benchmark_tsx \
  --erasure-code-dir /usr/local/lib/ceph/erasure-code \
  -p tsx_lrc -P k=8 -P m=2 -P locality=4 \
  -w decode -s 16640 -i 1 --erased 2 --erased 3 \
  --use-minimum --decode-only-erased --verify -v --input-pattern random --input-seed 10
```

检查实验上限时，改为 `k=16`、`locality=8`、`-s 33280` 和 `--erased 14 --erased 15`，每片仍为 65 个符号。

<details>
<summary>可选的 Redis 复测与第一部分复现</summary>

仅做旧实验时安装 `redis-server` 和 `redis-tools`。先用 `redis-cli ping` 检查 PONG。仅在独立环境没有 Redis 时执行下面第一行。

```bash
redis-server --bind 127.0.0.1 --port 6379 --save '' --appendonly no --daemonize yes
bash coding_benchmark_lrc.sh --redis 2048 20
bash check_correctivity.sh --redis
bash coding_benchmark_cases.sh --redis 8 3 2048 2000
```

LRC 的 Redis 模式用 `REDIS_PORT` 选端口，计时包括建连和命令。仅在可丢弃的 Redis 上运行 `LRC_REDIS_TEST_PORT=16379 bash check_lrc.sh` 做故障测试。`check_correctivity.sh --redis` 才包括历史 6+2 和 10+4，共 4 组、48 命令、6522 种组合。8+3 另含 naive/map/win/merge。单组示例为 `bash check_correctivity.sh --redis 6 2 64 random`。

完整性能矩阵 163 项，每项预热两次，再对相同位置测常量输入。记录 `results.csv` 和 `summary.csv`。本机 Xeon 8358 与论文 i9-14900K 不同，已有数据仅部分复现原论文趋势。

```bash
for pair in '6 2' '6 3' '8 3' '10 4'; do
  read -r k m <<< "$pair"
  bash coding_benchmark_cases.sh --redis "$k" "$m" 2048 2000
done
```

</details>

### 工作区约定

- 新执行脚本放 TSX 根，不恢复 `repro/` 包装或旧集群脚本。保留 docs、archive 和编辑器配置。不要自动应用 AVX512 stash。旧 build、论文、备份和实验产物放在 `local_workspace/`，不混入构建或推送。
- 旧构建在 `local_workspace/build-archives/ceph-v20.2.0-avx512-20261101`，环境备份在 `local_workspace/environment-backups/` 下。不要复用旧缓存、清理其他工作区容器或改动已有 Redis。
- 远端 `git@github.com:d-sun-cs/tsx.git`。本机仓库局部 `core.sshCommand` 使用专用 Deploy key 和独立 known_hosts。新机器单独配置凭据。不要迁移私钥。旧令牌文件留空。文档和代码不会自动提交或推送。

## 6 验证记录

以下证据均在 Ceph 根的 `local_workspace/ec-tests/`。缺少本地日志时按第 5 节复测，区分版本、绑核、输入、尾部、计时范围与统计方式。

### 当前验证与实验边界

**r105 原生插件。** `native-peers-20261231-nh0ta2Cq/`，基于 `590eb71` 新增对照程序。9 种配置共 6673 项。FastTT-LRC 三缺 220/220、四缺 425/495。原生 LRC 含 G 为 200、145 种，只保护数据为 188、181 种。按 G0/G1 对齐 G±，含 G 的 145 种中有 20 种 FastTT-LRC 不能修，例如 D0、D1、L0、G1 同缺。区分现有插件能力与编码理论上限。

- Xeon Platinum 8358 核 57，固定随机输入，2 MiB/片，全部幸存片和预分配输出。预热 2 次，5 轮各 24 次，随机轮换，仅计分片接口。按组合取中位数再等权平均。92 种纯数据一至三缺，FastTT-LRC 722.8 μs，RS 8+3、8+4 的 Cauchy 为 866.9、877.1 μs。加入双方可修的 68 种数据四缺后，相对 RS 8+4 的 160 种均值降 15.58%。
- 同组双缺比 RS 8+3 Cauchy 慢 1.99%。对照同分组的原生 LRC Vandermonde，单缺和两组各一缺慢 9.34% 和 10.42%，跨组三缺快 25.59%。不能以交集均值代替实际负载收益。

**r104 两版直接对照。** `fasttt-parity-check-20261228-VCxnGyXQ/summary.csv`。沿用 r103 已安装插件。CPU 6、AVX2、每片 2 MiB、随机输入、预分配、全部幸存片。每项同址交错 48 组，每组按 ABBA 或 BAAB 各段 32 次，先在组内求各版均值，再取组间 `1−LRC耗时/普通版耗时` 的中位数。普通版 7 种、LRC 15 种纯校验组合均通过预分配和选片两种路径的逐字节检查。

- 仅补 G+、G− 或两者，差距均在 0.13% 内。P0 映射 L0 时，单补省 44.85%，再补 G+ 或 G− 各省 0.95%、2.07%，三校验省 3.09%（47/48 组更快）。改补 L1 时三校验省 0.97%（40/48）。有 G 时两版都读 8 片，差异在同列校验的更新范围。节省的访存量相同不保证耗时降幅相同。

**r103 纯校验复用编码。** `fasttt-reencode-20261228-Qtw2FVMj/`。两版已增量构建并安装，四种分窗内核的反汇编去地址后相同。r102 在 `fasttt-parity-20261228-tPjiFaCh/` 的原型只验证双 G 和三校验。正式实现覆盖全部纯校验组合。

- **正确性。** `check_lrc.sh` 在 k=4～16 偶数下新增 [154 个校验子集](../TestErasureCodeTsxLrc.cc#L500)，同时验证选片、输出地址、完整字节和健康片不变。接口测试通过 Memcheck。普通版一至三缺穷举 3367 例，常规回归 1440 例。LRC 脚本 313 次修复、1 次预期拒绝、16 个计时场景。另在临时 Redis 上验证兼容模式。
- **计时。** `final.csv` 和 `summary.csv`。CPU 10，AVX2，k=8，随机输入，2 MiB/片，片内尾部、预分配、全部幸存片。每项同址 48 组，每组四版本随机顺序及逆序，各跑 32 次再取两次均值，报告配对省时中位数。双 G 和三校验普通版省 8.92%、7.65%，LRC 省 9.74%、11.62%，均 48/48 组更快。单补两方向 G 新版间差距均小于 0.1%。完整编码各省 9.04%、2.86%，新版 LRC 仍比普通版多耗时 10.89%。
- **访存。** `trace/traffic.csv` 为 Lackey 跟踪的分片读写量，B=8 KiB，含尾部和清零写入。双 G 两版均从 42.53B 降至 22.95B。三校验普通版保持 29.95B，LRC 从 43.53B 降至 25.95B。不能按该比例推算 DRAM 流量或耗时。

**r101 通用实现对齐。** `fasttt-aligned-r101-20261228-PXk81MFr/`。两版插件已安装，单线程、每片 2 MiB、预分配、无 Redis。普通版每阶段均通过 k=4～16 偶数的一至三缺 3367 例（每片 8 KiB）。最终两版 8+3、8+2+2 通过 Memcheck，另有 1440 例常规回归、LRC 接口测试和 309 例修复。Redis 兼容性只用临时独立实例复测。

- **主测。** CPU 57，`mapped --rounds 4 --iterations 64`，见 `overview.csv` 与 `lrc-mapped-tn9wvft_/paired.csv`。含数据片的 224 项按各项中位数等权平均为 1.000 → 0.821 ms，222 项四轮都快，最小中位降幅 D5、D7 为 1.27%。同组双数据片 12 项平均省 4.89%，跨组 16 项省 22.48%。7 项纯校验中 4 项更快，另 3 项慢 0.71%～0.93%。编码额外耗时 7.58%。`close-summary.csv` 为 5 项随机输入复测（9 轮 × 256 次）。不能推断每次请求都更快。
- **归因。** 同核随机输入 `cpu57-summary.csv`（7 轮 × 160 次），缺 D0、D1，原版 → Init → 再加 Subs → 再加 Elim 为 1107 → 1076 → 861 → 802 µs，最大变化在 Subs。最终两版共用整个水平循环，反汇编排除地址后指令相同。`final-summary.csv`（7 轮 × 240 次）旧普通版 1086.04、新普通版 799.10、LRC 766.88 µs。普通版省 26.42%，LRC 在新基线之上再省 4.03%。早期 `isa-xor-20261227-VJAykcJ1/ab.csv` 的 23.01% 包含通用实现差距，仅作历史对照。
- **旧 ISA 数据。** r99 至 r101 使用 TSX 另构建的 256 位对照，已停用。历史目录 `isa-256-20261228-28W579lq/` 和 r101 的 `isa-summary.csv` 不混入原生对照。

**r98 单片快速路径。** 目录 `tsx-single-r98-20261225-YnlxCU5G/`，见 `fasttt-231.html`、`single-summary.csv` 和 `same-results.csv`。CPU 63，2 MiB/片，无 Redis，预分配。执行 `python3 coding_benchmark_lrc_compare.py mapped --rounds 4 --iterations 64`，按每个组合的耗时中位数等权平均，普通版 1.213 → LRC 0.796 ms（省 34.44%），231/231 种中位耗时更短。G− 在四轮中两次领先，不能推断每轮都能领先。编码单列，额外耗时 3.52%。

- **单片复测。** `bench.py` 轮换原版、优化前和优化后插件。D 与 L 各 12 轮 × 128 次，较旧 LRC 各省 0.29%～0.38%，L1 仅作前后对照。单补 G+、G− 各 24 轮 × 192 次，较旧 LRC 的配对省时中位数为 +0.248%、+0.371%。同址另测各 40 组，相对普通版的配对省时为 +0.181%、+0.190%。不把小幅波动解读为每次都能领先。
- **验证。** [单片测试](../TestErasureCodeTsxLrc.cc#L52)先验公开接口，再改填目标槽并检查复用及完整字节。见 `check.log`、`installed.log`、`probe/` 与 `redis/`。两种输入路径和 Redis 兼容性分别验证。

**r97 优化前。** `tsx-mapped-r96-20261225-18WBvCdj/fasttt-231.html` 按 6 轮 × 96 次测得 229/231 种更快，单补 G± 微慢。该目录 `diagnostic.csv` 的入口对照是 r98 的依据，仅作历史参考。

**r96 核对 FastTT 优化与默认计时。** 目录 `tsx-inheritance-20261224-88ou8NjF/`。对照为本机改前的 r95 LRC，固定 CPU 63、2 MiB/片、片内尾部、预分配、轮换顺序。先用随机数据核对，再取各轮常量输入单次均值的中位数。

- **性能。** `r96-main-final-summary.csv` 为 10 轮 × 128 次，`r96-repeat-final-summary.csv` 为 12 轮 × 192 次复测。复测中，四份校验全丢 0.891 → 0.849 ms（省 4.72%），仅缺 G± 慢 0.48%。D0、D0+D1 变化不足 0.1%。D0+D1+D4 慢 0.32%，D0+D1+D4+D5 慢 1.19%。不能推断所有组合都更快。
- **访存。** `trace-before/` 与 `trace-r96/` 用 Lackey 跟踪 k=8、每片 65 符号、选片后 723 种恢复。输入未重复读取。四份校验全丢时，输出读/写分别从 33,280/42,944 降到 17,472/26,240 B。其余 722 种逐片统计相同。这里统计程序访问分片的字节数，不等于 DRAM 流量。
- **取舍。** `vertical.log`、`recode.log` 单测四列循环和全部重编。`unroll.log`、`subs.log`、`init.log` 对照编码展开、预列幸存片与移位、初始化拷贝。通用 `memcpy` 在跟踪中有重复读（`trace-copy/`），保留按符号精确拷贝并展开四次。未加入新的幸存片表。
- **验证。** `verified/` 分别用全部幸存片与选片通过普通版 231、LRC 298 种一至三擦除。五种片长各通过 723 种修复及 70 种预期拒绝。输出地址、公式、内存检查见 `probe/*r96.log`，Redis 兼容性见 `redis/`，安装复测见 `installed.log`。231 项映射短跑只验证流程。

**r95 单独重建 G±。** `tsx-vertical-g-20261224-UkjQTWGx/`。同机预分配 12 轮 × 192 次，普通版与 LRC 单补 G+ 为 570.68、571.28 µs，G− 为 572.19、572.29 µs。公开接口 8 轮 × 128 次，LRC 慢 4.77%、8.32%。`probe/mem/` 对照 1 与 8 次，预分配时 LRC 编码及单补 G 累计申请字节数不随次数增加，公开接口每补一份 G 约多申请 4 MiB。累计分配量不等于峰值或访存量。

**r94 历史对照。** `tsx-inline-231-20261224-96nXrPG5/final/spot.csv` 中三校验同缺，计算快 4.73%，公开接口慢 5.67%。它早于共享单 G 实现，当前数字见 r97。

- **r93 选片陷阱。** 单缺 D0 时原版按编号选到 G+，没收到 P0、G−，会额外重建它们，错过[单缺快速路径](../ErasureCodeTsx.cc#L256)。单缺 D0 的 LRC 选片读取四片，基类仍给八个未传入的片留空间。旧 Redis 计时和读写跟踪见 `tsx-8-3-vs-lrc-20261224-Wh6ZSViq/`。r94 将 LRC 编译从 -O2 统一到原版的 -O3，勿将跨轮差异全部归于 Redis。

**r92 组级 TPS。** 本机目录 `tsx-lrc-group-tps-20261224-q16GADwy/` 保留 r90 与 r92 代码、插件、计时和跟踪记录。`installation.log` 核对构建、安装和实测插件一致。r90 基线另见 `tsx-lrc-one-window-20261220-jhVyYh7Z/`，k=32 仅提前一窗的反例见 `tsx-lrc-window-20261220-MjBJrfW1/trace.log`。

- **正确性。** `r92/checks.log` 中 k=8、2 MiB/片，片内和 Redis 各 793 种一至四擦除，723 种逐字节正确、70 种预期拒绝，选片与 r90 一致。两模式均通过 `coding_benchmark_lrc.sh 2048 20`。片内偶数 k=4～16、1 和 33 符号共 31,136 例与 r90 一致。[接口测试](../TestErasureCodeTsxLrc.cc#L446) 另覆盖两个方向、每个独立缺片位置、重建 L 和只剩一列的末窗。
- **访存。** Lackey 只计 `decode_chunks` 内预分配的分片数据区，片内模式、k=8。每片 65 符号，723 种可恢复组合均通过 Memcheck。5,744 份输入未见重复读。512 份独立数据输出和 128 份独立 L 输出均为每符号 0 读 1 写，其中 580 份较 r90 减少，60 份纯局部输出原本就只写一次。其余 1,864 份输出逐符号读写量不变。见 `extra-counts.log` 和 `trace-r92/shards.csv`。
- **交叉验证。** 另测 144 条路径，含强制改选 G± 的对照，65 符号和 2 MiB 均通过直接与公开解码。`r92/short/shards.csv` 中 48 种默认跨组 2+1 的独立输出均为每符号 0 读 1 写。
- **2 MiB 实例。** 缺 D0、D1、D4，D4 从读 8 MiB、写 10 MiB 降至只写 2 MiB。其余输入和 D0、D1 槽访问量不变。少 16 MiB 指分片缓冲区加载与写回，不能推算 DRAM 流量。对照 `r92/large/shards.csv` 与 `tsx-lrc-memory-20261223-Y3Kmrinh/large/shards.csv`。
- **计时。** `measure.py`，片内、2 MiB/片、CPU 63 单线程。随机种子 1 验证选片和内容。常量输入预热后交替 6 轮 × 64 次，含选片与分配。按组合比较两版耗时中位数，48 种 2+1 全部下降，降幅中位数 7.71%（3.76%～12.10%，286/288 对更快）。D0、D1、D4 从 1.029 降至 0.915 ms。再缺 G− 时从 1.264 降至 1.153 ms。同组 D0、D1、D2 只变化 −0.16%。见 `r92/{all,ctrl}/summary.csv` 和 `times.csv`。
- **归因限制。** 初版通用按列循环在八个抽测组合中耗时增幅中位数 13.83%（`v1/quick/`）。r92 的结果包含默认组宽的四输入展开和移位地址计算简化。r90 已有创新点一，以上计时不能证明第一项的独立收益。

- **r85 双组各缺两片。** `tsx-lrc-2plus2-20261218-TOVBDkaW/` 的 `scheduling.diff` 仅推迟消元至整条带代入后，保留 r84 映射、16 符号窗和方程。两版 36 组随机数据验证通过，选片一致。片内、2 MiB/片、CPU 11 单线程、含选片，常量输入交替 6 轮 × 80 次。分窗消元各组中位耗时均降低，降幅中位数 12.46%（204/216 对更快）。仅反映调度收益。见 `compare.py`、`summary.csv`、`masks.csv`。
- **恢复边界与历史访存。** `tsx-lrc-direct-20261218-TRsh80Tj/final/` 中 r84 支持 425/495 种四缺，纯数据 68/70，同组四片不可恢复。r93 复测一致。当时移除解码 NMA 后，D0、D1、D2 同缺的 D0[7] 从 4 读 4 写增至 8 读 8 写，耗时却从 1.209 降到 1.162 ms。详见 `buffer-io.csv`、`timing-summary.csv`。勿用指令级访存推断 DRAM 流量。

<details>
<summary>历史对照、复现线索和暂缓工作</summary>

| 要核查的问题 | 证据与边界 |
| --- | --- |
| 可恢复性 | `tsx-lrc-funnel-review-20261213-MDrhghAn/` 的显式分派与移位多项式秩在默认布局一致。`fasttt-lrc-full-20261209-xZNnCXH6/coverage-algebra.csv` 的独立可解性列可复核。该目录的历史 ISA 组合实现不代表所有 RS 类 LRC |
| 三数据片改选 G± | `tsx-lrc-3data-20261219-Z5eDkDWF/verify.csv` 验证 56 种均可用 5 份数据、G± 和中间片的 L 恢复。默认 2+1 的选片不同 |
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
