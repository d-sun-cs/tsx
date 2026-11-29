# FastTT-LRC 中文源码导览

## 在 VS Code 中播放

1. 将 TSX 仓库作为工作区文件夹打开。单独阅读时用 **File → Open Folder…** 打开 `src/erasure-code/tsx`。如果当前已经打开整个 Ceph，可以用 **File → Add Folder to Workspace…** 把同一个 `tsx` 目录加入当前工作区。
2. 在资源管理器的 **CodeTour** 区域展开 **FastTT-LRC 数据结构** 或 **FastTT-LRC 算法流程**。也可以从命令面板运行 **CodeTour: Start Tour**。若刚加入目录，导览列表尚未刷新，可运行 **Developer: Reload Window**。
3. 用步骤里的 **Next / Previous** 顺序阅读，或直接从侧栏选一项。算法导览的第一步有布局、编码、恢复、实验的跳转入口。

CodeTour 从已打开的各工作区根目录查找 `.tours`，并以导览所属的工作区根解析源码文件。两份导览都存放在 TSX 根的 `.tours` 下。[CodeTour 官方格式与播放说明](https://github.com/microsoft/codetour/blob/main/README.md#tour-files)

## 两条平级路线

| 导览 | 适合什么时候读 |
| --- | --- |
| [数据结构](../.tours/fasttt-lrc-data.tour) | 查一个片号、字段或地址的含义。覆盖 `Layout`、`Layer`、`RepairPlan`、移位系数及联合解码的缓冲。 |
| [算法流程](../.tours/fasttt-lrc.tour) | 从公开入口走一次写入或修复。覆盖融合编码、局部选片、ISA 对照、D0 与 D1 联合求解及内存验证。 |

步骤里的链接可以跨导览。例如在算法的 **融合编码** 里点 **看首写区间如何表示**，就能读 `WrittenParity` 的字段和例子，再用 **回到 write_parities 的 plus.add / minus.add** 回编码循环。联合主循环也可以往返查看 `ParityInput`、`ResidualWindow` 和 `RecoveryColumn`。当一个结构被多个算法使用时，结构步骤会列出各个返回入口。

要临时查看任意符号，可以在 VS Code 里用 **Peek Definition** 留在当前编辑位置，或用 **Go to Definition** 跳转，再用 **Go Back** 返回。CodeTour 的 **Previous** 则回到当前导览的上一步。[CodeTour 跨导览链接规则](https://github.com/microsoft/codetour/blob/main/README.md#tour-references)

[设计说明](fasttt-lrc-design.md)适合快速回顾布局和接口，[开发交接](agent/fasttt-handoff.md)保存构建和实验命令。

## 更新导览

`.tour` 的 `steps` 用 `file` 指定相对 TSX 根的文件，`pattern` 匹配唯一的函数签名、结构体或关键循环，`description` 保存 Markdown 讲解。源码增减行时会重新匹配锚点。调整步骤顺序、导览标题或源码名称时，检查同导览的 `[文字][#N]`、跨导览的 `[文字][导览标题#N]` 与源码锚点。
