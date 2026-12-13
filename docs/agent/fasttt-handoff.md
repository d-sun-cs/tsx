# FastTT / TSX 开发交接

修订 **r75**，2026-12-13，Asia/Shanghai。本文件用于新agent准确继续开发，保存当前状态及必要依据；人读实现说明在 `docs/fasttt-lrc-design.md`。不需要旧聊天才能理解下面的目标、约束和下一步。

## 0. 当前快照

| 项目 | 当前事实 |
| --- | --- |
| 毕业论文主线 | 第一部分是 FastTT 本体，第二部分优先评估 M1 的双组四缺片流式修复，M2 多线程保留为备选。见第1、5节 |
| Ceph基线 | 官方 `v18.2.7@6b0e988052ec84cf2d4a54ff9bbbc5e720b621ad`，detached。父树只改 `src/erasure-code/CMakeLists.txt`，由 `update_cmake.sh` 接入 |
| TSX仓库 | `d-sun-cs/tsx`，`research/ceph-v18.2.7`，嵌在 `src/erasure-code/tsx` 的独立Git仓库。origin为 `git@github.com:d-sun-cs/tsx.git`。已发布 `0d88022`（r72），包含源码导览、Ceph 接入精简及参数示例。r75 解码重构、测试和导览在本地工作区 |
| 历史复现基线 | 已核对远端 `3c6be659a14a48cb87247b028c1ef87800b33c95`，包含r50分窗原地解码、r51复用加载和首写优化。r52为本机发布后复测记录。上一发布基线 `bb11837af1547de13cd8124e530b7d918e0071cf` 包含融合编码、可变偶数k和原始符号Redis键，r49测该产物。`19bd227` 保留旧摘要格式 |
| M1 | `tsx_lrc` 独立实现G+/G−和组内XOR。两种模式仅区分尾部存放位置，`fasttt` 片内保留，`fasttt-redis` 输出k+4片等长分片并将尾部存Redis。按 L0、L1、全局顺序分派。支持同组 L 和 G 修双片、G± 加 L 修三片、G± 加两 L 修四片。继续沿用分窗映射和 zigzag，双片修复仍可同时累加新 G |
| M2 | `bda0421` 包含已构建和内存验证的 `tsx_mt` 原型，固定8+3。同一插件实例共享线程预算。当前支持编码、P0可用的单数据片恢复及校验重建 |
| 论文实验口径 | 每块2MiB（2048KiB），FastTT编码symbol固定256位（32B）。普通 FastTT 沿用 Redis。FastTT-LRC 默认片内尾部，历史 Redis 对照显式传 `fasttt-redis` |
| 验证 | r75 已构建并安装，两模式各测 793 种 2 MiB 擦除，723 种逐字节通过，70 种预期 EIO。相对 r72 新增 36 种双组四数据片恢复，既有结果及选片一致 |
| 实验边界 | FastTT-LRC 的两种模式和 `tsx_mt` 均在单机内存工具中实验。Redis 模式使用等长片与外置移位尾部 |

## 1. 毕业论文目标与开发计划

毕业论文分两部分。第一部分讲 FastTT 本体的 CFWP、NMA、EPM 和 TPS。第二部分规模可以更小，需要有独立技术问题、明确的方法改动，以及可复现的正确性和性能对照。LRC 增量集中在局部校验、选片和联合方程，通用的映射、分窗和消元优先沿用普通 FastTT。按可解释、可测量的收益决定是否改动通用计算。

1. **内存参考阶段已完成。** 先构建真实移位编码，再接入选片、局部恢复、联合求解和校验重建。内存布局与全部298种一至三擦除作为后续回归基线。
2. **Redis等长元数据阶段已完成内存验证。** 参照普通TSX在Redis存移位尾部，用各全局校验首个原始符号及片号定位。当前优先用片内尾部开展 FastTT-LRC 实验，Redis 供等长片和外置尾部复测。
3. **单线程基线已验证。** 编码将四份校验融合到同次遍历，支持偶数 k。r75 将读前和解码沿同一个 `filter_erasures` 分派，并接入双组四片的分窗原地消元。局部和全局阶段先按片分步完成，跨阶段访存融合留待后续。第5、6节记录当前实现与验证。后续 ISA 对照使用独立插件，仅比较两边均能恢复的用例，并记录选片、尾部模式及对应开销。
4. **M2 多线程原型，论文第二部分的备选。** `tsx_mt` 用普通8+3的P0和G±公式，固定32B符号。旧输入窗口 `[0,16)`、`[16,32)` 同时写G+的 `[16,23)`。例如D1[15]和D0[16]都更新G+[16]。新实现每个任务只写自己的一段输出，按输出索引减移位找输入。所有输入共享只读，最后一个任务计算尾部。OpenMP区域结束后才返回或写Redis。旧详细设计见 `8ad62fe:docs/agent/fasttt-handoff.md` 第6节。

   - `threads`（默认4，范围1..64）是**同一插件实例**的计算线程上限，包含调用线程。调用线程先取一个许可，再尝试取空闲许可组成OpenMP团队，完成后归还。计算区外的Ceph准备、Redis与等待线程不计入上限。备选研究问题是用活跃请求数分配同一线程预算，比较现有策略与新策略在相同核数下的吞吐和 P95 延迟。
   - 先按输出归约验证正确性，各校验分别读取输入。下一步用原非LRC单线程、`tsx_mt` 一线程及多线程分测内核改写与扩展性，并考虑恢复NMA跨校验复用。多数据擦除或数据缺失且P0不可用时返回EOPNOTSUPP，双擦除分段后置。
5. **论文实验范围。** 使用单机内存工具验证字节正确性、可恢复的擦除组合、选片和性能。运行时采用同次编码生成的幸存片，正确性由测试逐字节比对。实验代码保留求解、访存和 Redis I/O 所需的条件。

普通FastTT与论文第III节的代码对应如下。AVX2的32B向量运算是这四项的实现基础。LRC目标显式启用 `-mavx2`，使用非对齐 load/store 兼容Redis重组和临时缓冲。

| 优化 | 普通FastTT | LRC实现 |
| --- | --- | --- |
| EPM | `ErasureCodeTsx.cc` 中 `decode_chunks` 以 `maperasure_ptr` 将缺数据关联到幸存校验，缺校验映射到自身输出，校验按窗初始化该缓冲后原地代入 | 双缺片对齐 L、G，三缺片按片号对齐 G+、L、G−。输出槽先存校验和残差，再原地得到数据 |
| CFWP | 编解码按16个符号划窗，按需初始化，代入领先消元一窗以覆盖移位 | `write_parities` 以16符号为窗，首次覆盖直接写，重叠区读改写。上述联合恢复也用16符号窗，等后续已知符号的移位贡献到齐再原地消元 |
| NMA | 编码相邻数据块成对读取，保留上一个符号并在寄存器合并，再更新校验 | `write_parities<true>` 一次加载相邻一对，更新G±及L0/L1，跨组时分别更新两L。联合恢复一次加载幸存符号，即可更新其参与的各条方程和可选的新 G |
| TPS | 单擦除使用垂直遍历快速路径。多擦除使用窗口代入和消元。`decode_one_data_chunk` 展开4个符号 | `write_local`、`write_global` 和 `recover_single` 归约4个相邻符号。上述多片恢复按窗代入，消元按符号依赖顺序推进 |

每阶段在同一插件入口增量构建并运行对应测试后再继续。码转换见第5节。增量更新和THEIA预取保留为候选。

## 2. 仓库、环境与持久约束

以下路径默认相对TSX根；`src/osd/...`、`src/erasure-code/ErasureCode.cc`等显式Ceph路径相对父Ceph根。进入TSX后可识别本机目录：

```bash
TSX_ROOT=$(git rev-parse --show-toplevel)
CEPH_ROOT=$(cd "$TSX_ROOT/../../.." && pwd)
git status --short --branch
git -C "$CEPH_ROOT" status --short --branch
git rev-parse HEAD
git -C "$CEPH_ROOT" rev-parse HEAD
```

`update_cmake.sh` 应用 TSX 根的 `ceph-v18.2.7.patch`，父 Ceph 只改 `src/erasure-code/CMakeLists.txt` 以接入 TSX。官方 `ErasureCode.cc` 的 `encode()` 未使用 `encode_chunks()` 返回值，因此可选 Redis 模式写失败时，外层可能仍返回成功。调试该路径时检查插件返回值和 Redis 状态。

`minimum_to_decode` 是官方 Ceph 接口，OSD 会在读取前调用。官方 v18.2.7 benchmark 可以给普通 `k+m` 布局计时或穷举校验。它按 profile 的 `k+m` 请求编码输出，FastTT-LRC 8+2+2 的 10、11 号局部校验因此不会保留。TSX 实验版按插件的 `get_chunk_count()` 请求全部分片，并用 `--use-minimum --decode-only-erased` 模拟先选片、再只供选中片恢复指定擦除。它还支持固定随机种子和指定擦除的逐字节比较。

已使用的构建环境是 `fasttt_reef`：Ubuntu22.04、GCC11.4、CMake3.22.1，挂载当前Ceph为 `/ceph`，网络隔离；宿主缺工具时在该容器构建。运行前重新核验容器／挂载／缓存。普通TSX和FastTT Redis模式使用回环Redis，默认6379。inline FastTT和独立ISA对照无需连接Redis。本机历史依赖为Redis8.4.0／hiredis1.3.0，Ubuntu包可能不同，论文未固定它们。

持续保留的约束：

- 新增执行脚本直接放TSX根目录；不新建runner／配置层。docs、archive、.vscode等非当前执行入口目录保留。只用普通AVX2主线。旧TSX AVX512 stash `032f48c806f57ab39b89a12080f2ac4f203dd27d`、父旧stash `a52b8f6b4c01efe565d429957ac74c68140c3124` 不自动应用；stash不随clone／普通push迁移。
- 旧约51GiB build在Ceph根 `local_workspace/build-archives/ceph-v20.2.0-avx512-20261101`；不用其缓存／二进制，不删除。论文、结果、备份都留在 `local_workspace/`，不进入源码构建或推送。
- 旧环境备份位于 `local_workspace/environment-backups/2026-11-01-pre-reef/`；精简前备份在 `2026-11-07-ec-simplification/`。备份用于保护原工作，不是新环境必须取得的依赖。
- 不重启其他工作区容器、改旧Redis或清理历史进程；过去容器里有已退出的Z条目，不能当活跃集群。
- GitHub使用仅限TSX仓库的Deploy key。2026-11-15 SSH身份、ls-remote和push dry-run已通过。仓库local `core.sshCommand` 指定 `/home/dsun/.ssh/id_ed25519_github_tsx` 并严格校验独立known_hosts。新环境须单独配置凭据。旧令牌文件Ceph根 `local_workspace/tsx-fine-grained-token.txt` 为空且保留，常规同步使用SSH。
- 文档维护不自动提交／推送。固定完整提交并携带需要的本地差异。配置、私钥、stash、ignored资料、容器和二进制不会随clone迁移。

## 3. 安装与测试：唯一操作说明

新工作区取得固定 Ceph 和对应 TSX 分支。`bash update_cmake.sh` 是接入父仓库的入口，可重复执行，`recmake.sh` 会自动调用。迁移旧工作区时，脚本将匹配旧接入版本的 `ErasureCode.cc`、benchmark 源文件、头文件和 `BuildBoost.cmake` 恢复为官方内容。遇到这些文件上的其他本地修改时，脚本在写入前报告冲突。

```bash
git clone --branch v18.2.7 --depth 1 --recurse-submodules https://github.com/ceph/ceph.git
cd ceph
git clone --branch research/ceph-v18.2.7 https://github.com/d-sun-cs/tsx.git src/erasure-code/tsx
cd src/erasure-code/tsx
```

使用支持AVX2的Ubuntu22.04／GCC11环境。已有环境可从宿主 `docker exec -it fasttt_reef bash`，容器内进入 `/ceph/src/erasure-code/tsx`。需新容器时，宿主 `bash setup_container.sh` 只挂载当前Ceph并打开Ubuntu22.04 shell；退出后用 `docker start -ai fasttt_ec` 进入，不要求私人镜像或集群初始化。

新容器root安装依赖；已有依赖跳过：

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

挂载ownership导致Git拒绝时，仅在专用实验容器可执行 `git config --global --add safe.directory '*'`；不用旧初始化／依赖脚本，不添加Redis第三方源或改已有Redis持久化。

在TSX根增量构建并运行插件接口测试。

```bash
bash recmake.sh 8
bash check_lrc.sh
bash coding_benchmark_lrc.sh 2048 20
bash coding_benchmark_mt.sh 4 4 30
```

FastTT Redis模式和普通TSX对照先用 `redis-cli ping` 检查PONG。仅在独立环境没有Redis时执行下面第一行。

```bash
redis-server --bind 127.0.0.1 --port 6379 --save '' --appendonly no --daemonize yes
bash coding_benchmark_lrc.sh 2048 20 fasttt-redis
bash check_correctivity.sh
bash coding_benchmark_cases.sh 8 3 2048 2000
```

`recmake.sh` 检查子模块和构建缓存，经 `update_cmake.sh` 接入后，构建实验版 benchmark、TSX 插件及测试、ISA 和 Jerasure。只安装这三类插件。Boost 由 Ceph 原始构建模块处理，已核对其 Ceph 下载镜像的 1.79.0 归档 SHA256 与官方配置一致（`475d589d51a7f8b3ba2ba4eda022b170e562ca3b760ee922c146b6c65856ef39`）。

实验版产物为 Ceph 根的 `build/bin/ceph_erasure_code_benchmark_tsx` 和 `build/bin/ceph_test_erasure_code_tsx_lrc`。根内存实验脚本使用带 `_tsx` 后缀的 benchmark。官方 target `ceph_erasure_code_benchmark` 可按需构建。安装插件位于 `/usr/local/lib/ceph/erasure-code`。安装系统目录需权限，容器用root；也可统一设置绝对 `INSTALL_PREFIX="$CEPH_ROOT/local_workspace/ec-install"`。`BUILD_DIR`可改绝对构建目录，测试可用 `PLUGIN_DIR`；benchmark脚本支持 `CPU`／`RESULT_DIR`，默认允许的最小CPU、OMP_NUM_THREADS=1及Ceph根 `local_workspace/ec-tests/` 独立结果目录。

**固定论文口径。** 每片2MiB（2048KiB，2,097,152B），FastTT每个编码symbol固定256位（32B，AVX2向量宽度），因此每片主区65,536个symbol。symbol宽度由代码常量决定。普通码字有k+m个片。默认实验配置有8数据＋2全局＋2局部，共12片，profile的m=2只数全局片。每次benchmark输入只包含k个数据片，即 `-s $((k*2048*1024))`。Redis模式12片等长，尾部另存。默认片内模式的 G± 各另含 224B 尾部。脚本默认片长均为2048KiB，其他片长属于开发正确性或冒烟检查。

**影响性能比较的设置。** 记录CPU型号与绑核／线程预算、编译器与SIMD路径、输入模式和seed、擦除集合与修复目标、预热与迭代次数，以及Redis是否计入耗时、连接方式与状态。两组比较要对齐计时范围和吞吐分母，尤其要区分按选片修单片和请求整条带。需要改变既定口径或引入会改变结论的配置时，先告知用户并确认。

**正确性。** `check_correctivity.sh`无参数跑(6,2,tsx2)/(6,3,tsx)/(8,3,tsx)/(10,4,tsx4)，各对照ISA cauchy、Jerasure cauchy_good，8/3加naive/map/win/merge；2MiB片、mt19937低8位、seed1，1..m穷举并逐字节比较，48命令／6522组合。单组入口 `bash check_correctivity.sh 6 2 64 random`。它不含tsxse；tsx_lrc的独立接口测试仍用 `check_lrc.sh`，基于benchmark的流程用下述根脚本。

**LRC内存benchmark。** `bash coding_benchmark_lrc.sh [每片KiB=2048] [每项迭代数=2000] [fasttt|fasttt-redis]`。默认 `fasttt`，尾部留在片内。显式传 `fasttt-redis` 可复测外置尾部。两种FastTT模式都覆盖全220种三擦除。校验输入数和字节量，保留checks.csv、results.csv和命令日志。Redis模式可用 `REDIS_PORT=16379` 指定实验端口，计时包含Redis建连和命令。只在可丢弃Redis上运行 `LRC_REDIS_TEST_PORT=16379 bash check_lrc.sh` 的元数据故障测试。`stripe_GiB_s` 以完整8数据片计，helper_bytes只统计片，不含Redis流量。

**M2内存测试。** `bash coding_benchmark_mt.sh [threads=4] [requests=4] [iterations=30]`。使用独立回环Redis（默认16379，可用 `REDIS_PORT` 换空闲端口），`CPU_LIST` 可指定允许的核。先用 `ceph_erasure_code_benchmark_tsx` 对全部11个单擦除位置逐字节校验，后由 `ceph_test_erasure_code_tsx_mt` 在同一插件实例上运行1路和多路并发、1线程及指定线程预算。每个请求有独立输入。逐字节检查每个并发客户端最后一次输出，保存吞吐和p50/p95/p99到 `summary.csv`。每片固定2MiB，吞吐按16MiB条带折算，编码耗时包括每次调用本地Redis SET。普通FastTT主线仍用自己的单线程脚本。

**FastTT的Redis口径。** 普通 `tsx/tsx2/tsx4` 的编码用P0首32B作键写尾部，多擦除路径按需取回。LRC按第5节利用各G的首个原始符号写、读尾部，局部修复无需访问Redis。r36报告的LRC Redis列对应旧摘要实现，当前同布局对照用r52。与历史结果对照时匹配尾部模式。独立Cerasure A2有自己的内存框架，结果单列。

**原插件性能。** `coding_benchmark_cases.sh k m 每片KiB 迭代数`；四配置全矩阵163项，编码及各种数据／校验擦除数量组合；默认constant X、固定各类前几个片、跨实现同位置，每项预热2次再计时。`results.csv`存原始时间、KiB、GB/s和GiB/s，`summary.csv`按擦除总数对故障类型吞吐取算术平均；保留命令与日志，失败即停。计时不替代字节正确性检查。全跑：

```bash
for pair in '6 2' '6 3' '8 3' '10 4'; do
  read -r k m <<< "$pair"
  bash coding_benchmark_cases.sh "$k" "$m" 2048 2000
done
```

原 `repro/`、Python runner和 `run_end_to_end_tests.sh` 已删除，不恢复多层封装。all_test／vstart／general_test／stop等为旧集群脚本，当前不用。`archive/CMakeLists.txt` 是旧版本参考。当前用 `update_cmake.sh` 接入。当前Xeon8358与论文i9-14900K不同，ISA-L还会运行时选SIMD，单轮数值不能宣称论文性能比例复现；公开空镜像全新依赖构建未验证。

## 4. 当前代码与接口

三条中文 CodeTour 分别覆盖核心流程、细节和源码注释。读前从 `want={2}` 跟到 `minimum={0,1,3,10}` 和解码实收缓冲。混合请求展示先补 D4 再联合解三片，以及两组各缺两片时的四路映射。132 处源码定位和 44 个跳转已核对。 [FastTT-LRC CodeTour](../fasttt-lrc-codetour.md)

| 文件或函数 | 职责 |
| --- | --- |
| `ErasureCodePluginTsxLrc.cc` | Registry注册、创建和初始化 |
| `ErasureCodeTsxLrc.cc` | `Layout` 计算两组和四份校验的片号。`filter_erasures` 为选片和解码共用。`write_local` 执行组内 XOR，`recover_fasttt` 分派全局恢复 |
| `TestErasureCodeTsxLrc.cc` | 通过Registry加载.so，覆盖真实校验、只传选中输入、输出字节、错误路径、守护进程模式 |
| `ceph_erasure_code_benchmark.cc/.h` | TSX 实验版工具的源文件，构建为 `ceph_erasure_code_benchmark_tsx` |
| `check_lrc.sh`、`coding_benchmark_lrc.sh` | 根目录单机接口测试和内存 benchmark 入口 |
| `ErasureCodePluginTsxMt.cc`、`ErasureCodeTsxMt.cc/.h` | 注册独立的 `tsx_mt`。复用Ceph encode/decode入口，按输出分段写G+、P0、G−，通过P0恢复单数据片 |
| `TestErasureCodeTsxMt.cc`、`coding_benchmark_mt.sh` | 装载已安装插件，独立公式与Redis验证，测同实例并发的吞吐及请求延迟 |

两种模式都使用 `plugin=tsx_lrc m=2` 并显式设置mode。支持偶数k=4..32，默认8，`locality=k/2`（可省略）。`Layout` 推导D、G±、L0/L1的编号。`local_erasure` 判定组内是否恰缺一片，`for_local_inputs` 让选片和 XOR 共用同一组输入。`Recovery` 保存 L0/L1 的目标、剩余数据片、与之对应的幸存校验和待重建的 G。

两种模式继承官方 Ceph v18.2.7 的 `encode/decode/decode_concat`。低层 `encode_chunks` 和 `decode_chunks` 使用基类准备的工作槽。公开 `encode` 按 `want_to_encode` 筛结果，错误返回行为见第2节。解码 `chunks` 的键代表有效输入，`decoded` 为缺片分配的是待写工作槽。插件成功后保留已读片和已恢复片，解码失败时清空输出。已读字节可能共享，计算只写恢复目标。公开 `decode` 在目标全部存在时直接返回。

读前 `minimum_to_decode` 只交所需输入集合给ECBackend。读后按实际chunks重新规划。局部D2选{0,1,3,10}，每片4KiB时输入16KiB。基类仍分配其余槽位，不能从少读推出内存峰值减半。全条带数据读取还需D4～D7。普通前台开启fast_read时可能扩大实际读取集合。

## 5. FastTT内存分片和联合解码

FastTT数据长度 `B = 32 * max(1, ceil(原始字节数/(32*k)))`，输入由Ceph基类补零到kB。对32B单元t，越界为0，所有移位为非循环。

```text
L0[t] = XOR(j=0..k/2-1) D_j[t]
L1[t] = XOR(j=k/2..k-1) D_j[t]
G+[t] = XOR(j=0..k-1) D_j[t-j]
G-[t] = XOR(j=0..k-1) D_j[t-(k-1-j)]
```

完整G±各B+32(k−1)字节，D和L均B。`get_chunk_size` 报告B，`decode_concat` 返回补齐后的kB数据。inline模式直接输出完整G±。Redis模式原样输出每个G的前B字节，k+4片均为B。键为 `fasttt:lrc:raw-tail:v1:<片号>:` 加该G首个32B二进制符号，值仅为32(k−1)B的溢出尾部。k=8时每份值224B。同键可覆盖，当前只模拟尾部I/O，实验按条带使用。旧摘要格式的条带须重新编码后运行新基准。

`filter_erasures` 先标出 L0 和 L1 能恢复的单缺片。局部已覆盖 `want` 时，只保留请求的局部目标。否则局部恢复先执行，已恢复数据供全局阶段代入。选片直接汇总可读请求片、本次局部输入、可用数据及映射校验，后续再用齐全数据补请求的 L。

- 单缺片从一条方程直接扣减。若同一步要重建另一个 G，`recover_single_and_global` 用当前恢复符号更新新 G 的对应位置，最后填其首尾。
- 同组双缺片选中一份 L 和一份 G 时，共用 `recover_same_group_pair`。例如 D0、D1 读 D2～D7、L0、G+。A 在 G 的移位较小，B 的移位比 A 大 d。按窗把 G 对齐复制到 A，L 复制到 B，再代入已知符号。完成代入的位置分别存 `R[t]=A[t] XOR B[t−d]`、`S[t]=A[t] XOR B[t]`。消元时 A[t] 已抵消早先 B 的贡献，先做 `b[t] ^= a[t]`，再做 `a[t+d] ^= b[t]`。A 的反馈位置已经初始化，后续复制只补 A 中尚未复制的区间。输入处理到 `end` 时，后续已知符号最早会更新 A 的 `end−pivot`，所以只消元该位置之前的完整窗，最后再处理剩余位置。
- `RebuildGlobal` 由修复步骤是否要求另一份 G 决定。启用时还要初始化待写的新 G，在代入已知数据和每次消元后按移位累加同一批符号，外层统一保存尾部。纯双缺片复用同一内核的复制、代入和消元。
- 三缺片走 `recover_mapped_data<false>`，将 G+、中间片所属组的 L、G− 按窗映射到按号排列的三个输出。四缺片须两组各缺两片且四份校验可用，走 `recover_mapped_data<true>`，增加第二个局部槽。两种情况都先取两端当前符号，再解局部槽，最后按移位差前推。只选 G± 修两片时走 `recover_pair_with_both_globals`。

幸存 L/G 及 Redis 回复只读。联合消元在缺片槽内更新残差并得到最终符号。r68 删除了对幸存 G 首尾的附加一致性诊断，单缺片只求目标数据覆盖的区间。重建新 G 时仍写全首尾。调试若需要这项诊断，可查 `a839ce9` 中的 `check_global_edges`。输入片长异常返回 EINVAL，四擦除反例 {0,1,8,9} 只剩一条局部方程。

`ParityInput` 读主片和 Redis 回复，窗口复制直达输出槽。`prepare_global` 为重建的 G 分配含尾部的连续地址，`splice` 通过引用裁剪主片。

`RedisTails` 每次调用按需建立连接，默认 `127.0.0.1:6379`（profile `redis-port` 可调）。编码用MSET写两份尾部后，通过bufferlist引用保留同一缓冲的主片。联合恢复只GET所选G，主片只读，尾部直接读取该Redis回复持有的字节。解码按符号偏移直接访问这两个区域。重建G后写回尾部。局部修复没有Redis操作。选中键缺失返ENOENT，长度、连接或Redis回复异常返EIO，暂不重选。实验键无自动过期和回收。两种FastTT模式仅接受 `CODE_ENVIRONMENT_UTILITY` 和 `CODE_ENVIRONMENT_UTILITY_NODOUT`，实验范围见第1节。

**论文第二部分候选 · 双组各缺两片的流式联合修复。** 局部 XOR 可以进入联合方程，Azure 的有限域 LRC 也明确使用四个局部／全局方程处理两组各坏两片。Ceph v18.2.7 的官方插件按层单独调用子码，属于不同的解码实现。普通 FastTT 已用 P0 和 G+ 逐符号回代。四缺片可以延续原地映射和逐符号前推。 [Azure LRC §2.2.1](https://www.usenix.org/system/files/conference/atc12/atc12-final181_0.pdf#page=3)

- **原地映射。** 对前组 a<b、后组 c<d，将 G+、L0、L1、G− 的残差对齐到四个缺片槽 A、B、C、D。收到全部已知贡献后，当前 A 和 D 只依赖较早位置的缺失符号。由它们分别异或 B 和 C 的局部残差，再将四个恢复符号按各自正移位差前推。每个幸存符号加载一次，更新两个全局槽及一个所属组的局部槽。`recover_mapped_data<true>` 与三片共用分窗代入和消元。此前由局部方程消元形成的 U/V 差分方案留作对照。
- **覆盖与实验。** 该插件路径已通过两种模式的 36 种双组四数据片恢复。默认布局读四个幸存数据片和四份校验。论文对照可用整片生成 U/V 的同方程参考，固定 2 MiB、AVX2 和片内尾部，测峰值工作缓冲与解码耗时。
- **补充方向。** 让 `filter_erasures` 优先选出求解所需符号全在主片的 G，再由 `recover_fasttt` 跳过该次 Redis GET。当前格式下，D0+D1 可读 G+ 主片，D6+D7 可读 G− 主片。默认片长的随机符号模型中，保留 G± 的前区间时有 6/12 个同组双缺片可完全不用尾部，主片偏移一符号并从可用边界求解时有 8/12 个。首版只评估当前格式，记录 GET、成功率和延迟。
- **码转换备选。** P0=L0 XOR L1 且两布局的 G± 公式一致，8+3 到 8+2+2 可由 P0 加 4 个数据片求出两份 L，逆向可由两份 L 得到 P0。Redis 尾部需要按目标格式迁移键值。该方向有较近先例，单做拆分合并优先级较低。 [HACFS](https://www.usenix.org/system/files/conference/fast15/fast15-paper-xia.pdf#page=9) · [Shift-XOR Convertible LRC，ISIT 2025](https://2025.ieee-isit.org/media/document/isit-2025final-programpdf#page=49)

## 6. 验证结果与版本边界

r75 已在官方基线构建并安装。片内和 Redis 模式各验证 793 种 2 MiB 擦除，1～4 缺片分别成功 12/66/220/425 种，余下 70 种预期 EIO。与 r72 对照，757 种选片和状态相同，新增 36 种四数据片恢复。接口测试、两模式根脚本各 305 次逐字节检查及 8 类计时通过。日志在 `local_workspace/ec-tests/tsx-lrc-funnel-20261213-xKhl5f47/`，看 `mask-summary.log`、`checks.log` 和 `timing-ab.log`。

r74 独立验证。默认布局的显式分派模型与移位多项式秩在 12/66/220/425 个一至四擦除可恢复用例上一致。17,836 次全目标或部分目标请求用选择出的片重规划，结果一致。AVX2 四片分窗原型验证偶数 k=4..32 的 416,704 个短片用例和默认布局 36 个 2 MiB 用例。当时对照产物为 r72。原型和对照在 `local_workspace/ec-tests/tsx-lrc-funnel-review-20261213-MDrhghAn/`。

r73 规划评估基于 `0d88022`。独立原型将循环改为局部、全局、局部三个阶段，并按缺片形状直接选方程。偶数 k=4..32 的 242,060 个局部阶段后状态与原选择器的方程和顺序完全一致。默认布局片内模式的 298 种一至三擦除通过 2 MiB 逐字节对照，输入片号和字节数一致。五个用例七轮各 200 次，中位耗时变化在 −0.30% 至 +0.69%。

另用已安装产物屏蔽指定的候选 L，验证替代路径。2 MiB/片、片内模式、Xeon 8358 单线程，每种位置三轮各 80 次。12 种同组双缺片改选 G± 后，按位置取中位耗时下降 3.94%。48 种跨组三缺片直接走 G± 和中间片的 L，较先局部再联合的中位耗时下降 14.78%。两组对照每次均读 8 片，改选后多一份全局尾部。原型和数据在 `local_workspace/ec-tests/tsx-lrc-planner-review-20261213-2zJcwv6N/`，看 `prototype.diff`、`medians.csv` 和 `positions.csv`。

r71 接入验证。干净父树、旧版和部分接入父树均收敛为一份 CMake 修改，重复执行一致，额外本地改动在写入前报告冲突。两种 benchmark 重新构建并通过 ISA 单擦除。实测 D2 局部修复时，官方工具的输入没有 L0/L1，TSX 工具只传 D0、D1、D3、L0，共 8 MiB。默认片内与显式 Redis 各通过 303 次 2 MiB 逐字节修复及 1 次预期拒绝，接口测试通过。日志在 `local_workspace/ec-tests/tsx-ceph-stock-base-20261211-fYuccMQp/`。r70 迁移后的 M2 通过 11 种单擦除与双路执行，日志在 `local_workspace/ec-tests/tsx-ceph-minimal-integration-20261211-6tq10NAa/`。

r68 精简运行时检查，并使用 r67 产物对照。两种尾部模式各 793 种擦除的选片和结果一致，各 687 种逐字节通过、106 种预期 EIO。根脚本两模式各通过 303 次，Redis 的 k=6/10 通过 175/469 种，两模式 Memcheck 零错误。已安装到默认容器插件目录并通过 `check_lrc.sh` 和 2 MiB Redis benchmark 复测。日志在 `local_workspace/ec-tests/fasttt-lrc-lean-checks-20261210-YbYPzEkl/`，看 `verify.log` 和 `installed.log`。

r67 对照 r66，默认8+2+2、2 MiB/片、32 B符号、Xeon 8358 CPU 0 单线程，独立 Redis 绑 CPU 2。随机数据验字节，常量输入交替计时，四轮各 350 次。八种同组三缺片的 Redis 中位耗时下降 5.8%～9.1%，D0+D1+D2 为 1.219→1.108 ms。片内参考模式下降 8.2%～9.5%。Redis 的 D0+D1 对照为 0.881→0.880 ms。D0+D1+D2 代入阶段的幸存数据加载由约 22 MiB 减为 10 MiB，输出槽增加读改写。对片内参考的一例做 Cachegrind 模拟，数据显示总数据访问次数下降约 22%，一级数据缓存未命中数基本持平。命令、产物和数据在 `local_workspace/ec-tests/fasttt-lrc-triple-map-20261210-A9xmlK4u/`，查看 `medians.csv`、`cache-comparison.csv`。

r67 两模式各 793 种擦除逐项匹配 r66 的选片与恢复状态，687 种逐字节正确，106 种预期 EIO。合同测试、两模式各 303 次脚本验证、Redis k=6/10 的 175/469 种和两模式 Memcheck 通过。已安装到 `fasttt_reef:/usr/local/lib/ceph/erasure-code/libec_tsx_lrc.so`，构建 ID `8de0382d03ffc0468c7aeb0d57103324447025ef`。默认目录复测通过，包括 k=32 两组远间距三缺片、四种片长和两种尾部模式的 16 次校验。

r66 合并同组双缺片在有无新 G 两种目标下的 L、G 分窗消元。对照 r65 的同口径 Redis 计时，纯双缺片约慢 1%～3.5%，同时重建 G 小幅加快。两种情况共用校验复制、输入代入和原地消元。数据在 `local_workspace/ec-tests/fasttt-lrc-shared-window-20261210-PZa0QFbA/medians.csv`。

r65 对照已安装 r64，仍用 Xeon 8358 CPU 0、2 MiB/片、32 B 符号、单线程和隔离 Redis。四轮各 350 次，随机输入验字节、常量输入交替计时。Redis 中位毫秒/次，D0+D1+G+ 1.531→1.080，D0+D1+G− 1.527→1.077，纯 D0+D1 0.850→0.853。初版纯双缺片分窗映射复测为 0.854→0.879，r65 仅在同时重建 G 时采用。原型、命令和计时在 `local_workspace/ec-tests/fasttt-lrc-cfwp-map-20261210-YFd4Occk/`，看 `final-medians.csv` 和 `measure-medians.csv`。

同布局补测用普通版的前推方式，按移位差把解出的 B 异或进 A 输出的后续位置。该原型过接口测试与 Memcheck。六轮各 400 次，Redis 下 D0+D1 的直接／分窗回代／分窗前推为 0.894／0.890／0.896 ms，D0+D3 与 D6+D7 的分窗前推约慢 2%。补测在 `local_workspace/ec-tests/fasttt-lrc-pair-forward-20261210-XqAKK9Cl/medians.csv`。

r65 两模式各 793 种的输出与选片结果对照 r64，分别通过 687 种、预期拒绝 106 种。根脚本各额外验证 303 次，Redis 的 k=6/10 通过 175/469 种。接口测试验证了两份 G 的 Redis 尾部可在同次数据修复中精确再生，以及偶数 k=4..32 的跨窗边界。两模式 Memcheck 零错误，安装后从默认入口复测。

r64 对照已安装的 `abf3608` 基线，Ceph v18.2.7、Xeon 8358 CPU 0 单线程、2 MiB/片、32 B 符号，独立 Redis 绑 CPU 2。随机输入先逐字节预验，常量输入交替计时，三轮各 350 次。Redis 模式中位毫秒/次，D0+D1 1.204→0.858，D0+D1+D2 2.028→1.192，D0+D1+G+ 1.739→1.535，D0+G++L0 1.448→1.254。D2 对照 0.373→0.380，仍为四输入组内 XOR。计时包含选片、分配和 Redis 命令。拆分实验与最终对照在 `local_workspace/ec-tests/fasttt-lrc-zigzag-20261209-rrjfN97x/`，看 `v4-medians.csv`。

两模式的根目录 benchmark 各通过 303 次逐字节复原，合同测试和 Memcheck 通过。两模式各 793 种擦除与基线逐一比较，按一至四擦除通过 12/66/220/389，106 种返回 EIO，输出字节和实际选片集合均核对。Redis 模式 k=6/10 至三擦除分别验证 175/469 种。

r63 的历史同布局 ISA-L scaffold（`bb11837`）逐掩码通过 12/66/188/181，不能和 FastTT 对不同可恢复性的用例直接比较。独立移位矩阵秩检查给出 FastTT 的 425 种理论可解四擦除，距已实现的 389 种还差两组各缺两片的 36 种。ISA 对照与秩检查保存在 `local_workspace/ec-tests/fasttt-lrc-full-20261209-xZNnCXH6/`。

r57 已移除 ISA 嵌套调用和测试目标的 `ec_isa` 依赖。仅有 `libec_tsx_lrc.so` 的插件目录下，接口测试覆盖五种输入长度的1,490次恢复、两个模式的偶数k=4..32及Redis尾部异常。默认8+2+2、2MiB的两模式benchmark各通过303次逐字节恢复及1次预期拒绝。记录在 `local_workspace/ec-tests/fasttt-lrc-independent-20261203-pPmjEw4C/`。下文 scaffold 指历史对照，使用含该模式的历史提交复现。

r54 `tsx_mt` 经 `recmake.sh` 构建和Registry加载。2MiB的11个单擦除全部验证，接口测试覆盖1符号／17符号、校验与原式一致、原TSX二进制P0键和双尾部值、混合恢复及不支持的双数据擦除。OpenMP观测到4线程团队，4路各30次、8路各20次的同实例编解码流程通过，`check_lrc.sh` 回归通过。CPU 0–3首轮单请求，预算1→4的编码3.23→5.63GiB/s、单数据恢复26.84→44.41GiB/s，4路总吞吐8.95／46.07GiB/s。这里比较的是新内核的线程配置。原始记录在 `local_workspace/ec-tests/tsx-mt-prototype-20261124-weacYSqB/`。

r38 逐阶段日志与源码快照在 `local_workspace/ec-tests/fasttt-lrc-avx2-stages-20261122-VXD12nyj/`。各步固定2MiB、32B符号、CPU 0、单线程，`fasttt-redis` 使用独立Redis 16379，每项100次。每阶段跑合同测试、全部298种一至三片擦除和六类计时，以下是单轮毫秒/次。

| 阶段 | 编码 | D2 | 同组D0+D1 | D0+L0 | 同组D0+D1+D2 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 00-baseline | 29.976 | 4.403 | 17.707 | 15.670 | 39.330 |
| 01-avx2 | 7.826 | 0.717 | 5.723 | 4.567 | 10.823 |
| 02-epm | 7.793 | 0.716 | 5.010 | 4.559 | 10.017 |
| 03-cfwp | 6.643 | 0.716 | 3.777 | 3.775 | 6.839 |
| 04-nma | 6.049 | 0.717 | 3.781 | 3.758 | 6.762 |
| 05-tps | 5.409 | 0.408 | 3.713 | 3.279 | 6.881 |
| 05-tps 三轮中位 | 5.455 | 0.407 | 3.759 | 3.292 | 6.794 |

- 窗口阶段增加17符号的非整窗测试。最终通过5种输入长度的1,490次inline恢复、scaffold 532次恢复／64次预期拒绝、Redis 303次恢复／1次预期拒绝。单方程首尾篡改也按预期拒绝。安装产物确认含256位 `vpxor`。4KiB的Redis fixture与220种三擦除无内存访问错误；benchmark禁用插件退出清理，因此进程退出会报告16B注册对象，日志在 `final-validation/`。
- 针对EPM追加D0+D1+G+，只读D2～D7、G−、L0，三轮各200次，中位数AVX2阶段8.814ms，EPM阶段8.175ms，最终6.155ms。源码快照单独构建到 `mapping-ab/`。表中其他阶段为单轮探索数据。计时包含插件分配、Redis与摘要，吞吐分母为整条带8×2MiB。

r40 在 `19bd227` 用旧摘要模式已安装产物复测。Xeon 8358、CPU 0、单线程、每片2MiB，按模式轮换执行，三轮每项200次。解码只请求缺片，先用随机数据逐字节校验，再用常量数据计时，各插件按自身规则选片。数据为毫秒/次中位数。

| 用例 | FastTT-LRC Redis | ISA-L LRC scaffold（同布局） | ISA-L Cauchy 8+4（同主片容量） |
| --- | ---: | ---: | ---: |
| 编码 | 5.454 | 1.651 | 1.401 |
| 局部 D2 | 0.393 | 0.361 | 1.431 |
| 局部 L0 | 0.370 | 0.436 | 1.433 |
| 跨组 D0+D4 | 0.755 | 0.673 | 1.396 |
| 同组 D0+D1 | 3.724 | 0.864 | 1.396 |
| D0+L0 | 3.284 | 1.022 | 1.429 |
| 同组 D0+D1+D2 | 6.896 | 不可恢复 | 1.388 |
| D0+D1+G+ | 6.100 | 不可恢复 | 1.384 |

D2和L0的两种LRC均读4片，ISA 8+4读8片。跨组D0+D4可独立做两次局部修复。同组D0+D1均读8片。D0+L0的FastTT读8片、scaffold读9片。ISA 8+4按同片号匹配，它的8～11都是全局校验。FastTT全局路径包含Redis和整片摘要；这些对照尚未拆分耗时。命令、三轮数据、选片与校验日志在 `local_workspace/ec-tests/fasttt-lrc-matched-20261122-QkZ1wyVi/`。

解读对照时注明维度。同布局scaffold用于比较两边均可恢复的用例。它未覆盖FastTT联合方程支持的所有三擦除。无局部组的ISA-L Cauchy 8+4用于评估相同主片容量下的局部读片与容错取舍。2MiB片长下它通过全部495种四擦除。FastTT-LRC在Redis元数据可用时保证任意三擦除，{0,1,8,9}只剩L0能约束D0、D1，实际返回EIO。见同目录 `coverage-4uftV9Pu/`。若按任意三擦除的保证匹配，可用ISA-L Cauchy 8+3，记录它少一片全局校验且没有局部组。FastTT的Redis元数据另计。

r42 路径分测只对照同布局ISA-L LRC。Xeon 8358 CPU 0、单线程、2MiB/片、三轮各300次，随机输入预验。原产物重测总耗时为FastTT/ISA-L的中位毫秒。库函数计时与临时插件内分段计时分别执行，源码和日志保存在 `local_workspace/ec-tests/fasttt-lrc-path-costs-20261122-7SYmavh6/`，正式产物使用原哈希。

- 编码 5.561/1.647。FastTT 两次整片SHA-256 3.342ms，建连和MSET约0.081ms；G±计算0.826ms，两局部校验0.790ms，尾部封装拷贝0.363ms。普通8+3以P0首32B作键并复用插件连接，直接处理移位尾部；P0与G±还共用同一批输入加载。该轮LRC实现单独扫描两个局部校验，r44已融合。
- D2 0.380/0.406，两边均四输入XOR，计时内无Redis和摘要。D0+D1 3.826/0.878，FastTT一次整片SHA-256 1.679ms、全局/局部残差拷贝合计0.605ms、窗口联合求解1.338ms。ISA-L重用解码表，对每个偏移做无跨符号递推的GF线性组合。D0+L0 3.456/1.042，FastTT单方程计算0.697ms，仍会散列完整G。

r43 用已安装插件各测793种一至四片擦除，随机2MiB/片，目标为全部缺片。按最少选片仅供计划输入，成功逐字节对照，拒绝为EIO且输出为空。按擦除数1/2/3/4，FastTT Redis通过12/12、66/66、220/220、389/495，ISA-L scaffold通过12/12、66/66、188/220、181/495。scaffold拒绝的32种三擦除为同组三数据片（8种）或同组两数据片加一全局校验（24种）。限制来自分层规划。四个校验同失两边都可用8个数据片重建，纯校验擦除的15种非空子集全部通过。FastTT Redis的全局恢复依赖选中校验的尾部元数据，局部修复没有此依赖。逐掩码、分片类型汇总和临时测试源在 `local_workspace/ec-tests/fasttt-lrc-erasure-coverage-20261122-lFeBDjXB/`。

r44 的 `encode_chunks` 直接调用 `write_parities<true>`。每个16符号窗内，前两对更新L0，后两对更新L1，同时写G±；局部输出的第一对直接写入，第二对累加。双全局片重建走 `write_parities<false>`，组内单片恢复走 `write_local`。Redis尾部封装在校验生成后执行。

以已发布 `19bd227` 的产物为基线，2MiB、CPU 0、单线程、Redis模式交替跑五轮各300次，编码中位 5.408→4.903ms/次（减少9.3%）。另三轮插桩中，整片SHA-256 3.335→3.338ms，扣除SHA和Redis建连/命令后的时间 1.938→1.398ms（含编码及拷贝/分配）。合同测试、2MiB的303次Redis恢复和两种已安装插件各793种一至四片擦除复测通过，逐掩码结果与r43一致。原始数据和基线/融合产物在 `local_workspace/ec-tests/fasttt-lrc-fused-encode-20261122-0TmNDhIR/`。

r45 把k推广至4～32的偶数，locality默认k/2，m=2与两个局部组固定。最小k来自ISA子组至少两数据片，最大k来自64位移位多项式。k=6时D2、D3跨组，融合编码分别更新L0、L1。`coding_benchmark_lrc.sh` 仍复测默认8+2+2。其他k直接在benchmark设 `-P k=<偶数> -P m=2 -s <k×2097152>`，擦除D0、D1时加 `--use-minimum --decode-only-erased --erased 0 --erased 1 -w decode`。

- 三种模式通过k=4..32的布局参考和代表性恢复。安装后k=8两种模式各793种一至四擦除结果与选片逐项匹配r43。FastTT Redis在2MiB还穷举通过k=6的175种、k=10的469种一至三擦除，默认脚本通过303次，Redis合同测试Memcheck零错误。k=8编码A/B三轮各300次中位 4.878→4.884ms/次。
- 同组D0+D1两边均选k片，k=6/8/10分别为12/16/20MiB。FastTT选k−2数据片、G+、L0，scaffold选k−2数据片、两个全局校验。k=8的单轮200次计时为 3.748/0.905ms/次。命令与数据在 `local_workspace/ec-tests/fasttt-lrc-variable-k-20261122-xjZhnBYa/final-rerun/`。

r46 复核原版与LRC解码。普通FastTT一般路径把幸存校验映射到目标恢复缓冲，按窗初始化、代入和消元，Redis通过P0首32B取两份尾部。LRC先局部规划，联合求解前复制校验残差、读取选中的G尾部并校验完整摘要，再按窗构造各缺片的分子并递推。同组D0+D1的r42计时显示整片SHA约1.68ms/个G，Redis建连和GET合计约0.10ms，联合窗口约1.34ms。

`RedisTails::load` 对空vector先assign约2MiB再insert尾部，当前GCC11实测扩容并再拷贝前缀。仅在独立探针插件预留完整长度，保持同一SHA、选片和数据格式，合同测试通过。2MiB、单线程、五轮各300次，D0+D1 3.841→3.627ms，D0+L0 3.259→3.029ms。该轮仅做探针，r47已一并预留容量。记录在 `local_workspace/ec-tests/fasttt-lrc-decode-audit-20261122-evXiftRa/`。

r47 回归普通TSX的原始符号键思路。LRC每个G的首符号加片号作键，保留MSET/GET实测，值只存移位尾部。移除整片SHA-256和插件的OpenSSL链接，编码保留原缓冲中的主片，解码预留一次容量。二进制键测试、尾部字节对照、缺键/短值、尾部重建及三个模式k=4..32合同测试通过。2MiB默认脚本通过303次，安装产物两种模式各793种擦除状态及选片与r43一致，k=6/10的175/469种一至三擦除通过，Redis合同测试Memcheck零错误。

2MiB、CPU 0、单线程、Redis模式五轮各300次，摘要版→原始键版中位毫秒/次：编码 4.863→1.108，D0+D1 3.764→1.843，D0+L0 3.281→1.423。另三轮插桩中，建连加Redis命令编码约0.105ms，D0+D1约0.100ms。日志、产物和对照在 `local_workspace/ec-tests/fasttt-lrc-raw-tail-20261122-bHdZdkWB/`。

r49 在 `bb11837` 已安装产物复测，仅测同布局双方支持的用例。默认8+2+2、2MiB/片、CPU 0单线程。每组轮换顺序，五轮各300次，随机输入逐字节预验、常量输入计时。FastTT原始符号键版/ISA-L scaffold中位毫秒/次：编码1.085/1.631（14.40/9.58GiB/s），D2 0.369/0.365，L0 0.366/0.408，跨组D0+D4 0.722/0.670，同组D0+D1 1.851/0.879，D0+L0 1.366/1.031，G+重建0.778/0.695。D0+D1两边读8片，D0+L0与G+分别读8/9片。纳入同期旧摘要产物仅复核改版收益，原始键版仍实测Redis建连、MSET/GET。合同通过，默认脚本FastTT 303次、scaffold 83次。时间、范围、选片和命令见 `local_workspace/ec-tests/fasttt-lrc-raw-tail-matched-20261123-W9VFOBQp/`。

r50 基于 `bb11837` 分两步：①裁掉整片残差复制，按窗读主片和Redis尾部并保留余子式历史；②分子按窗累加到缺片输出，反馈传播后符号已在最终位置。D0+D1少分配两份整片残差（2MiB＋2MiB＋224B），省掉每个结果从分子窗搬出的独立写回。2MiB、CPU 0单线程、Redis模式交替五轮各300次，三阶段中位毫秒/次：D0+D1 1.854→1.400→1.280，D0+D3 1.852→1.306→1.248，D0+D1+G+ 2.307→1.858→1.733，D0+D1+D2 3.023→2.428→2.244，D0+L0 1.397→1.134→1.134，局部D2 0.364→0.363→0.364。六用例的读量和helper集合三阶段一致。

两步均过合同测试和默认303次。最终安装产物默认k=8两种模式各793种逐掩码结果一致，k=6/10分别175/469种一至三擦除通过，Redis合同测试Memcheck零错误。命令、源码快照和计时范围在 `local_workspace/ec-tests/fasttt-lrc-mapped-output-20261123-ixpJUzYM/`。

r51 逐项验证原版的省访存做法。以r50为基线，同组D0+D1代入的幸存数据从8份片等效加载降为6份，D0+D1+D2从11份降为5份。单位为代入阶段显式符号加载，Ceph选片字节数不变。G±首次覆盖直接写，编码中位耗时约1.07ms。四符号归约复测D0+L0约1.138→1.124ms、单G重建0.767→0.752ms。分子首写后仍需初始化未来可能收到反馈的位置。单缺数据同时重建G也复用窗口代入。

同口径五轮各300次，r50→r51中位毫秒/次为D0+D1 1.273→1.135，D0+D1+D2 2.242→2.023，D0+D1+G+ 1.753→1.684，D0+G++L0 2.337→1.460，D3+G−+L0 2.342→1.462。流式写入D2在只写时0.363→0.349ms，随即校验读回0.528→0.609ms，恢复结果供同次联合计算时1.546→1.599ms，保留普通写入。按窗清零待重建G使同组双缺片和三缺片分别慢约6%和5%，保留整片初始化。最终安装产物过默认303次及合同，两模式各793种状态／选片与基线一致，k=6/10分别通过175/469种，Redis合同Memcheck零错误。原始记录在 `local_workspace/ec-tests/fasttt-lrc-memory-traffic-20261123-foQtRNQb/`，`summary.csv` 为最终同轮对照。

r52 发布后用安装产物同轮比较 `bb11837`、`3c6be65` 和同布局 scaffold。默认8+2+2、2MiB/片、CPU 0单线程、Redis计入耗时，随机输入验字节，常量计时五轮各300次。旧版／优化版／scaffold中位毫秒/次为编码1.074／1.075／1.628，D2 0.369／0.369／0.364，D0+D1 1.863／1.165／0.886，D0+L0 1.368／1.116／1.030，D0+G++L0 2.581／1.479／1.334。两版FastTT的helper集合逐例一致。同组三数据片由3.004降至2.074，D0+D1+G+由2.308降至1.664。FastTT/ISA对照通过303／83次字节校验，接口合同通过。命令、产物SHA和11项完整结果在 `local_workspace/ec-tests/fasttt-lrc-published-3c6be65-20261123-1yDTPD5I/`，入口为 `comparison.csv`。数据留在本机。

r37确认Ceph的普通FastTT和LRC性能统一使用Redis。LRC benchmark省略mode的2MiB冒烟测试已验证默认走`fasttt-redis`，通过303次字节校验。日志在 `local_workspace/ec-tests/fasttt-lrc-redis-default-SNhjBmXy/default.log`。

r36 在Xeon 8358上按2MiB／32B、CPU 0、单线程跑三轮，每项100次。普通163项／轮、LRC 18项／轮。另做匹配擦除的ISA 8+4对照、8+3的11个单擦除位置、部分2,000次复核和Cerasure 24条用例。报告和原始数据在 `local_workspace/ec-tests/fasttt-perf-initial-UzUXGWio/report.md`。

- 原论文趋势部分复现。以8+3为例，FastTT编码15.11 GiB/s vs ISA-L 13.26，一擦除23.92 vs 21.75，多擦除落后；2,000次复核及位置扫描均未恢复论文单擦除倍率。型号和ISA-L SIMD调度无法从这轮单独归因。
- LRC同布局scaffold／inline／Redis编码分别1.734／26.152／30.036ms，D2局部修复0.395／4.387／4.409ms。已在反汇编中确认参考XOR循环逐字节工作。Redis路径的整片SHA-256对照约1.68ms/片。跨组选局部修两个数据片较同组联合快约一倍。

早期验证证据。1～64KiB的Redis回归、断连失败和元数据损坏用例在 `local_workspace/ec-tests/fasttt-lrc-redis-nq41fxAT/`。内存参考版与ISA对照在 `local_workspace/ec-tests/fasttt-lrc-core-20261121-XX1zmktH/`，其中ISA表缓存退出的malloc／delete不匹配已用旧插件对照重现。

旧基线证据仍分开使用。r27普通插件48命令／6522组合与8/3的70项计时在 `local_workspace/ec-tests/lrc-benchmark-integration-20261114-C2Ymok3Q/`。r22基类包装与官方LRC额外未填输出对照见 `local_workspace/ec-tests/lrc-default-wrappers-20261111-90phCRas/`。论文附录旧插件流程记录见 `local_workspace/paper-reproduction/appendix-report-20261102.md`，含163项各2000次、独立Cerasure和历史BlueStore验证。它们与本轮FastTT-LRC内存测试的适用范围不同。

## 7. 后续维护这两份文档

**人读设计**只保留当前实现、关键函数／参数和少量贯穿例子；不放实验流水、凭据过程或仓库进度。**本交接**保存可继续开发的目标／阶段、版本与dirty状态、运行入口、必要技术结论、已验证边界、未决问题和下一项任务。核心事实直接写清，源码位置／日志是定位与补充，不用旧聊天或另一报告替代必要上下文。

更新按“当前事实优先”进行：修改相应状态和结论，合并重复内容；普通问答不逐轮建章节。历史只保留仍影响实现的决策原因、失败教训和验证边界，已撤回的包装／旧Ceph教程不与现状并列。不要为显得详细重复同一结论，也不要为压字数删掉恢复工作所需信息。周报等单次总结不写进核心文档。

发生代码进展、重要结论、目标／范围／环境／分支变化或交接时，联动第0节、相关技术结论、第6节证据与第1节下一步；区分“计划／代码存在／编译／正确性／性能／系统验收”。仅聊天解释且无新事实时，不必新增历史记录或实验。版本／代码变化后再运行适当检查，文档编辑不机械重跑构建。

本文由主agent单写。写前以排他创建取得 `docs/agent/.fasttt-handoff.lock`，记录维护者／起始时间／所基修订；持锁重读最新正文再合并。已有锁先核验实际持有者，不能仅因超时删除；其他agent只交发现。保存到同目录唯一临时文件，校验UTF-8／围栏／相对入口／当前状态，原子替换后释放锁。锁／临时文件不入Git；修订变化则重读合并，不覆盖。本文保存成功才可声称已同步。

收尾给出真实的改动、验证和未完成项；若有运行任务，写清观察／停止方法。提交／推送依当次授权，成功后核对远端SHA；不能把未提交文档当已发布。README和AGENTS仅导航，不维护另一套台账。
