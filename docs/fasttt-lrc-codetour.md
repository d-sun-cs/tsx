# FastTT-LRC 中文源码导览

## 在 VS Code 中播放

1. 将 TSX 仓库作为工作区文件夹打开。单独阅读时用 **File → Open Folder…** 打开 `src/erasure-code/tsx`。如果当前已经打开整个 Ceph，可以用 **File → Add Folder to Workspace…** 把同一个 `tsx` 目录加入当前工作区。
2. 在资源管理器的 **CodeTour** 区域展开 **FastTT-LRC 核心流程**，从 **发起编码** 开始。也可以从命令面板运行 **CodeTour: Start Tour**。刚加入目录时若列表尚未刷新，可运行 **Developer: Reload Window**。
3. 用 **Next / Previous** 顺序阅读。正文标题在 CodeTour 步骤编号下方。看完主线后，打开 **FastTT-LRC 实现细节**，从 **从脚本传入一次编码** 开始。

两条导览都直接定位到 Ceph 基类和内存 benchmark 的调用行。跨文件步骤按 `tsx` 在 `src/erasure-code/tsx` 下的接入布局查找父仓库源文件，benchmark 使用应用项目接入补丁后的 Ceph v18.2.7。[CodeTour 导览格式](https://github.com/microsoft/codetour/blob/main/README.md#tour-files)

## 核心流程与实现细节

| 导览 | 编码 | 解码 |
| --- | --- | --- |
| [核心流程](../.tours/fasttt-lrc.tour) | 第 1～5 步，从 `encode`、基类切片到一趟写出四份校验。 | 第 6～16 步，从读前选片到局部与联合求解，再核对结果。 |
| [实现细节](../.tours/fasttt-lrc-details.tour) | 第 1～27 步，从脚本配置和初始化到缓冲准备、窗口算法、Redis 尾部和编码返回。第 11 步发起 `encode`。 | 第 28～40 步跟读前规划。第 41～68 步跟解码、原地写回和逐字节校验。 |

两条导览使用同样的两次请求。第一轮恢复 `D2`，读 `D0、D1、D3、L0`。走完 `D2` 的写回和校验后，再从同一个解码分支点进入第二轮，同时恢复 `D0、D1`，读 `D2..D7、L0、G+`。联合求解处标有现行路径和待验证的一次递推方案。

细节版遇到新结构会停在定义处，再回到使用它的语句。比如 **为 D2 至 D7 预先找好异或目的地** 进入 **SubstitutionInput 保存一份输入的多个去向**，接着回到 `recover_fasttt` 的窗口准备。直接点正文链接也会到对应标题的步骤。临时查其他符号可用 VS Code 的 **Peek Definition**，或用 **Go to Definition** 后 **Go Back**。[CodeTour 导览内与跨导览跳转](https://github.com/microsoft/codetour/blob/main/README.md#tour-references)

[设计说明](fasttt-lrc-design.md)适合快速回顾布局和接口，[开发交接](agent/fasttt-handoff.md)保存构建和实验命令。

## 更新导览

沿实际调用和返回顺序安排步骤，两条导览共用同一组例子。说明结构定义后，下一步回到使用它的位置。长函数按代码中的准备、计算和写回分别标注。用 `file` 和 `pattern` 定位源码，用 `title` 提供侧栏标题，正文第一行也写 `## 步骤标题`。调整标题或顺序后，检查定位语句和跳转目标。
