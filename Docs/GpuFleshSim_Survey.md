# GPU 肉模拟：开源方案对比与 RDG 里的肉-肉交互选型

调研开源社区的体积软体（"肉"）模拟方案，按「在本插件的 RDG compute 管线里实现肉与肉之间的交互」这个目标做对比和选型。姊妹篇：[`GpuClothSim_Plan.md`](../Source/ComputeShaderGenerator/Public/CSClothSim.h)（XPBD 布料，已落地）、[`GpuRigidSettle_Plan.md`](GpuRigidSettle_Plan.md)（粒子簇沉降，计划）。

**状态（2026-11-15）**：调研与选型稿。P0、P1 的一部分、P3 的一部分（人体分层、局部模拟、抓手）已有原型（只有点-三角接触、宽相是哈希格），实现、测试与实测见 [`GpuFleshSim_Impl.md`](GpuFleshSim_Impl.md)。外部项目的数字来自论文表格、官方文档或源码，出处见「来源」；标「估算」的是按这些数字和本插件布料的实测推出来的，没有跑过。

## 结论

- **肉模拟是两件事**：体（四面体弹性）和接触（肉碰肉、肉碰自己）。前者各家大同小异，难点和差异几乎都在后者。
- **社区在 2024–2026 收敛到同一条路：VBD 求解 + 表面「顶点-三角 / 边-边」接触 + 无穿透截断**。Houdini 21 的 Otis 肌肉 / 组织求解器官方写明建在 VBD 上；NVIDIA 的 Newton（Apache-2.0）`SolverVBD` 已带四面体 stable Neo-Hookean、自接触、保守位移上界与 planar 截断；引擎自带的 Chaos Flesh 也是逐节点 3×3 牛顿的 Gauss-Seidel（同一族），只是跑在 CPU、接触做得很简单。
- **推荐：在 RDG 里自写 VBD 求解核 + 全局接触域**。所有肉体进同一个粒子域，跨物体接触按自接触处理，加物体不加派发；接触能照 Newton 的「二次惩罚 + log barrier」；截断先用各向同性上界（并进求解 kernel，零额外派发），出现锁死再换 Planar-DAT；已经穿进去的顶点用 PhysX 的「顶点-四面体 + 最近外露面」救回。
- **解的是整块体积，不是表面**：每个顶点（含内部）都累加周围所有四面体的弹性能，只有接触在表面做。肌肉、脂肪、皮肤靠材料分区 + 纤维激活 + 层间滑动来表现，见「形态」与 [`GpuFleshSim_HumanLayers.md`](GpuFleshSim_HumanLayers.md)。
- **实时预算的关键是局部解算和迭代数**：每个角色只解算常醒的胸部、按运动唤醒的腹臀，以及接触点周围一块，其余跟动画走。真正的瓶颈是每帧能付得起的迭代次数，见「体量」「单角色局部解算」「收敛加速」三节。
- **不选「XPBD 复用布料求解器」的主因是上色**：四面体约束上色的颜色数 ≥ 单顶点相邻四面体数（按 VBD 论文表 1 的网格算，均值 4T/V 已是 11–15，最大值更高），VBD 按顶点上色只要 8 色；Jacobi 在本插件已实测收敛不够（布料 P0 门过不去）。另外 XPBD 里动态出现的接触约束要么每帧重上色、要么走原子累加，VBD 直接把接触项加进该顶点的 3×3 Hessian。
- **代价在三处**：派发数（颜色 × 迭代 × substep，估算与布料同量级，约 130 / 帧）、碰撞检测（DAT 实测占整步 63.5%）、现有 LBVH 重建用 bitonic 排序（2^15 个元素就是 120 次派发）——只在 setup 建，之后每次检测只 refit。
- **定位不同、不做实时主力的**：IPC 系（libuipc / GIPC）保证无穿透但是全局牛顿 + PCG，留作离线真值；PB-MPM 的网格接触天然但发黏、细节受格子限制，只适合肉块堆；Jolt 的软体不和软体碰；Chaos Flesh 跑在 CPU，可当离线参照或给 ML Deformer 出训练数据。

## 问题拆解：肉-肉交互要回答的五件事

| 子问题 | 例子 | 不处理会怎样 |
| --- | --- | --- |
| 谁和谁近（检测） | 两个角色抱在一起；肉块落进肉堆 | 漏检就直接穿 |
| 怎么推开（响应） | 法向推开 + 摩擦（肉贴肉不该像冰面） | 抖、黏、滑 |
| 已经穿进去了怎么办 | 骨骼把两块肉硬压进去、瞬移、生成时就重叠 | 截断类方案只保证「不新增穿透」，旧的穿透永远出不来 |
| rest 时就贴着的地方 | 腋下、大腿内侧、肚子褶 | 一开局就互相顶开、鼓包 |
| 自接触与跨物体是不是一条路 | 大腿碰肚子 vs 两个人相撞 | 两套代码、两套参数 |

## 开源方案盘点

| 项目 | 许可 | 平台 | 体（求解器） | 肉-肉接触 |
| --- | --- | --- | --- | --- |
| Chaos Flesh（引擎 5.7.4） | UE EULA（源码可读） | CPU | 逐节点 3×3 牛顿 GS + SOR（ω = 1.6），节点上色 | 表面顶点 spatial hash 找别的组件的最近三角，已在面后（`Phi < 0`）才挂零长弹簧；另有粒子球排斥 |
| VBD 论文 + Gaia | Apache-2.0 | CUDA（论文的碰撞检测在 CPU Embree） | 逐顶点一步牛顿，顶点上色，Chebyshev | 二次惩罚 ½k_c·d²；VT 用 DCD / CCD，EE 只 CCD；IPC 式摩擦；论文自承不保证无穿透 |
| Newton `SolverVBD` | Apache-2.0 | Warp → CUDA | VBD；四面体 stable Neo-Hookean；刚体走 AVBD | 全部三角一棵 BVH、全部边一棵；VT + EE；n 环过滤 + rest 距离豁免；二次 + log barrier；保守上界 + planar 截断 |
| OGC（Chen 2025） | 论文（上界的实现见 Newton） | GPU | — | 面沿法向偏移成体积代理，接触力恒正交；逐顶点位移上界替代 CCD |
| DAT（Chen 2026-04 预印本） | 论文（planar 截断的实现见 Newton） | GPU | — | 每对接触一个分隔平面，只截朝对面的分量；同时防四面体翻转 |
| AVBD（Giles 2025） | demo 开源 | CPU demo；Newton 刚体 | VBD + 增广拉格朗日硬约束 | 接触可做成硬约束 |
| PhysX 5 deformable volume | BSD-3（2025-04 起含 GPU 源码） | CUDA | FEM，模拟网格 / 碰撞网格可分开 | 顶点 × 对方四面体 BV32；点在四面体内就推到最近外露面 |
| libuipc / GIPC | Apache-2.0 | CUDA | 牛顿 + PCG，IPC barrier | 全局 CCD + barrier，保证无穿透 |
| PB-MPM（EA SEED） | BSD-3 | WebGPU（第三方称公开版只有 2D） | 位置式 MPM | 背景网格自动接触 |
| Jolt | MIT | CPU | XPBD 软体 | 只和刚体碰，不支持软-软 |
| MuJoCo flex / MJWarp | Apache-2.0 | CPU / Warp | flex 单元（含 trilinear / quadratic 低自由度模式） | 有 flex 之间的碰撞，文档细节少 |
| Ten Minute Physics | 仓库无许可证 | JS | XPBD 四面体（边 + 体积约束） | 只有地面 |
| Otis（Houdini 21，闭源）/ Houdini-VBD（MIT） | — / MIT | GPU / OpenCL | Otis 官方写明建在 VBD 上；社区移植 WIP | Otis：脂肪层与肌肉、骨头碰撞滑动；社区移植的碰撞作者自己说还没做对 |

逐项要点（只记对本插件有用的）：

- **Chaos Flesh**（`Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/Deformable/`）：`FGaussSeidelMainConstraint` 给每个粒子收集静态（四面体）、动态、瞬态（碰撞）三类入射单元的残差与 3×3 Hessian，用余子式求逆走一步，病态时先缩放；碰撞约束每步新出现就 `InitTransientColor` 重新上色——CPU 上做得起，GPU 上做不起。接触在 `GaussSeidelWeakConstraints.h` 的 `CollisionDetectionSpatialHash`：查搜索半径一半以内的最近三角，`Phi < 0` 才建约束，只认「已经穿过表面」的，半径外的深穿透看不见，也没有边-边。值得搬的是能量函数（corotated、Neo-Hookean、肌肉激活）和嵌入写回（`Engine/Plugins/Experimental/ChaosFlesh/Shaders/Private/DIFleshDeformer.ush`）。
- **VBD**（Chen 2024）：接触不重新上色，同色的接触对之间实际是 Jacobi（新位置写另一份 buffer、每色结束拷回；论文 Fig. 9 与全量重上色对比差别很小）；不做 PSD 投影，`|det H| ≤ ε` 的顶点本轮跳过；Chebyshev 对已碰撞的顶点在本步内关闭。论文表 1（RTX 4090）：octopus 堆叠 15.6K 顶点 / 60K 四面体 / 8 色 / 10 次迭代 / h = 1/300，1.1 ms/步；squishy ball 230K / 700K / 8 色 / 120 次迭代 / h = 1/120，15 ms/步。
- **Newton**（`newton/_src/solvers/vbd/particle_vbd_kernels.py`、`newton/_src/geometry/tri_mesh_collision.py`）：最接近我们要写的东西，HLSL 可以逐 kernel 对照移植。接触能在 `[r/2, r]` 是二次惩罚、`r/2` 以下切到 log barrier，摩擦是平滑 Coulomb；保守上界 = `relaxation × min(查询半径, 顶点到最近三角, 相邻三角到最近顶点, 相邻边到最近边)`，钳的是「自上次检测以来的累计位移」，`particle_conservative_bound_relaxation` 默认 0.85。弹性项按邻接表 gather，自接触力却是 `wp.atomic_add`——HLSL 没有通用的 float 原子加，这里要改成 gather（见「确定性」）。接触槽固定、不扩容，默认每顶点 32、每边 64。
- **OGC / DAT**：OGC 的上界是各向同性的（每个顶点一个球），DAT 实测它在密集接触里会锁死或像阻尼（200 层布直接失败）。Planar-DAT 改成「每对接触一个平面、只截朝平面的分量」，位移保留率均值是各向同性的 2.22 倍、全局 CCD 截断的 265 倍。DAT 表 1（RTX PRO 6000）：碎肉机 15K 顶点 / 60K 四面体、h = 1/600、10 次迭代，1.1 ms/步；碰撞检测占整步 63.5%；实现里每 5 次迭代检测一次。
- **PhysX**（`physx/source/gpunarrowphase/src/CUDA/softbodySoftbodyMidPhase.cu`）：A 的每个表面顶点一个 warp 遍历 B 的四面体 BV32 树，`closestPtTetrahedron` 只看外露面；点在四面体内时法线翻向外、分离量取负；每顶点每方向至多一条接触。这正是「已经穿进去怎么办」的现成答案。
- **Otis**：SideFX 文档写明「The Otis Solver is built on top of the Vertex Block Descent (VBD) architecture」，建议起步参数是 24 fps 下 40 substep × 10 次迭代。Houdini-VBD 的作者则报告 VBD 并不比 Vellum 快、Neo-Hookean 常退化、Hessian 求逆会随机爆——这是 VBD 的工程坑，P0 就要防。

## 对比一：求解核

| 维度 | XPBD 四面体（复用布料） | VBD | 牛顿 + PCG（IPC） | PB-MPM | 粒子簇形状匹配 |
| --- | --- | --- | --- | --- | --- |
| 并行形态 | 约束上色（颜色数 ≥ 单顶点相邻四面体数）或 Jacobi | 顶点上色，四面体网格 8 色 | 全局线性解，SpMV + 归约 | P2G 散射（原子加）+ G2P | 每簇一线程 |
| 收敛 / 刚度 | 刚度随迭代数走；本插件 Jacobi 实测不收敛 | 每顶点牛顿步；高刚度比变慢（AVBD 补） | 最准 | 软体可以 | 非物理 |
| 接触怎么进去 | 动态约束：重上色或原子累加 | 加进该顶点的 3×3 Hessian，不重上色 | barrier 进全局 Hessian | 网格自动 | 粒子对推开 |
| 肉的近不可压 | 体积约束可以设成硬的 | λ 越大越要多迭代 | 好 | 一般 | 无 |
| Houdini 对照 | Vellum Solid | Otis | — | MPM Solver | — |
| 本插件复用 | Predict / 钉组 / 上色器 / 写回都能用 | Predict / 钉组 / 写回能用，求解 kernel 与上色新写 | 几乎全新 | 全新 | 沉降计划的 hash 与 ShapeMatch |

小结：VBD 的颜色少、接触不必重上色、和 Houdini 现行的肉工具同源；XPBD 只在「最快出一个能挤的原型」上占优。

## 对比二：接触做法

| 做法 | 代表 | 无穿透保证 | 已穿透的能救回 | 薄处 / 边-边 | RDG 派发增量（估算） |
| --- | --- | --- | --- | --- | --- |
| 表面粒子球 | Chaos 球排斥、沉降计划 | 无 | 否，穿过去就没了 | 球缝漏 | hash 3–4 |
| 顶点-三角弹簧（只认已穿过） | Chaos Flesh | 无 | 只在搜索半径内 | 无 EE | hash 3–4 + 重上色 |
| VT + EE 惩罚，DCD / CCD | VBD 论文 | 无 | 靠 CCD 不让发生 | 好 | 检测约 9 |
| + 各向同性上界 | OGC、Newton | 有（起始须无穿透） | 否 | 好；密集时锁死 | 检测约 9，截断 0 |
| + Planar-DAT | DAT、Newton | 有，并防翻转 | 否 | 好 | 再加每色 1–2 |
| 顶点-四面体，推到最近外露面 | PhysX | 无 | **能** | 受四面体分辨率限制 | 四面体 BVH / hash 2–3 |
| IPC：barrier + CCD 线搜索 | libuipc / GIPC | 有 | 不允许发生 | 好 | 全局求解，最多 |
| 背景网格 | PB-MPM | — | 自动，但发黏 | 差 | 整条管线不同 |

小结：主路径用「VT + EE + 截断」，救回用「顶点-四面体」。两者不冲突：DAT 管「不新增穿透」，PhysX 那一套管「已有穿透怎么出来」，各自只解决一半。

## 推荐方案：VBD + 全局接触域

按目标场景分：

- 角色身上的肉、肉贴肉要滑、互相挤压 → **VBD + VT/EE + 截断 + 救回**（本节其余部分）。
- 只要一堆肉块挤一挤、先看效果 → XPBD 四面体（Macklin 2021 的两条约束）+ 表面粒子球（沉降计划的 hash）。一两周能出，但颜色数多、球缝漏、深穿透无解，换到角色肉上这些都会回来。
- 过场、电影级、可以离线 → Chaos Flesh 或 libuipc 离线跑，烘 GeometryCache 或训练 ML Deformer；运行时不再有新的接触。

### 形态

- **一个求解宿主拥有全局域**：布料是「每个组件自持 GPU 状态、自建一张图」，实例之间互相看不见；肉-肉交互要求所有肉体的粒子、四面体、表面三角拼进同一套 buffer（沉降计划「多实例批处理」的形态），肉体组件只登记。跨物体接触 = 自接触，加物体不加派发。
- **体（整块体积，不只是表面）**：VBD 解的是整块四面体体积。
  - 每个顶点（包括内部顶点）都把周围所有四面体的弹性能累加进自己的 3×3 牛顿步。
  - 只有接触（VT / EE、截断）在表面做；DAT 还防内部四面体翻转。
  - 渲染表面嵌在外层四面体里。
  - 本构起步用 stable Neo-Hookean（Smith 2018，Newton 同款）+ Rayleigh 阻尼。
  - 骨头上的点做运动学点（InvMass = 0），或者给每个点一根到蒙皮目标的弹簧（进 3×3 Hessian，比硬钉更不容易把肉硬压穿）。
- **体内分层（肌肉 / 脂肪 / 皮肤）**：均匀材料表现不出肌肉和肥肉，还缺四样，设计与数据见 [`GpuFleshSim_HumanLayers.md`](GpuFleshSim_HumanLayers.md)：
  - **材料分区**：每四面体一个层号，kernel 查 (μ, λ, 阻尼, 密度) 表。
  - **肌肉纤维与激活**：照搬 Chaos Flesh（`MuscleActivationConstraints.h`，以及 `XPBDCorotatedConstraints.h:409` 的 `ModifyDmInverseFromMuscleLength`）。
    - 每个肌肉四面体存纤维方向矩阵 `FiberDir`。
    - 激活 a 换算成 `r = 1 − a·(1 − FiberLengthRatioAtMaxActivation)`，然后 `DmInv' = FiberDir·diag(1/r, r^(c/2), r^(c/2))·FiberDirᵀ·DmInv`，其中 `c = ContractionVolumeScale`（c = 1 时体积不变）。
    - 效果：rest 沿纤维缩到 r 倍、横向放大 r^(−c/2) 倍，即缩短并鼓起。另有 `InflationVolumeScale` 可以单独放大横截面。
    - 激活来自起止点距离比（`UpdateLengthBasedMuscleActivation`，可配曲线）或动画曲线。
    - 在 VBD 里就是每帧改 Dm⁻¹（或在 kernel 里现算），几乎不加开销。
  - **层间滑动**：肌肉、脂肪两套四面体，界面用 setup 时配好点对的「法向贴住、切向放开」滑动附着。不走一般接触检测，否则整个界面常年处在密集接触。不需要滑动就用一套共形网格 + 材料号。
  - **皮肤**：最外一层更硬，或表面膜能量。
- **接触**：表面 VT + EE；能量照 Newton（`[r/2, r]` 二次、`r/2` 以下 log barrier），平滑 Coulomb 摩擦；2 环拓扑过滤 + setup 时的 rest 距离豁免（腋下、腿缝）。
- **截断**：P1 各向同性上界——每个顶点在求解 kernel 里自己把累计位移钳到上界，不加派发；P2 换 Planar-DAT。
- **救回**：每次检测顺带做「表面顶点 × 别人的四面体」，命中的顶点本轮不截断、改为沿最近外露面法线的惩罚推出，出来以后回到常规接触。

### 数据：FCSFleshGpuState（示例）

```cpp
// 粒子域（N = 全部肉体的四面体顶点数之和，setup 时按颜色重排，同色连续）
Positions          // float4 × N：xyz 当前位置，w = InvMass（0 = 运动学点）
PrevPositions      // float4 × N：上一 substep 末；速度 = (x - xPrev) / h
InertiaTargets     // float4 × N：y = x + v·h + a·h²，VBD 惯性项的目标
DetectPositions    // float4 × N：上次碰撞检测时的位置，截断按此后的累计位移算
ContactSnapshot    // float4 × N：本次迭代开始时的位置，接触对的另一侧从这里读
TruncBound         // float  × N：P1 各向同性上界；P2 换成 uint 位存的 t（atomic-min）

// 拓扑域（setup 上传，运行期只读）
Tets               // uint4  × T：全局粒子号
TetRest            // float4 × 3T：Dm⁻¹ 三行，w 存 rest 体积
VertexTetAdj       // CSR：顶点 → (四面体号 << 2 | 本顶点在四面体里的序号)
ColorRanges        // 每色的 [Offset, Count)
SurfTris           // uint4  × F：表面三角的三个粒子号 + 所属肉体号
SurfEdges          // uint2  × E：表面唯一边
VertexTriAdj       // CSR：顶点 → 相邻表面三角（三角侧接触的 gather 用）
VertexEdgeAdj      // CSR：顶点 → 相邻表面边
ContactFilter      // CSR：n 环 + rest 豁免的 (顶点, 三角) 与 (边, 边) 对

// 接触域（每次检测重写）
VTList             // uint  × 16N：顶点侧的三角号，溢出另计数
TVList             // uint  × 16F：三角侧的顶点号
EEList             // uint  × 32E：边-边
MinDist            // uint  × (N + F + E)：上界用的最近距离，float 位 + InterlockedMin
InsideHits         // uint4 × N：救回用 (对方四面体, 外露面, 深度位, 有效位)
```

C++ / HLSL 共用的常量新开 `CSFleshLayout.ush`，理由同 `CSClothLayout.ush`：不碰 `CSGpuSharedLayout.ush`，否则全工程材质 shader 重编。

### Pass 序

```text
setup（一次，可阻塞）：
  四面体网格（离线 TetWild / Houdini）→ 合并进全局域 → 顶点贪心上色、按色重排
  → 表面三角 / 边 → 2 环过滤 + rest 豁免 → 三角 LBVH 与边 LBVH 建树（rest 姿态）→ 上传

每帧（一张 FRDGBuilder 图）：
for s in 0..Substeps:
  PredictCS            # 1 线程/顶点：惯性目标 y + 自适应初值；运动学点按骨骼变换插值
  if s % DetectEvery == 0:
    GatherSoupCS       # 1 线程/三角 + 1 线程/边：从粒子位置写两份三角汤（边写成退化三角 a, b, b）
    Refit ×2           # 复用 LBVH 的 RefitAtomic + Finalize，三角树与边树各一遍
    DetectVTCS         # 1 线程/表面顶点：写 VTList / TVList / MinDist；顺带救回的顶点-四面体
    DetectEECS         # 1 线程/边：写 EEList / MinDist
    BoundsCS           # 1 线程/顶点：P1 上界；DetectPositions = x
  for it in 0..Iterations:
    SnapshotCS         # ContactSnapshot = Positions
    for c in Colors:
      SolveVertexCS    # 1 线程/本色顶点：Σ四面体 + Σ接触 + 惯性 → 3×3 → Δx → 截断 → 写回
  UpdateVelocityCS     # 速度、摩擦用的滞后量
EmbedBackCS            # 渲染顶点 = 所在四面体的重心插值（DIFleshDeformer.ush 同一做法）
AccumulateNormalsCS / FinalizeNormalsCS   # 布料的原样复用
```

### 派发数（估算）

```text
每帧 ≈ Substeps × (2 + Iterations × (1 + Colors)) + ceil(Substeps / DetectEvery) × 9 + 3
Substeps 4、Iterations 3、Colors 8、DetectEvery 2：4 × 29 + 2 × 9 + 3 = 137
```

- 与布料默认的约 130 / 帧同量级；布料 32761 粒子那条用例录制到 GPU 空闲是 0.6–0.9 ms / 帧，可以当这个量级的参照。
- P2 的 Planar-DAT 每色再加 1–2 个 pass，同参数下到 230–330。
- LBVH 重建不进每帧：bitonic 排序是 log₂N·(log₂N + 1)/2 次派发（2^15 个元素 120 次），只在 setup、瞬移或检测到树质量变差时做。

### 确定性

- 弹性项按 `VertexTetAdj` gather，天然确定。
- 接触项也走 gather：顶点 v 的接触力 = `VTList[v]` 里它作为「点」的那些 + 它相邻三角在 `TVList` 里的那些 + 它相邻边在 `EEList` 里的那些。表项由检测 kernel 原子分配槽位、顺序不定，求和前在寄存器里按图元号排序（≤ 16 / 32 项），结果就与调度无关。
- 接触对的另一侧读 `ContactSnapshot`：同色的接触对不再相互竞争。代价是接触耦合从「同色内 Jacobi」（VBD 论文）变成「迭代内 Jacobi」。
- 最近距离和 P2 的 t 用非负 float 位的 `InterlockedMin`，min 与顺序无关。
- 这样布料的验收传统（默认模式与 `r.RDG.ImmediateMode=1` 逐位相同）可以原样保留。

### 与现有基建的映射

| 需要 | 现成 | 改动 |
| --- | --- | --- |
| 预测、钉组、瞬移 | `CSClothSim.usf` 的 `PredictCS`、`PinGroups` | 钉组换成骨骼索引；加惯性目标与自适应初值 |
| 上色 | `CSClothSetup::BuildFromSnapshot` 的贪心上色 | 从约束上色改成顶点上色，按色重排粒子 |
| 宽相 | `AddTriangleLBVHBuildPasses`（Morton + bitonic + `RefitAtomic` + `Finalize`） | 拆出独立的 refit 入口；输入改成「粒子位置 + 索引三角」或每次先写三角汤 |
| 法线 | `AccumulateNormalsCS` / `FinalizeNormalsCS` | 按表面三角直接复用 |
| 写回 | `SkinBackCS` + `FCSMeshRenderThreadEdit` | 粒子映射换成四面体重心插值 |
| 内外判定 | `AddFastWindingMultipolePasses` | 不建议每帧用：multipole 合并是 64 次 ping-pong 派发，变形后要整棵重建 |
| 显存预检 | `CSGpuMemoryBudget` | 复用 |
| analytic 碰撞体 | `CollideCS` 的球 / 胶囊 / 平面 | 复用（骨头用胶囊），改成进 3×3 Hessian 的惩罚项 |

## 体量（估算）

本机 RTX 4080 16 GB（`nvidia-smi` 确认）。下面全部是按论文表格和本插件布料实测推的，没有跑过。

原型实测（[`GpuFleshSim_Impl.md`](GpuFleshSim_Impl.md)「实测：耗时」）：不接触时对得上（3120 粒子 1.6 ms / 帧）；密集接触时高一个数量级（同一堆肉 8.7 ms / 帧）。检测和接触求解里每个线程的串行依赖读太长，是延迟受限。

### 校准数据

- **布料实测**：`LargeClothStable`（32761 粒子，每帧约 131 个 pass）录制到 GPU 空闲 0.6–0.9 ms，折合每个 pass 约 5–7 µs（含 CPU 录制）。
- **VBD 论文表 1（RTX 4090）**：
  - 小网格只看派发数：2K 顶点的茶壶 26 µs / 迭代，15K 的犰狳 33 µs / 迭代。
  - 大网格看吞吐：230K 顶点 / 700K 四面体 125 µs / 迭代，约 0.54 ns / 顶点 / 迭代。4080 按 4090 的 0.6–0.7 倍吞吐折算，约 0.8 ns。
- **DAT 碎肉机**（15K / 60K，密集接触 + 截断）：110 µs / 迭代，约同体量无接触时的 3 倍。

### 估算模型

```text
每帧 ≈ S × I × max(C × 6 µs, N × 0.8 ns) + 其余约 0.2 ms     # S substep，I 迭代，C 颜色，N 顶点
两段交界约在 N = 6 万：以下派发延迟主导，以上吞吐主导
```

S = 4、I = 3、C = 8 时：

| 顶点数（约合四面体） | 接触稀疏 | 接触密集 | 备注 |
| --- | --- | --- | --- |
| ≤ 5 万（≈ 18 万） | 0.8–1.0 ms | 1.5–2 ms | |
| 10 万 | 1.2–2 ms | 2–3.5 ms | |
| 25 万 | 2.5–5 ms | 4–8 ms | |
| 100 万 | 10–20 ms | 20–40 ms | 离线 |

表里的上限按论文的 CUDA 实现折算，HLSL 第一版慢 1.5–2 倍属正常。

### 显存

约 0.7 KB / 顶点，100 万顶点约 0.7 GB，不是瓶颈。

### 换算成人

人体约 65 L，正四面体体积 ≈ 0.118·h³，四面体数 ≈ 65 L ÷ (0.118·h³)：

| 边长 h | 四面体 | 顶点 |
| --- | --- | --- |
| 3 cm | ≈ 2 万 | ≈ 6 千 |
| 2 cm | ≈ 7 万 | ≈ 2 万 |
| 1.5 cm | ≈ 16 万 | ≈ 4.7 万 |
| 1 cm | ≈ 55 万 | ≈ 16 万 |

- 皮下脂肪 1–3 cm，要两层四面体才分得开脂肪和肌肉，所以表层约 1 cm，向内渐粗。
- BodyParts3D 这个人偏瘦（中位数 7.3 mm，见 [`GpuFleshSim_HumanLayers.md`](GpuFleshSim_HumanLayers.md)），只有脂肪多的部位值得这么细。

### 真正卡的是迭代数

- Otis 建议 24 fps 下 40 substep × 10 迭代，也就是每帧 400 次迭代，1 万顶点也要约 22 ms。
- 实时只供得起每帧 10–16 次迭代。
- 多角色时全部进一个域：5 万顶点以内，10 个角色和 1 个角色差不多（这一段是派发延迟主导）。

## 单角色局部解算

在 P3 的基础上扩充：一个角色身上大部分肉跟动画走，只解算该晃的地方。

### 底层是动画

- 全身四面体顶点带骨骼权重，每帧蒙皮出动画目标（1 个 pass）。不解算的顶点就等于目标，渲染照常嵌入。
- 解算的顶点加一根「拉回目标」的弹簧（3×3 Hessian 加 k·I），刚度逐顶点画权重图。
  - 这和 Chaos Cloth 的 `MaxDistance` / `AnimDriveStiffness` 同一个做法（`Engine/Plugins/ChaosCloth/Source/ChaosCloth/Private/ChaosCloth/ChaosWeightMapTarget.h`）。
  - `MaxDistance = 0` 的顶点就是纯动画，不进求解。
- 肌肉鼓起放在这一层：用纠正形变或 ML Deformer，可以离线用完整分层模拟（HumanLayers 的激活模型）烘出来。实时解算主要负责脂肪的晃动和接触。

### 区域与预算

| 区域 | 状态 | 说明 |
| --- | --- | --- |
| 胸部 | 常醒 | 0.7–1 cm、迭代预算最高；静止且偏离小时可以睡 |
| 腹部、臀部、大腿内侧 | 按运动醒 | 骨骼加速度超阈值或有接触时醒 |
| 上臂、小腿、背部等肌肉为主的部位 | 睡（纯动画） | 只醒接触点周围一块 |
| 头、手、脚 | 永不解算 | |

区域可以手画，也可以按解剖模型的脂肪厚度自动分（BodyParts3D 的厚度图见 HumanLayers）。

### 活跃集

活跃集由三部分合成：
- 常醒区；
- 接触唤醒块：每帧收集几十个接触点，一个 pass 算每个顶点到最近接触点的距离，小于 R 的进活跃集；
- 外圈 2–3 圈过渡带：拉回刚度在这里渐变，防止交界处出折痕。

醒睡规则：
- 不活跃的表面照样参与碰撞，当作跟着动画走的障碍物。例如手臂压胸时，只有胸变形。
- 提前唤醒：余量取「相对速度 × 帧时间」。醒来时位置和速度都取动画。
- 入睡前先让偏离衰减到 0，再冻结。

### 区域迭代数不同，但不增加 pass

- 子步全身一致，迭代数按区域不同。
- 每帧压缩一次活跃列表，每种颜色内按预算降序排。第 k 次迭代间接派发「预算 > k」的那段前缀，所以 pass 数只由预算最高的区域决定。
- 压缩要用前缀和，结果才确定。现有的 `SparseTileDispatchHelper` 是原子追加（`SparseTileDispatch.ush:90` 的 `InterlockedAdd`，顺序不定），只照搬它的间接派发参数写法。
- VBD 的局部更新本身是合法的：不更新的顶点当固定边界。

### 单角色耗时（估算）

- 全身都睡：约 0.02 ms。
- 只有胸部醒（约 1 万顶点，4 substep × 4 迭代）：约 170 个 pass，0.9–1.2 ms。这一段是延迟主导，GPU 大部分空着。
- 改成每次迭代一个派发、把胸部切成几十块、每块占一个线程组、组内跑完全部颜色：约 0.4–0.6 ms（未验证）。
- 被压的一块手臂基本不增加耗时。
- 可以试 async compute，和渲染重叠。

## 收敛加速

### 并行跑多个抖动副本再取平均：不行

- 迭代误差是没收敛完的系统偏差（低频模态），不是随机噪声，平均消不掉。线性迭代时，从几个初值各跑一遍再平均，等于从平均初值跑一遍。
- 副本走同一批派发，pass 数不变，算力却是 K 倍。
- 接触和动量上，平均出来的状态不合法：两个都不穿透的状态，平均后可能穿透。

### 有效的「用显存 / 空闲算力换迭代」

按收益从高到低：

1. **好的初值**（收益最大）：用蒙皮 + 纠正形变 + 上一帧的偏离作预测。胸部无接触时可以用降阶模态模型（几十个模态，显存几 MB），有接触再切回全 VBD。
2. **Chebyshev**（VBD 论文自带，多一份位置 buffer）：并进每次迭代开头的 `SnapshotCS`，零额外 pass；碰撞顶点在本步内关闭（论文做法）。AVBD 作者认为它有时不稳，要留开关。
3. **每次迭代交换颜色顺序**（正序 / 倒序）：零成本，消除 Gauss-Seidel 的顺序偏差。这和 CSSW 求解器往 +X+Y 漂是同一类问题（更新次序带来的系统偏差）；「平均」真正起作用的是这种形式。
4. **每个派发里多做事**：每个顶点一次访问做 2–3 步局部牛顿，或者线程组内对一小块做几轮内层扫描。延迟主导时，这是加工作而不加 pass。
5. **其他**：
   - 多重网格粗层：治整体下垂、体积这类低频误差，但每层都要加 pass；
   - Anderson 加速：存 m 份历史，要全局归约，每次迭代多 2–3 个 pass，适合准静态；
   - JGS2：用预计算换收敛，论文称 50–100 倍，没有公开代码。

### 验收

P0 里逐项开关对比：固定迭代数下，和 100 次迭代的参考解比位移误差。

## 阶段计划

| 阶段 | 内容 | 验收门 |
| --- | --- | --- |
| P0 | 单个肉块：四面体导入、顶点上色、VBD Neo-Hookean、analytic 地面、嵌入写回 | 零重力 rest 恒等；落地不炸、无 NaN；挤压后松开体积回到 rest ±1%；`r.RDG.ImmediateMode=1` 逐位相同 |
| P1 | 全局域 + LBVH refit + VT / EE 接触 + 各向同性上界 | 两球对撞、十个肉块落箱成堆：全程表面三角两两不相交（GPU 三角-三角相交计数 = 0）；派发数与 GPU 时间进表 |
| P2 | Planar-DAT + 顶点-四面体救回 | 起始重叠 30% 的两块能分开；密集叠压时的位移保留率与 P1 对比；无翻转四面体 |
| P3 | 角色肉：单角色局部解算（动画目标 + 拉回弹簧、区域醒睡、按预算间接派发，见「单角色局部解算」）、rest 豁免、自接触；骨 / 肌肉 / 脂肪 / 皮肤分层见 [`GpuFleshSim_HumanLayers.md`](GpuFleshSim_HumanLayers.md) | 走跑循环无穿透；rest 姿态不鼓包；全身睡与只胸部醒两种情况的耗时进表 |
| P4 | 派发与稳健性：Hessian 特征值钳制、`UpdateVelocity` 与下一步 `Predict` 合并、小体量单组驻留 kernel、wave 归约 | profile 前后对比 |

每阶段独立可回退；P0 的测试是后续阶段的回归基线。

进度（2026-11-12，详见 [`GpuFleshSim_Impl.md`](GpuFleshSim_Impl.md)）：
- P0 的验收门全过。
- P1 已有：全局域、点-三角接触、各向同性上界；两球对撞、十块肉落箱的相交计数都是 0。派发数与耗时已进表。
- P1 还缺：边-边接触；宽相没用 LBVH，换成了哈希格。
- 计划外加了两项：每块肉的动量校正、颜色顺序前后交替。前者用来消除没收敛的 Gauss-Seidel 生出的假动量。
- P3 已有（2026-11-15）：BodyParts3D 人体（标签体素 → 分层四面体，骨点运动学，皮肤嵌入）、按区域醒睡的局部模拟（拉回弹簧刚度随权重连续变化，切换不跳）、抓手胶囊；六个部位的抓握与醒睡切换都有带门槛的用例。2026-11-16 胶囊接触补上表面三角的采样点和「只许往体内推」的单侧权重，松手时不再把肉带出来。
- P3 还缺：骨骼蒙皮动画（现在每块肉只有一个整体仿射）、按预算间接派发、rest 豁免与自接触、走跑循环。
- 「单角色耗时」的估算偏乐观：实测全睡 0.59 ms（估算 0.02 ms，派发本身的底）、只醒前臂 2.16 ms（手握着 3.97 ms）、全醒 2.71 ms，局部模拟省的是解算量、不是派发数，见 Impl「实测：耗时」。

## 风险

- **派发数**：同布料（其计划「风险」一节）。全局域 + 合并 pass 是主要手段；「单组驻留」（一个线程组用组内屏障跑完全部颜色和迭代）只对几千顶点以内的小体量有效，且只占一个 CU。
- **碰撞检测占大头**：DAT 实测 63.5%；`DetectEvery` 可调。Newton 默认只在每步开头附近检测，`particle_collision_detection_interval = k` 改成每 k 次迭代再测一次。
- **上界锁死**：各向同性上界在密集接触里会锁死或像阻尼（DAT 实测），P2 的 Planar-DAT 是解药。
- **起始穿透**：截断只保证「不新增」；动画把肉硬压进去时只能靠救回。骨头上的点优先用软弹簧而不是硬钉。
- **Hessian 不定 / 奇异**：VBD 论文跳过 `|det H| ≤ ε` 的顶点；Houdini-VBD 报告随机爆炸。P0 先做「行列式过小就跳过」，P4 再加 3×3 特征值钳制。
- **近不可压**：泊松比越接近 0.5 越难收敛（ν = 0.45 时 λ/μ = 9，0.49 时 49）；必要时把体积项改成 AVBD 式硬约束。
- **接触槽溢出**：槽位固定（Newton 也不扩容），溢出计数非阻塞回读、报警。
- **嵌入渲染的视觉穿插**：渲染网格比 sim 表面细时，sim 不穿不代表画面不穿；接触半径要留出余量。
- **大世界坐标**：沿用布料的 sim 空间（相对 `SimOrigin`）。

## Open Questions

- 目标场景是哪种：角色身上的肉（脂肪层 + 肌肉、绑骨骼、互相挤压），还是一堆独立肉块？决定 P3 / P4 的先后，也决定要不要粒子 / MPM 退路。
- 四面体网格从哪来：离线 TetWild / Houdini 的 TetConform，还是读 Chaos Flesh 资产（`FTetrahedralFacade`）？人体的提案是 BodyParts3D + Houdini 20.5 管线，见 [`GpuFleshSim_HumanLayers.md`](GpuFleshSim_HumanLayers.md)。
- 布和肉要不要共一个接触域（衣服盖在肉上）：至少要单向（布粒子查肉的三角 LBVH），这要求两边在同一张图里。
- 要不要在 Houdini 里用 Otis 出对照（Otis 不在 Houdini Core 里）。
- 前沿：JGS2（SIGGRAPH 2025）称 Jacobi 也能接近牛顿的收敛率；若成立，派发可从「每色一次」降到「每迭代一次」。没找到公开代码，其余加速手段见「收敛加速」。
- 原型的残留（慢滚、叠堆打滑、一硬一软对撞的动量漂移）都随迭代数减小：实时预算里是加迭代、上 Chebyshev，还是接受并只在需要的区域加？见 [`GpuFleshSim_Impl.md`](GpuFleshSim_Impl.md)「已知问题」。

## 来源

- Chaos Flesh：本机引擎源码 `D:\UE-SourceCode-5.7.4` 的 `Engine/Source/Runtime/Experimental/Chaos/` 下，`Public/Chaos/Deformable/GaussSeidelMainConstraint.h`、`GaussSeidelWeakConstraints.h`、`GaussSeidelSphereRepulsionConstraints.h`、`Private/Chaos/Deformable/ChaosDeformableSolver.cpp`
- VBD：[论文 arXiv 2403.06321](https://arxiv.org/html/2403.06321)、[项目页](https://graphics.cs.utah.edu/research/projects/vbd/)、[Gaia](https://ankachan.github.io/Projects/Gaia)（[仓库](https://github.com/AnkaChan/Gaia)，Apache-2.0）
- OGC：[项目页](https://graphics.cs.utah.edu/research/projects/ogc/)；DAT：[arXiv 2604.15513](https://arxiv.org/html/2604.15513)；作者的综述摘要：[CMIS 2026](https://cmis2026.usi.ch/media/com_papers/abstracts/5_chen_CMIS2026_231036.pdf)
- AVBD：[项目页](https://graphics.cs.utah.edu/research/projects/avbd/)
- Newton：[`SolverVBD` API](https://newton-physics.github.io/newton/1.1.0/api/_generated/newton.solvers.SolverVBD.html)、[`particle_vbd_kernels.py`](https://raw.githubusercontent.com/newton-physics/newton/main/newton/_src/solvers/vbd/particle_vbd_kernels.py)、[`tri_mesh_collision.py`](https://raw.githubusercontent.com/newton-physics/newton/main/newton/_src/geometry/tri_mesh_collision.py)、[Isaac Lab 的 VBD 调参](https://isaac-sim.github.io/IsaacLab/develop/source/how-to/solver_tuning_vbd.html)
- PhysX：[GPU 源码开放（80.lv）](https://80.lv/articles/nvidia-s-physx-flow-are-now-fully-open-source/)、[`softbodySoftbodyMidPhase.cu`](https://raw.githubusercontent.com/NVIDIA-Omniverse/PhysX/main/physx/source/gpunarrowphase/src/CUDA/softbodySoftbodyMidPhase.cu)、[`PxDeformableVolume`](https://nvidia-omniverse.github.io/PhysX/physx/5.6.0/_api_build/classPxDeformableVolume.html)
- 最短路到边界：[Chen, Diaz, Yuksel 2023](https://ar5iv.labs.arxiv.org/html/2305.09778)
- XPBD Neo-Hookean：[Macklin & Müller 2021](https://matthias-research.github.io/pages/publications/neohookean.pdf)
- libuipc：[仓库](https://github.com/spiriMirror/libuipc)、[Genesis 的 IPC coupler](https://genesis-world.readthedocs.io/en/latest/_sources/user_guide/theory/couplers/ipc_coupler.md.txt)
- PB-MPM：[仓库](https://github.com/electronicarts/pbmpm)、[SEED 介绍](https://www.ea.com/seed/news/siggraph2024-pbmpm)
- Jolt：[jolt-jni 软体说明](https://stephengold.github.io/jolt-jni-docs/jolt-jni-en/English/softbody.html)、[issue #789](https://www.Github.com/jrouwe/JoltPhysics/issues/789)
- MuJoCo：[3.7.0 changelog](https://mujoco.readthedocs.io/en/3.7.0/changelog.html)
- Houdini：[Muscles and tissue 总览（Otis 基于 VBD）](https://www.sidefx.com/docs/houdini/muscles/overview.html)、[Otis simulation](https://www.sidefx.com/docs/houdini/muscles/otissimulation.html)、[Houdini-VBD](https://github.com/MysteryPancake/Houdini-VBD)
- JGS2：[arXiv 2506.06494](https://arxiv.org/html/2506.06494v1)
