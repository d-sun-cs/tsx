# FastTT-LRC 中文源码导览

## 在 VS Code 中播放

1. 将 TSX 仓库作为工作区文件夹打开。单独阅读时用 **File → Open Folder…** 打开 `src/erasure-code/tsx`。如果当前已经打开整个 Ceph，可以用 **File → Add Folder to Workspace…** 把同一个 `tsx` 目录加入当前工作区。
2. 在资源管理器的 **CodeTour** 区域展开 **FastTT-LRC 核心流程**，从 **条带布局** 开始。也可以从命令面板运行 **CodeTour: Start Tour**。刚加入目录时若列表尚未刷新，可运行 **Developer: Reload Window**。
3. 用 **Next / Previous** 顺序阅读。正文标题在 CodeTour 的步骤编号下方。需要回查某项实现时，可以打开 **FastTT-LRC 实现细节**，从 **细节索引** 选相应主题。

CodeTour 从已打开的各工作区根目录查找 `.tours`，并以导览所属的工作区根解析源码文件。两份导览都存放在 TSX 根的 `.tours` 下。[CodeTour 官方格式与播放说明](https://github.com/microsoft/codetour/blob/main/README.md#tour-files)

## 核心流程与实现细节

| 导览 | 内容 |
| --- | --- |
| [核心流程](../.tours/fasttt-lrc.tour) | 7 步。先看 8+2+2 的布局和如何一趟写完四份校验，再用 `D2` 与 `D0+D1` 两个例子跟完选片、局部恢复和联合恢复。 |
| [实现细节](../.tours/fasttt-lrc-details.tour) | 按问题查阅。包含 `k/m`、片长对齐、校验尾部、修复规划、方程和窗口缓冲，以及测试。 |

例如查看 `get_chunk_size()` 时，打开 **片长为什么按 32 B 对齐**，即可用 257 B 输入跟到 `stripe_alignment`、`stripes` 和最终片长。若要查输入长度来自哪里，再点 **条带宽度由谁决定**。链接文字与目标步骤标题相同。

要临时查看任意符号，可以在 VS Code 里用 **Peek Definition** 留在当前编辑位置，或用 **Go to Definition** 跳转，再用 **Go Back** 返回。CodeTour 的 **Previous** 则回到当前导览的上一步。[CodeTour 跨导览链接规则](https://github.com/microsoft/codetour/blob/main/README.md#tour-references)

[设计说明](fasttt-lrc-design.md)适合快速回顾布局和接口，[开发交接](agent/fasttt-handoff.md)保存构建和实验命令。

## 更新导览

主流程只铺出读懂算法所需的输入、决策和结果，沿同一组片号举例。实现细节每步解决一个问题，给出必要的理由和用例。用 `file` 和 `pattern` 定位源码，用 `title` 提供侧栏标题，正文第一行也写 `## 步骤标题`。调整标题或顺序后，检查同导览和跨导览的跳转文字及编号。
