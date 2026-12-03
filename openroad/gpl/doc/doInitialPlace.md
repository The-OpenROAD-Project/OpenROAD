# Replace::doInitialPlace：初始布局的执行流程与数学模型

本文面向希望阅读或修改 GPL 初始布局代码的开发者，依据 2026-11-08 的当前工作区编写（HEAD 为 `e7d022379c`，包含工作区中已有的源码修改）。入口为 [Replace::doInitialPlace](../src/replace.cpp)，算法主体为 [InitialPlace](../src/initialPlace.cpp)，线性求解封装为 [cpuSparseSolve](../src/solver.cpp)。

## 1. 初始布局解决什么问题

`Replace::doInitialPlace` 根据网表连接关系，为可布局实例产生一组供后续全局布局使用的起始坐标。它反复构造 B2B（Bound-to-Bound）线长近似模型，将每一轮的位置更新转化为两个稀疏线性方程组，再调用 BiCGSTAB 求解。

这一阶段的目标是建立连接关系驱动的初始分布。其求解目标没有密度惩罚项，因此实例可能大量重叠；结果还需要经过 Nesterov 全局布局及后续合法化、详细布局。模型覆盖 `PlacerBaseCommon::placeInsts()` 中的实例，具体可移动对象由数据库状态决定，也可能包含可移动宏块。

普通布局的主要调用关系如下：

```mermaid
flowchart TD
    A[global_placement] --> B[Tcl 参数解析与 SWIG 绑定]
    B --> C[Replace::doInitialPlace]
    C --> D[检查 rows 与可选 IO 布局前提]
    D --> E[按需创建 PlacerBaseCommon 和各区域 PlacerBase]
    E --> F[创建 InitialPlace 并执行初始布局]
    F --> G[Replace::doNesterovPlace]
    G --> H[清理本次布局内部对象]
```

相关代码位于 [replace.tcl](../src/replace.tcl)、[replace.i](../src/replace.i) 和 [replace.cpp](../src/replace.cpp)。C++ 的 `Replace::doPlace` 也依次调用初始布局和 Nesterov 布局；存在未放置实例时，增量布局还会在锁定已有实例后调用初始布局。

## 2. 接口与参数

声明见 [Replace.h](../include/gpl/Replace.h)：

```cpp
void doInitialPlace(int threads, const PlaceOptions& options = {});
```

`threads` 传入线性求解封装，并通过 `omp_set_num_threads(threads)` 设置 OpenMP 线程数。X、Y 两个系统在当前实现中按顺序求解；实际并行效果还取决于 Eigen 的构建配置和矩阵规模。Tcl 绑定的 `placementThreads()` 会把超过物理核心数的线程请求限制为物理核心数，直接 C++ 调用不经过这个绑定层。

初始布局配置由 `PlaceOptions` 提取为只读的 `InitialPlaceVars`：

| `PlaceOptions` 成员 | 默认值 | 算法中的含义 | Tcl 入口 |
| --- | --- | --- | --- |
| `initialPlaceMaxIter` | `20` | 外层重新建模与求解的最大轮数 | `-initial_place_max_iter` |
| `initialPlaceMinDiffLength` | `1500` | 距离权重的最小分母，单位为 DBU | 无同名公开开关 |
| `initialPlaceMaxSolverIter` | `100` | 每个方向、每轮 BiCGSTAB 的最大迭代数 | 无同名公开开关 |
| `initialPlaceMaxFanout` | `200` | 原始 pin 数达到此值时跳过整条 net | `-initial_place_max_fanout` |
| `initialPlaceNetWeightScale` | `800` | B2B 边权的统一缩放系数 | 无同名公开开关 |
| `forceCenterInitialPlace` | `false` | 对普通未锁定实例，忽略已有位置，使用 core 中心 | `-force_center_initial_place` |
| `placeIosMode` | `false` | 初始求解中排除可移动 IO，保留固定 IO 锚点 | `-place_ios` |

`InitialPlaceVars::debug` 来自 `Replace::gui_debug_initial_`，由调试接口控制。`1500 DBU` 不是固定的微米距离，换算时应使用当前工艺的 DBU/μm。

这里有两层迭代：外层更新极值 pin、边权和矩阵；内层 BiCGSTAB 在本轮固定的矩阵上求解。提高 `initialPlaceMaxSolverIter` 不会增加外层建模次数。

## 3. Replace 层：数据准备与对象生命周期

`Replace::doInitialPlace` 本身负责组织执行，主要工作如下。

1. **检查输入前提。** `checkHasCoreRows()` 在没有 core rows 时报告 `GPL-0130`。启用 `placeIosMode` 后，`checkPlaceIosSupported()` 还检查 die 形状以及 IO 水平、垂直放置层的配置，相关错误为 `GPL-0173` 和 `GPL-0174`。
2. **按需建立共享数据。** 只有 `pbc_ == nullptr` 时才创建 `PlacerBaseCommon`，将 OpenDB 实例、pin、net 和几何信息转换为 GPL 内部对象。共享数据初始化会纳入 SIGNAL 和 CLOCK 类型的网络，并按 `skipIoMode` 决定是否纳入边界端口。
3. **建立区域数据。** 先创建顶层 `PlacerBase`，再为每个 region 中的 group 创建对应对象。如果顶层没有可布局实例，移除该顶层对象并报告 `GPL-0123`，最后累计 `total_placeable_insts_`。
4. **建立并运行求解器。** 从本次 `options` 构造 `InitialPlaceVars`，创建新的 `InitialPlace`，保存到 `ip_`，调用 `doBicgstabPlace(threads)`。

构造 `PlacerBase` 时传入的 `true` 是 **`check_density`**，用于初始化中的容量检查；它不表示“将实例移到中心”。位置初始化由 `InitialPlace::placeInstsInitialPositions()` 完成。

`pbc_` 和各区域 `PlacerBase` 采用共享所有权，`ip_` 使用独占所有权。共享模型已存在时，重复调用会复用它，但仍会新建 `InitialPlace` 并重新执行位置初始化。因而不能假设改变本次 `options` 就能重建此前缓存的全部数据库模型。

普通 Tcl `global_placement` 在结束时调用 `replace_reset_cmd` 清理内部对象；已写入 OpenDB 的位置会保留。直接调用 C++ 接口时，需要自行考虑模型复用与 `reset()` 的时机。

## 4. InitialPlace 层：起始位置和主循环

### 4.1 初始坐标从哪里来

`placeInstsInitialPositions()` 遍历共享模型的 `placeInsts()`，按以下优先级处理：

| 优先级 | 条件 | 行为 |
| --- | --- | --- |
| 1 | `inst->isLocked()` | 保留现有内部位置，跳过初始化 |
| 2 | 实例属于带 region 的 group | 使用所有 region boundary 的整体包围盒中心 |
| 3 | 未强制居中，且 `dbInst::isPlaced()` | 使用数据库实例包围盒的中心 |
| 4 | 其余实例 | 使用 core 中心 |

region 分支优先于保留数据库位置，因此 region 中已放置的未锁定实例也会重新居中。多个不相连 boundary 的整体包围盒中心可能落在 boundary 之间的空隙中。

此处调用的是 `Instance::setCenterLocation()`：更新内部实例几何和关联 pin 坐标，尚未写回 OpenDB。日志 `GPL-0051` 统计使用 ODB 位置、core 中心和 region 中心的实例数量，不计入被跳过的锁定实例。

随后 `setPlaceInstExtId()` 为 `placeInsts()` 中的实例分配连续索引 `0..N-1`，作为矩阵行列和向量下标。锁定的可布局实例仍占据索引；数据库固定实例不属于这个未知量集合。

### 4.2 一轮迭代的准确顺序

省略图形调试后的主循环可以写成：

```text
初始化内部实例位置
为可布局实例分配 ExtId
for iter = 1 .. maxIter:
    更新每条 net 的 X/Y 极值 pin 标记
    以当前 pin 坐标重建 Ax、Ay、bx、by 和求解初值
    分别求解 Ax*x = bx、Ay*y = by
    若任一方向返回 NaN：警告并退出本轮循环
    打印残差与当前内部模型的 HPWL
    截断、约束求解坐标，并写回内部模型和 OpenDB
    若 max(error.x, error.y) <= 1e-5 且 iter >= 5：退出循环
```

`maxIter == 0` 时仍会完成内部位置初始化和索引分配，只跳过外层循环。它不会执行循环中的数据库坐标回写，但后续 Nesterov 阶段能读取初始化后的内部位置。

## 5. B2B 建模：哪些 pin 对产生连接力

### 5.1 按方向选择极值 pin

对一条 net，其半周长指标为：

$$
\operatorname{HPWL}=(p_{\max,x}-p_{\min,x})+(p_{\max,y}-p_{\min,y}).
$$

`updatePinInfo()` 在每轮开始时清除旧标记，然后分别寻找 X、Y 方向的 min/max pin。比较使用严格大于或小于，因此坐标相同的候选通常由遍历中先遇到的 pin 保留标记。

`createSparseMatrix()` 在 X 方向接受一个 pin 对的条件是：**两个端点中至少有一个是 X 方向的 min/max pin**。Y 方向使用对应的 Y 标记。

例如 X 坐标依次为 `0、30、70、100`，则会保留 `0–30、0–70、0–100、30–100、70–100`，而跳过 `30–70`。内部 pin 会通过与极值 pin 的连接参与求解。

### 5.2 过滤规则与边权

建模先按原始 net 的 pin 数 `k` 过滤：`k <= 1` 或 `k >= maxFanout` 时跳过。这里的 fanout 实际指 `getPins().size()`，包含模型中的驱动端和接收端，并非单纯的负载数量。

启用 `placeIosMode` 时，可移动 BTerm 从极值选择及本轮 `solve_pins` 中排除；判断依据为第一个 BPin 的 placement status 是否 `isFixed()`。固定 IO 仍作为锚点。过滤可移动 IO 后，fanout 门限和下面的 `k-1` 分母仍使用原始 pin 数。

对保留的 pin 对，X 方向权重为：

$$
\alpha_n=\frac{\text{netWeightScale}}{k-1},\qquad
w_{ij}^{x}=\frac{\alpha_n}{\max(|p_{i,x}-p_{j,x}|,\text{minDiffLength})}.
$$

Y 方向独立使用 Y 距离。距离下限避免 pin 重合时除零，也限制短距离连接的最大权重。同一实例的两个 pin 会跳过；两个固定端点之间没有待求位置，不产生矩阵贡献。

此处权重来自 pin 数和当前几何距离。当前函数没有读取 Nesterov 阶段的 timing-driven 或拥塞反馈权重。

## 6. 从连接力到稀疏线性方程组

### 6.1 为什么线长近似可以用线性求解器

在某一轮中，极值标记和边权已经固定。以下二次能量可以解释代码中的矩阵及右端项；这是对实现的数学表达：

$$
E_x=\frac12\sum_{(i,j)\in\mathcal E_x}
w_{ij}^{x}\left[(x_i+\delta_i)-(x_j+\delta_j)\right]^2.
$$

其中 `x_i` 是实例中心，`δ_i` 是 pin 相对于实例中心的 X 偏移，`𝓔_x` 为本轮接受的 X 方向 pin 对。固定端点的坐标视为常数。对自由实例中心求导并令其为零，得到：

$$
A_x\mathbf x=\mathbf b_x,\qquad
A_y\mathbf y=\mathbf b_y.
$$

每个矩阵大小为 `N × N`，`N = pbc_->placeInsts().size()`，采用 `Eigen::SparseMatrix<float, Eigen::RowMajor>`。当前实现把所有区域中的实例放入同一个共享系统；各 region 并不分别执行一次 BiCGSTAB。

逆距离权重使二次模型带有线长近似的效果。跨外层迭代，距离、极值和矩阵都会变化，因此一次线性求解只针对本轮固定的近似目标，也没有保证每轮实际 HPWL 都下降。

### 6.2 两个自由实例

令某条 X 方向连接的权重为 `w`，两个 pin 的位置分别为 `x_i + δ_i`、`x_j + δ_j`，对矩阵和右端项的贡献为：

$$
\begin{aligned}
A_{ii}&\mathrel{+}=w,& A_{jj}&\mathrel{+}=w,\\
A_{ij}&\mathrel{+}=-w,& A_{ji}&\mathrel{+}=-w,\\
b_i&\mathrel{+}=-w(\delta_i-\delta_j),&
b_j&\mathrel{+}=w(\delta_i-\delta_j).
\end{aligned}
$$

对角项表示连接强度，负的非对角项表示两个未知中心相互耦合。pin 偏移进入右端项，因此实际求解以 pin 为连接端点。

### 6.3 自由实例连接到固定端点

若实例 `i` 的 pin 偏移为 `δ_i`，另一端 pin 的固定绝对坐标为 `q`，则：

$$
A_{ii}\mathrel{+}=w,\qquad b_i\mathrel{+}=w(q-\delta_i).
$$

固定端点可能来自数据库固定实例、普通模式下的 IO、联合 IO 模式中保留的固定 IO，或内部锁定实例。固定实例无需成为未知量，它们通过右端项确定整个连通分量的位置基准。

### 6.4 内部锁定与数据库固定状态

`Instance::isLocked()` 是 GPL 的内部锁定位，与 `dbPlacementStatus::isFixed()` 分开管理。增量布局可以把数据库状态为 `PLACED` 的实例内部锁定，而这些实例仍属于 `placeInsts()`。

建矩阵时，代码先给内部锁定实例添加单位对角项，并把右端项设为当前中心；在两个可布局实例相连的分支中，再根据双方的锁定位，把锁定端当作固定端处理，双锁定连接不产生贡献。

需要注意，后续“一个可布局实例与一个非可布局端点”的分支没有再次检查锁定位，因此初始单位行可能继续累加连接项。对锁定实例位置保持不变的最终保障还包括：初始化和 `updateCoordi()` 都跳过它们。阅读锁定行为时应同时检查这些环节。

### 6.5 一个可手算的例子

设本轮有两个自由实例中心 `x₁、x₂`，pin 偏移均为零。实例 1 连接位置为 `0` 的固定端，实例 2 连接位置为 `100` 的固定端，两个实例之间也相连。为了说明矩阵装配，假设三条边的本轮权重均为 `1`：

$$
\begin{bmatrix}2&-1\\-1&2\end{bmatrix}
\begin{bmatrix}x_1\\x_2\end{bmatrix}
=\begin{bmatrix}0\\100\end{bmatrix}.
$$

解为 `x₁ = 100/3`、`x₂ = 200/3`。两个固定端与中间连接共同决定位置。下一轮代码会按更新后的 pin 距离重新计算边权，因而这个例子只说明一次固定权重求解。

### 6.6 稀疏装配及开销

实现用两个 `Eigen::Triplet<float>` 列表收集 X/Y 贡献，再用 `setFromTriplets()` 合并重复行列项，形成最终矩阵。每个列表预留一百万个元素的容量，这只是分配策略，并非非零元素数的上限。

虽然 B2B 条件保留的 pin 对数量通常随 `k` 线性增长，当前代码仍通过双重循环检查所有候选 pin 对，因此每轮这一部分的枚举开销仍为 `O(Σ k²)`，求和只包含未被门限跳过的 net。`maxFanout` 能限制大 net 的这部分成本，也会移除这些 net 对初始位置的影响。

## 7. BiCGSTAB 求解与停止条件

[solver.cpp](../src/solver.cpp) 使用：

```cpp
BiCGSTAB<SMatrix, IdentityPreconditioner> solver;
solver.setMaxIterations(maxSolverIter);

solver.compute(placeInstForceMatrixX);
instLocVecX = solver.solveWithGuess(fixedInstForceVecX, instLocVecX);

solver.compute(placeInstForceMatrixY);
instLocVecY = solver.solveWithGuess(fixedInstForceVecY, instLocVecY);
```

BiCGSTAB 是稳定化双共轭梯度法。日志沿用 “Conjugate Gradient” 名称，实际模板类型如上。`IdentityPreconditioner` 表示未做额外预条件变换，不能据此推断矩阵的条件数良好。

`createSparseMatrix()` 每轮都将当前内部实例中心填入 `instLocVecX_/Y_`，然后 `solveWithGuess()` 以这些位置作为初值。第一轮使用位置初始化结果；后续轮次使用前一轮经过整数转换和边界约束的位置。

封装没有显式调用 `setTolerance()`，内层容差沿用 Eigen 默认值。外层则以返回的两个相对残差为依据：

| 情况 | 当前实现的处理 |
| --- | --- |
| Eigen 返回 `Success` | 使用 `solver.error()` |
| Eigen 返回 `NoConvergence` | 仍使用 `solver.error()`，允许应用近似解并继续外层迭代 |
| 其他求解状态 | 对该方向返回 NaN |
| 任一方向残差为 NaN | 报告 `GPL-0325`，在本轮写回前退出循环 |
| 最大残差 `<= 1e-5` 且 `iter >= 5` | 本轮写回后提前结束 |
| 外层达到 `maxIter` | 结束，即使残差尚未满足上述阈值 |

`iter >= 5` 是提前收敛条件的一部分；当 `maxIter < 5` 或发生求解失败时，并不保证执行五轮。求解失败通过警告结束初始阶段，当前函数没有返回成功标志，普通调用链仍可能继续进入后续布局。

残差衡量本轮线性系统的求解精度，不衡量合法性、密度 overflow 或跨轮 HPWL 改善。没有固定锚点的连通分量可能保留整体平移自由度；被过滤后完全孤立的自由实例可能形成零行。源码没有统一加入正则项来消除这些情形，不能假定矩阵总是可逆。

## 8. 坐标回写与几何约束

`updateCoordi()` 对每个未锁定实例执行：

1. 从浮点解向量读取中心坐标，转换为整数 DBU；这是向零截断，不是四舍五入。
2. 将中心限制到 core 的 `[Lx, Ux] × [Ly, Uy]`。
3. 若有 region，将中心继续限制到所有 region boundary 的整体包围盒。
4. 调用 `dbSetCenterLocation()` 同步内部实例、pin 坐标及数据库位置，再用 `dbSetPlaced()` 设置为 `PLACED`。

以上约束位于线性求解之后，不是方程组中的边界条件。实现先限制 core，再限制 region；它没有在此显式计算两者的交集。正常使用时应保证 region 与 core 配置合理。

这里限制的是**内部实例中心**，没有按实例半宽、半高收缩允许范围；region 也只使用整体包围盒。这些操作无法保证实例完整落在合法区域、避开障碍、对齐 row/site，或消除重叠。内部几何还可能受 padding 和面积调整影响，理解数据库坐标时应继续查看 [Instance 的坐标方法](../src/placerBase.cpp)。

还有一个影响日志解读的时序细节：残差来自本轮刚完成的求解，而 HPWL 在 `updateCoordi()` **之前**调用 `pbc_->getHpwl()` 取得，反映本轮求解前的内部位置。最后一轮写回后，初始布局循环不会额外打印一次更新后的 HPWL。该 HPWL 按共享模型中的网络统计，也不等于仅对本轮通过 fanout/IO 过滤的网络计算线长。

## 9. 使用与定位问题

在已经读入技术、网表、floorplan 和普通模式所需的 IO 位置后，可以仅运行初始布局：

```tcl
global_placement \
    -skip_nesterov_place \
    -initial_place_max_iter 20 \
    -initial_place_max_fanout 200
write_def initial_place.def
```

若要观察居中起点的效果，可加入 `-force_center_initial_place`。输出 DEF 可能包含重叠实例，应作为阶段结果分析。Python 直接调用初始阶段的现有示例见 [simple06.py](../test/simple06.py)。

两个容易混淆的选项需要沿绑定层理解：

- `-skip_initial_place` 在 `getOptions()` 中把最大外层迭代数设为 `0`，Tcl 仍调用 `doInitialPlace()`，内部模型和起始位置仍会初始化。解析顺序中，显式的 `-initial_place_max_iter` 位于该 flag 之后，同时传入时会覆盖这个 `0`。
- `-skip_io` 调用 `PlaceOptions::skipIo()`，既排除 IO，还把初始布局迭代数设为 `0`，并关闭时序及拥塞驱动模式。它与 `-place_ios` 不能同时使用；后者的可移动 IO 优化交给后续 Nesterov 阶段。

诊断时可以按现象回到对应环节：

| 现象 | 优先检查 |
| --- | --- |
| 已放置实例重新回到中心 | group/region 分支、`forceCenterInitialPlace`、内部锁定位 |
| 大 net 没有影响初始位置 | 原始 pin 数是否达到 `maxFanout` |
| 联合 IO 模式下单元没有被某个端口吸引 | 该 BTerm 是否被视为可移动 IO |
| 线性残差很小但重叠严重 | 本阶段没有密度目标，检查后续 Nesterov 阶段 |
| HPWL 日志与本轮输出坐标不一致 | 日志取值早于本轮坐标回写，统计网络范围也不同 |
| 求解报警或残差持续较大 | 固定锚点、孤立实例、被过滤连接、内层迭代上限及矩阵数值状况 |
| region 中的点落在 boundary 之外 | 是否使用了多个 boundary 的整体包围盒 |

## 10. 源码阅读索引

| 文件 | 建议关注的符号 |
| --- | --- |
| [Replace.h](../include/gpl/Replace.h) | `PlaceOptions`、`Replace::doInitialPlace`、缓存对象成员 |
| [replace.tcl](../src/replace.tcl) | `global_placement` 的阶段调度、选项互斥及 reset |
| [replace.i](../src/replace.i) | `getOptions`、`placementThreads`、`replace_initial_place_cmd` |
| [replace.cpp](../src/replace.cpp) | `doInitialPlace`、`doPlace`、`doIncrementalPlace`、`PlaceOptions::skipIo` |
| [initialPlace.h](../src/initialPlace.h) | 参数子集、位置向量及稀疏矩阵成员 |
| [initialPlace.cpp](../src/initialPlace.cpp) | 起点、极值 pin、矩阵装配、主循环及坐标回写 |
| [solver.cpp](../src/solver.cpp)、[solver.h](../src/solver.h) | BiCGSTAB 类型、初值、求解状态与残差 |
| [placerBase.cpp](../src/placerBase.cpp)、[placerBase.h](../src/placerBase.h) | 实例分类、内部锁定、pin 偏移、数据库同步及 HPWL |

模块背景见 [GPL 总览](gpl-overview.md)，构建与回归测试入口见 [开发者入门](GlobalPlacementOnboarding.md)。
