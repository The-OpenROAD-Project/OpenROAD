# GPL 开发者入门

先读 [模块总览](gpl-overview.md) 理解布局目标，再查 [GPL README](../README.md) 的命令和参数。本文只保留跑通测试、阅读源码和修改代码所需的路径。

## 1. 跑通一个最小测试

在仓库根目录执行：

```sh
bazelisk build //:openroad
bazelisk test --test_output=errors //src/gpl/test:simple01-tcl_test
```

阅读 [simple01.tcl](../test/simple01.tcl)，确认设计输入、布局命令和输出。随后按需要比较 timing-driven 的 [simple01-td.tcl](../test/simple01-td.tcl) 和 routability-driven 的 [simple01-rd.tcl](../test/simple01-rd.tcl)。每次只改变一个参数，观察 HPWL、overflow、运行时间和后续布局布线质量。

## 2. 按主调用链阅读

普通全局布局的主干如下；增量模式及其他可选路径以源码为准。

```text
global_placement
  → Tcl 参数解析 / SWIG 绑定 / PlaceOptions
  → Replace::doInitialPlace（可跳过）
    → PlacerBaseCommon / PlacerBase
    → InitialPlace::doBicgstabPlace
  → Replace::doNesterovPlace
    → Nesterov 数据模型初始化
    → 线长与密度梯度、坐标更新、收敛检查
    → 按配置执行时序和拥塞反馈
  → 坐标写回 OpenDB
```

| 阅读顺序 | 源码与关注点 |
| --- | --- |
| 命令入口 | [replace.tcl](../src/replace.tcl)、[replace.i](../src/replace.i)：参数如何进入 C++ |
| 配置与编排 | [Replace.h](../include/gpl/Replace.h)、[replace.cpp](../src/replace.cpp)：默认值、校验、对象生命周期及阶段切换 |
| 数据转换 | [placerBase.h](../src/placerBase.h)、[placerBase.cpp](../src/placerBase.cpp)：OpenDB 对象如何进入布局模型 |
| 初始布局 | [initialPlace.cpp](../src/initialPlace.cpp)：B2B 网络建模、稀疏矩阵、BiCGSTAB 求解与坐标更新 |
| 非线性布局 | [nesterovBase.cpp](../src/nesterovBase.cpp)、[nesterovPlace.cpp](../src/nesterovPlace.cpp)：线长/密度计算、迭代、回退与收敛 |
| 可选反馈 | [timingBase.cpp](../src/timingBase.cpp)、[routeBase.cpp](../src/routeBase.cpp)：关键网络加权、单元面积膨胀及状态恢复 |

初始布局的执行流程、B2B 矩阵推导和收敛条件见 [Replace::doInitialPlace 技术文档](doInitialPlace.md)。

## 3. 先分清数据模型

OpenDB 保存设计数据；GPL 的自有对象承载布局所需的几何缓存、索引和算法状态。这样可以统一处理引脚类型、表达虚拟对象，并将迭代状态与数据库对象分开。具体性能收益需要测量，不能仅凭类大小推断。

- **`PlacerBaseCommon`：全局共享数据。** 从 OpenDB 建立 `Instance`、`Pin`、`Net` 及映射关系，处理几何、padding 和引脚密度面积调整。`Pin` 统一表示实例引脚与边界引脚。
- **`PlacerBase`：每个布局区域的数据。** 基于共享数据过滤和分类实例，统计面积，用 dummy 实例表达不可用站点。它与 `PlacerBaseCommon` 是前后相接的两层，不是两套重复初始化。
- **`NesterovBaseCommon`：共享的优化对象。** 管理 `GCell/GPin/GNet` 及相关映射，为线长计算提供数据。
- **`NesterovBase`：区域内的密度状态。** 管理 bin、filler、密度和迭代坐标。filler 用于密度模型，与表示不可用站点的 dummy 实例用途不同。
- **`NesterovPlace`：迭代控制。** 协调梯度、步长、收敛与时序/拥塞反馈。

阅读坐标更新时，区分 OpenDB 坐标、优化模型中的普通几何坐标，以及密度计算使用的虚拟尺寸和坐标。模型中的面积膨胀不等于实际更换库单元；时序优化是否保留网表调整则取决于配置。

## 4. 修改代码的最小闭环

1. 从现有小测试复现现象，追到数据创建或状态更新的位置。
2. 修改命令参数时同步检查 Tcl、SWIG、`PlaceOptions` 默认值和校验、README，以及对应测试。
3. 新增回归测试只在 [test/BUILD](../test/BUILD) 注册。构建与测试规则见仓库 [AGENTS.md](../../../AGENTS.md) 和 [测试指南](../../../docs/agents/testing.md)。
4. 先跑相关测试；涉及共享数据模型或主循环时，扩大到 `bazelisk test --test_output=errors //src/gpl/test/...`。按改动覆盖多区域、增量、时序或拥塞路径；涉及 GPU 时检查 CPU/GPU 一致性。
5. 算法变化除通过 golden 检查外，还要评估收敛、确定性、运行时间和后续详细布局/布线质量，不能只看 HPWL。

## 历史专题笔记

以下文档已归档，不作为当前接口或性能结论的依据；需要详细推导时可对照当前源码阅读。

- [共享数据初始化](archive/placerBase_init_flow.md)
- [区域数据初始化](archive/PlacerBase初始化过程.md)
- [初始布局与 BiCGSTAB](archive/doInitialPlace.md)
- [自有数据模型的设计讨论](archive/WhyGPLDefinesOwnClasses.md)
