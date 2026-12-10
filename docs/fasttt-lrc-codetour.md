# FastTT-LRC 中文源码导览

## 在 VS Code 中播放

1. 将 TSX 仓库作为工作区文件夹打开。单独阅读时用 **File → Open Folder…** 打开 `src/erasure-code/tsx`。如果当前已经打开整个 Ceph，可以用 **File → Add Folder to Workspace…** 把同一个 `tsx` 目录加入当前工作区。
2. 在资源管理器的 **CodeTour** 区域展开 **FastTT-LRC 核心流程**，从 **发起编码** 开始。也可以从命令面板运行 **CodeTour: Start Tour**。刚加入目录时若列表尚未刷新，可运行 **Developer: Reload Window**。
3. 用 **Next / Previous** 顺序阅读。每步标题下方显示调用路径。看完主线后，打开 **FastTT-LRC 实现细节**，从 **从脚本传入一次编码** 开始。

两条导览都直接定位到 Ceph 基类和内存 benchmark 的调用行。跨文件步骤按 `tsx` 在 `src/erasure-code/tsx` 下的接入布局查找父仓库源文件，benchmark 使用应用项目接入补丁后的 Ceph v18.2.7。[CodeTour 导览格式](https://github.com/microsoft/codetour/blob/main/README.md#tour-files)

## 核心流程与实现细节

| 导览 | 编码 | 解码 |
| --- | --- | --- |
| [核心流程](../.tours/fasttt-lrc.tour) | 第 1～5 步，从 `encode`、基类切片到一趟写出四份校验。 | 第 6～16 步，从读前选片到局部与联合求解，再核对结果。 |
| [实现细节](../.tours/fasttt-lrc-details.tour) | 第 1～27 步，从脚本配置和初始化到缓冲准备、窗口算法、Redis 尾部和编码返回。第 11 步发起 `encode`，第 16 步解释 `WriteLocals`。 | 第 28～40 步跟读前规划，第 41～64 步跟解码和逐字节校验，第 65～73 步看三片联合恢复，第 74～79 步看恢复数据时重建 G，第 80 步看只重建 G+ 和 G−。 |

两条导览都以两次缺片请求为主线。第一轮恢复 `D2`，读 `D0、D1、D3、L0`。第二轮恢复同组的 `D0、D1`，读 `D2..D7、L0、G+`。细节版随后从同一个解码入口看三缺片以及恢复数据时重建全局校验的例子。

### 读调用路径

路径从 benchmark 的 `main()` 沿 `ErasureCodeBench::run()` 进入本轮的 `encode()` 或 `decode()`。`↳` 表示调用继续到了另一个源码文件。阶段名带缺片号时，表示这一步正在看哪次修复请求。选片返回后，路径会回到 benchmark 的 `decode_once()`，再沿基类 `decode()` 进入实际修复。

数据结构步骤同时标出**首次用到**和**定义位置**。例如 `RepairStep` 在读前选片的 `make_repair_plan()` 中创建，定义在 `ErasureCodeTsxLrc.h` 的 `ErasureCodeTsxLrc` 类里。正文中的链接可以跳到标明的步骤。临时查其他符号可用 VS Code 的 **Peek Definition**，或用 **Go to Definition** 后 **Go Back**。[CodeTour 导览内与跨导览跳转](https://github.com/microsoft/codetour/blob/main/README.md#tour-references)

[设计说明](fasttt-lrc-design.md)适合快速回顾布局和接口，[开发交接](agent/fasttt-handoff.md)保存构建和实验命令。

## 更新导览

沿实际调用和返回顺序安排步骤。用 `file` 和 `pattern` 定位源码，用 `title` 提供侧栏标题，正文第一行写 `## 步骤标题`。标题下一段写到当前源码为止的调用路径。讲解结构时写首次使用它的调用路径及定义所属的文件、类或函数。调整标题、调用路径或顺序后，检查源码定位和跳转目标。
