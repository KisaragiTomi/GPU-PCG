# 城市编辑：CPU 部分搬上 GPU 的计划

日期：2026-11-18。状态：由 subagent 执行（见第 5 节）。第一批 11-18 已集成；G1、G2 与第三轮（G3、G4、B4 的 CPU 版、C4 交通）11-19 已集成并修完，补测发现的阻塞和预览问题 11-20 也修了。第四轮（B4 接线与 GPU 版、C1、B1、B8）11-20 已集成，收尾后全量 448 条过 444 条，只剩已知的 4 条。第五轮（X、D、S、N）11-20 晚上集成，四个包都过了。台地 GPU 路径集成时卡死过 GPU 两次，X 已修好；但小关卡实测它比 CPU 路径更卡（一次 41–47 ms），`CSCity.TerraceTilesGpu` 默认先回到 0，等 GPU 版提速。第五轮收尾全量 456 条过 452 条，只剩已知的 4 条。第六轮（X6、G6、M6）11-22 收尾，全量 464 条过 460 条；台地轮廓起默认走 GPU（见第 5 节）。第七轮 T7（台地被路切开只留最大块）的测试由第八轮 T8 修好。11-23 C2 悬空体量和路图落地，提交为 a713f38。第八轮（T8 台地、F8 立面 B6 / C7 / 手放楼判脏、L8 楼属性 buffer、H8 楼块外框）11-24 全部集成：AMD 核显上全量 CSRoadNet 180 条过 173 条，剩下 7 条判为核显特有；N 卡上只带保护单跑过一条，没提交（见第 5 节）。范围只算编辑器里的编辑，不考虑运行时（Nanite 只能在编辑器里构建）。

用户要的（11-18）：把城市编辑里还在 CPU 上做的部分搬到 GPU。原则沿用已有裁决：

- 路的逻辑在 GPU，楼的逻辑也尽可能放在 GPU（11-06）。
- 地面只读用户画的高度图（11-11）。
- 没有全局 manager，每个 actor 管自己；判脏留在各领域（11-12）。
- 判脏和写入都在 GPU（11-18）：CPU 只接编辑事件、把改动盒交给 GPU、读回脏 tile 列表、管组件和显存分配；不在 CPU 上算哈希、比指纹、写格子。存盘、撤销用的 CPU 副本在收笔或松手后异步回读。

本文合并了三份旧文档里还没做的部分，三份原文已删，备份在工程 `Saved/DeletedDocs_20261118/`：

| 原文档 | 并进本文哪里 | 不在本文的部分 |
| --- | --- | --- |
| `TiledMeshDirty_Plan.md`（插件根，分块脏区与冻结） | 第 4.2 节 | Tiny Glade 地面分块、冻结后没看过的画面，挪进 `Docs/TinyGlade/index.md` |
| `Docs/FrameQuotaScheduler_Plan.md`（帧配额调度） | 第 4.1 节 | — |
| `Docs/Review_GpuMeshTightening.md`（GPU 网格收紧审查） | 第 4.3 节 | — |

已经在 GPU 上的东西，说明都在源码头注释里：

| 内容 | 看这里 |
| --- | --- |
| 路的几何（曲线成网格、接缝、细分、变形）、贴花接收面与贴合高度 | `Source/CSRoadNet/Public/CSRoadNet.h`、`Private/CSRoadGpuDecals.h` |
| 楼的体量、开间、风格投票、附属件、管道；一次写入只建一个 job（B6）、按楼 data 落地（C7） | `Source/CSRoadNet/Public/CSCityFacadeKit.h`、`Private/CSCityFacade.h` |
| 批量楼的楼块（底稿、推导、楼属性 buffer）、悬空体量、手放楼的判脏 | `Private/CSCityLotsGpu.h`、`CSCityLotsLayoutGpu.h`、`CSCityFieldBuildingMaps.h`、`CSCityAirLotsGpu.h`、`CSCityBuildingPrint.h` |
| 地面格子、竖直面、一层焊接网格、地面附属物 | `Private/CSCityGround.h`、`Public/CSCityGroundProps.h` |
| 写网格不等渲染线程、旧的画到新的落地、分块网格、静置后烘 Nanite | `ComputeShaderGenerator/Public/CSMeshWrite.h`、`CSTiledMeshSet.h`、`CSGpuMeshActor.h`、`CSMeshBake.h` |

房屋审查（`Docs/Review_HouseRedundancy.md` 第 3.1 节）列出了哪些审查条目会被本计划的哪一步消掉。那些条目不先在 CPU 上合并，迁移落地时直接删。

分工（11-18）：用户要房屋会话精简房屋逻辑时一并迁上 GPU，所以楼宇那几步（B6、C2、C7）由房屋会话随精简做。C1 原本也归它；11-18 用户定了方案一并要求现在做，当时房屋会话离线，C1 改由本计划的执行会话做。第一批（A1–A11）、B5，以及路面、地面、预览、交通、台地矢量化归本计划的执行会话。B5 已随 G2 落地，房屋会话迁楼宇输入时沿用它。11-22 房屋会话把 B6 让给「重构」会话，C7 留给自己。11-23 用户要「把剩下的工作做完」，C2（见 3.3）和第八轮都改由路图会话主持：B6、C7、手放楼的判脏归 F8 包，楼属性 buffer（第 6 节第 11 条）归 L8 包，11-24 都已集成。楼带的楼块 11-25 随第九轮 F8 上了 GPU（见 3.4）。

楼宇各阶段现在在 CPU 还是 GPU、三类楼（路网批量楼、沿街楼带、手放楼）各走到哪、还剩哪几步，画在 [CityBuildings_GpuMigration.svg](CityBuildings_GpuMigration.svg)（11-26）。

## 1. 结论

- 交互路径上已经没有阻塞等待（测试 `Tiles.NoWait`）。慢的是游戏线程每次编辑要重做的 CPU 工作：判脏时重读整张图、重算整网、重排楼块，以及写完之后的组件维护。
- 最大的四块都有实测：
  - 拖路时楼宇布局每轮 29–67 ms；
  - 松手后整网预览一帧 196–307 ms（12-06 随 C3 删了，见 3.3）；
  - 涂台地每笔先整图矢量化 63 ms，再逐 tile 拷格子算哈希 31 ms；
  - 改设置后整图重排 2.2 s 卡在一帧，后面还有约 9 s 分批。
- 先做「不再重读」：按编辑盒标脏，台地层常驻 GPU，kit 表缓存，属性场不再触发重排楼块。这一批不改算法，预计能把每次编辑的游戏线程时间降一个量级。
- 第一批里在 CPU 上判脏的部分（A1 的逐 tile 指纹和轮廓对比、A2 的 CPU 台阶轮廓）只是过渡。用户 11-18 定判脏和写入都在 GPU，A11 已撤。G1–G4（笔刷写 GPU 页、地面输入常驻、GPU 判脏、GPU 画地图轮廓）11-19 都已落地，过渡版已删；还留在 CPU 上的判脏和写入列在 3.4。
- 再把判脏和逐 tile 的输入收集搬上 GPU：路面输出指纹、地面输入选取、贴花实例。
- 最后搬算法本身：楼块布局、悬空体量、台地矢量化、整网预览、交通。样条转换留在 CPU（用户 11-18）。这一批每项都是几天的工作量，楼块要先定做法（第 6 节）。

## 2. 现在每种编辑在 CPU 上做什么

实测出处：

- Palmsland（4,083 根样条、约 6,230 条路、783 个路面 tile、653 个楼 dirty tile、23,358 栋楼），11-16、11-17 的编辑器日志 `Saved/Logs/*.log` 与 `Saved/Profiling/SplineBottlenecks_20261117/`；
- `L_NCCornerTest`（58 个地面 data），11-12 的 Insights 追踪；
- `L_RoadTierMini`，11-05 的拖路复测。

文中标「估」的是按代码推的，没测。

### 2.1 一览

| 编辑 | 游戏线程上的 CPU 工作 | 实测 |
| --- | --- | --- |
| 拖一条路（Palmsland，局部更新） | 样条转换 8 ms、楼宇布局 56 ms、路面 tile 检测 8 ms；写 tile 在 2–3 tick 后，8–10 ms | 每轮约 72 ms；每 3 tick 起一轮 |
| 松手（停 0.3 s 后） | 整网预览：全网图、几何输入、整网回读、车道、地面形状（地面关着也算）、桥墩射线（12-06 随 C3 删了） | 一帧 196–307 ms（12-06：停手那帧路网 tick 19–29 ms） |
| 改 `TileSize`、kit、楼块设置 | 楼宇整图重排后分批写；路面全部重写 | 楼宇 2.2 s 一帧 + 40 批（87–549 ms，中位约 205 ms），合计约 11 s；路面从零 15–25 s |
| 涂台地一笔（`L_NCCornerTest`） | 每落一笔整图矢量化（`PaintDab → RedrawMap → BuildMapLines`）；收笔后每个地面 data 拷 204² 格子算哈希 | 矢量化 63 ms / 次；收笔那帧 33 ms，其中 31 ms 是拷格子；收笔到新网格 62–72 ms |
| 涂属性场（风格、悬挑、附属物层） | `Changed` → `GroundChanged(World, Box)`：路网记下盒子，下一次构建重排盒子碰到的楼 dirty tile、每个楼块 `HashBox`；沿街楼带、手放楼各自看盒子重写；`GpuField` 整张重打包 | 估；`EraseBox` 按层各调一次 `Changed`（路网那边合并进下一次构建） |
| 涂附属物层 | 只重写笔下 tile 的附属物 | 约 1 ms |
| 拖单栋楼 / 沿街楼带 | 每步 `PostEditMove` → 重写 + 请求路网重建；松手 `OnConstruction` 再来一遍 | 估 |
| 什么都不改 | Nanite 替身组件每帧 tick；交通最多 4,096 辆车每帧推进 | 替身约 5,770 次 / 帧、1.9 ms；交通估 |
| 静置后烘 Nanite | 网格描述 + Nanite 构建（工作线程） | 每 tile 约 0.47 s；771 个 tile 90–120 s；编辑器内存 +1.7 GB |

### 2.2 路网

按执行顺序，文件都在 `Source/CSRoadNet/Private/`：

| 阶段 | CPU 工作 | 规模 | 实测 |
| --- | --- | --- | --- |
| 收集样条 `GatherSplines` | 改过的样条转到 Unity 坐标、算 id 哈希 | 改过的样条 | 拖路时 0.2–0.8 ms（日志这一圈含车库，纯收集 0.015 ms）；整网时这一圈 211–216 ms（收集和车库没分开计时） |
| 车库车道 `AddGarageRoads`、`CheckGarageReach` | 每个车库每 0.25 m 扫一遍所有样条，每个采样再比所有建筑占地；全路 BFS | 车库 × 样条 × 占地，每轮 | 计在上一行的整网 211–216 ms 里 |
| 转换 `BuildSnapshot` → `_Convert` | 排序、`ClipAlleys`、点并成节点（并查集）、路接路、交叉、切分、合并短段、拆长段 | 改动附近约 41 根 | 局部 3–5 ms；整网 326–364 ms（首次整建：小巷 147、交叉 138、路接路 34、节点 28）。交叉只算 adjusted 样条：L_PalmslandSplines 上 12–13.5 ms，全部 adjusted 的 Editable 关卡 99–146 ms |
| 沿街楼带 `UpdateStreets` → `Relayout` | 每轮对每条楼带无条件重排：`LayoutLots`、每楼块 5–6 次射线、层数抽签、悬空体量；最后才比签名 | 每条楼带 | 一条 0.1–0.3 ms |
| 楼宇 `BuildBatchBuildings` | 见 2.3 | 碰到的楼 dirty tile | 每轮 29–67 ms |
| 地面 `WriteGroundTiles` | 见 2.4；楼没写完不跑；预览后路形变了再扫一遍 | **每个画过的 tile** | 18 个 72 m tile 不变时 9.3 ms，写 16 个时 31–50 ms |
| 检测 | `FTileState::Prepare`；`BuildSubgraph` = 建图 + 几何输入 + 计数子集；回读边表、节点表（864 B / 个），轮询 2–3 tick | 90–170 条路 | 路键 2–4.5 ms，检测 4.6–7 ms |
| 分批 | 每条受影响路的 `TileOutput` 哈希、判脏 | 受影响的路 | 0.3–0.9 ms |
| 写 tile | 子图车道；每 tile `BuildSubset`（拼组合网格、按材质组重建细分三角形表）、`Decals.Build`（**每个 tile 都走一遍整个子图**）、网格输入逐 tile 重传 | 每 tile | 车道 0.8–1.2 ms；1–2 个 tile 4–6 ms，16 个 13–34 ms |
| 贴花落地 `BuildDecalInstances` | 贴合高度回读后 CPU 拼实例，ISM `Clear/Add/SetCustomData` | Palmsland 204,631 个实例 | 写入后那 tick 15.8 ms |
| ~~整网预览 `BuildPreview`~~（12-06 随 C3 删了） | 见 2.1 | 全网 | 一帧 196–307 ms |
| 交通（`CSRoadTrafficSimulation.h`） | 固定 1/30 s 一步：按车重建车道占用和路口预约、跟车、随机转向、定时信号；渲染时 CPU 逐车采样曲线，两个 ISM 整批改变换；车道图只在整网预览时从回读的几何重建，重建后交通从头开始 | 最多 4,096 辆（默认 256）；Palmsland 约 3.1 万条车道 | 没有计时 scope，没测过；`bShowTraffic` 默认关（11-19 C4 起交通在 GPU 上、默认开；12-03 起车道表按路增量） |

另外：

- 改路的预制件时，预制件进了锚点键，整条样条沿线的楼 dirty tile 全脏。
- 头文件默认仍是整网模式（`bLocalUpdate = false`），每 tick 不带缓存 `MeshInput.Build`（Palmsland 约 230 ms）再加整网预览（12-06 随 C3 删了）。

### 2.3 楼宇

| 阶段 | CPU 工作 | 备注 |
| --- | --- | --- |
| kit 表 `KitHash` / `KitShape` / `AttachKit` | 读 37 个网格包围盒，校验所有附属件与可放置区域三角形，算面积前缀和，`LoadSynchronous` 附属件网格 | 不缓存：每次 `BuildBatchBuildings` 算（1 + 风格 kit 数）遍，楼带每次重排算一遍，每次写入每个 bank 再算一遍 |
| 输入增量 | 改过的曲线哈希、tile 范围；每轮重读所有楼 actor、楼带 actor 的预留 | — |
| 楼块 | `GroundLotObstacles`、`LotSite`（台地、小路）、`Place`（地形采样、`SeatLot`）、`LayoutLots`、分桶与空地 | 涂非台地的属性场也会重跑（只有台地影响楼块）；11-20 起编辑时在 GPU 上推导（C1），11-24 起底稿也在 GPU 上排（L8） |
| 悬空体量 `LayoutAirLots` | 每个候选位扫所有路带、所有挡楼块 | 全图时近似平方，估；11-23 已随 C2 上 GPU |
| 每 tile 哈希 | 每个楼块、每个悬空体量调 `HashBox`（11-18 起只哈希盒内、立面要读的那几层的格子，不再整页） | 只为判脏，GPU 本来就直接读属性场 |
| GPU 输入 | 每个 bank 各做一遍：取整、线程前缀、包围盒循环、上传楼数据（两张图各一次）、附属件表（两三次） | 每次构建最多写 16 个 tile；11-24 已随 B6 改成每次写入只传一次 |
| 回读轮询 | 每 tick `FFacadeJob::Look`：拷 54 个计数、被新写入顶掉就丢、建写模块的图；楼带每栋楼再回读 64 B，只为填 `Plots` 文字 | 连续拖动时每帧的写入都被下一帧顶掉，停手前什么也落不了地 |
| 落地 | 每个 bank `LandSlot` 53 次；新组件 `NewObject`、注册、`SetBaseMesh` 拷每级 LOD 的顶点和索引；`SetInstanceSourceGPU` 遇容量或包围盒变化就重建渲染状态（包围盒取整次写入的并集，所以几乎每次重写都触发） | 11-24 已随 C7 改成按楼 data 落地 |
| 常驻 | Nanite 替身组件每帧 tick | 约 5,770 次 / 帧、1.9 ms |

### 2.4 地面、属性场、台地

| 阶段 | CPU 工作 | 实测 |
| --- | --- | --- |
| 涂台地 `PaintDab` | 逐格写格子；每落一笔重画地图，地图线触发整图 `VectorizeTerraces`（含 11-13 的切尖角） | 63 ms / 次，拖笔刷时每次鼠标移动一遍 |
| 地面判脏 | 每次扫描对每个画过的 tile：`GroundTerracesAndPaths`（走一遍**全部**台地链和**全部**小路 actor）、`TerraceWindow`（逐个 0.5 m 格做一次 TMap 查找）、`HashBox`，再算哈希 | 58 个 tile 31 ms；真正重写 3–4 个 tile 只要 0.2 ms |
| 属性场上传 `GpuField` | 每次改动把 4 m 属性场整张重打包上传（11-18 起高度层不上传） | 场小，便宜 |
| 台地层 | 0.5 m 格只在 CPU；每个地面 data 写入时拷一块窗口上传 | 包含在上面的判脏里 |
| 一次性填图 `FillGroundHeightMap` | `ParallelFor` 逐格按路高加权 | 按钮，不在编辑路径上 |

GPU 侧（计数、写入、焊接、附属物）每 tile 计数中位 0.9 ms、写入 1.6 ms，不是瓶颈。

### 2.5 还会阻塞的地方

Tick 路径按设计零阻塞。剩下的风险：

- 重新计数的兜底 `RunRefineCountsBlocking`；
- 销毁路网时的 `LandWrites`；
- 一个还在描述中的 tile 又被写时，`~FCSMeshBake` 等 `Describe.Wait()`；
- 异步编译关着时 `Mesh->Build(true)` 在游戏线程编；
- 附属件网格第一次用时的 `LoadSynchronous`。

Rebuild 按钮、`ConvertToSplines` 有意同步，不算。

## 3. 迁移项

按收益和风险分三批，同一批内先后无关。每项写：现在、改成什么、怎么验。

### 3.1 第一批：不再重读（不改算法）

| # | 现在 | 改成 | 预期 |
| --- | --- | --- | --- |
| A3 | 楼块和悬空体量每个调 `HashBox` 判脏 | 并进 A1 的脏盒：属性场的笔刷盒标脏楼 dirty tile。影响楼块的只有台地、小路、道路和设置，风格、悬挑都不影响：不碰前几样的笔刷不重跑 `LayoutLots`，直接用缓存的 `TileLots` 重写（这条判据房屋会话做 C1 时接着用）。11-18 房屋会话已做前一半（未提交）：盒子只标脏它碰到的楼 dirty tile（`FieldBoxes`），`HashBox` 按层、只算盒内格子；碰到的 tile 仍重跑 `LayoutLots`。剩下的部分不再做成 CPU 代码，判据留给 G3 / C1 的 GPU 指纹 | 涂风格、悬挑不再整轮重排 |
| A6 | 楼带每轮无条件重排 | ~~先比输入签名，没变不重排~~。11-18 撤销（这是 CPU 判脏）；其中三份「有路网就重建，否则自己重排」已合成 `ACSCityStreetActor::LayoutAfter`（审查 C27） | — |
| A11 | 楼宇每轮把全部输入（Palmsland 10,118 个）的指纹和影响范围重算、比一遍，再排相关的几个 tile。11-17 剖析：拖路每轮 11.9 ms，相关输入 138 个、候选 4 个 tile、写 0 个 | ~~输入指纹和反向 tile 索引跨轮保留~~。11-18 撤销：这是 CPU 判脏，用户定判脏在 GPU。楼宇的 GPU 判脏随房屋会话的 C1 一起做（输入进 G2 的常驻 buffer，按 G3 的方式在 GPU 上比指纹） | — |

A1、A2 的过渡版 11-19 已由 G3、G4 换掉，做法在 `CSCityGroundFingerprint.h`、`CSCityFieldGpu.h` 开头。它们的预期（每笔 31 ms → 约 0；每次鼠标移动 63 ms → 0）还没复测。

验收：

- 输出逐项不变：三角形数、地面附属物数、楼数、实例数。测法沿用 `measure_stutter.ps1` 与 NCSlopeShots 的回读口径。
- `City.*`、`Tiles.*` 全过；`UCSMesh::GetBlockingFlushCount()` 交互路径增量为 0。
- 每笔、每次拖路的游戏线程时间按 2.1 的测法复测。

### 3.2 第二批：判脏与逐 tile 输入上 GPU

| # | 现在 | 改成 |
| --- | --- | --- |
| B4 | 台地矢量化。按 tile 的 CPU 版和 GPU 版都已接线（`CSCityFieldActor.h`、`CSCityTerraceTilesGpu.h`），由 `CSCity.TerraceTilesGpu` 选，11-22 起默认 GPU。第六轮提速后一次 7.9–8.7 ms（原 41–47 ms），最长帧和收笔到出网格都不比 CPU 版差，轮廓逐格逐角相同（见第 5 节） | ② 地面的台地边输入按台地 tile 增量更新已由第六轮 G6 做完（`CSCityGroundResident.h`）。剩：① 可选：把整张图压到 4–5 ms 以内。③ 台地边被路斜着切时修成直角（用户 11-23 定）：第八轮 T8 已做，开关 `CSCity.TerraceRoadSquare`，规则在 `CSCityTerraceCut.h` 开头；11-26 在 N 卡上量过后和 `CSCity.TerraceRoadCut` 一起默认打开（见第 5 节第九轮） |

B5（地面输入常驻）、B7（属性场在 GPU 上写）已分别随 G2、G1 落地，说明在 `CSCityGroundResident.h`、`CSCityFieldGpu.h`；剩下的部分记在 3.4。

B6（一次写入只建一个 job）11-24 随第八轮 F8 落地，规则在 `CSCityFacade.h` 开头：
- 楼数据只传一次。准备 pass 每栋楼一个线程：墙上的格子投出风格（也就是它的 bank），按那个 kit 取整、画体量，再用原子操作把它的包围盒并进那个 bank。
- bank 扫描列出每个 bank 的楼；各 bank 只数自己的开间（间接派发），计数和包围盒一次读回，写模块的图直接用计数图留下的楼和体量，不再重传、重画。
- 测试：`City.FacadeBanksOnce`、`City.FacadeGpuRounding`、`City.FacadeGpuBounds`。

11-20 又落地了两项：
- B1（路面检测的指纹在 GPU 上算、比，CPU 的 `TileOutput` 哈希删掉），规则在 `CSRoadTileFingerprint.h` 开头。边表、节点表只在关掉标线时省掉；开着标线时车道和贴花还要读它们，等 B3。从改路到 tile 落地的 tick 数没变：编辑后第 2 个 tick 写、第 3 个落地。
- B8（路口细分按层并行，一轮只细分一次、所有 tile 共用，免掉第二遍计数），规则和实测在 `CSRoadGpuMesh.h` 开头。11-20 测到的长帧是每 4 帧 78–86 ms，每个 tile 5.7 ms，其中细分 5 ms；预计降到约 15 ms，剩下的主要是贴花贴合（B3）。Palmsland 整网重建的临时显存预计从约 260 MB 涨到约 600 MB。

11-20 第五轮又落地了两项，11-20 晚在 `L_RoadTierMini` 上实测过：
- B2（组合网格全网只传一次，tile 子集从 GPU 常驻池里选），规则在 `CSRoadGpuMesh.h`、`CSRoadTiles.h` 开头。写路面 tile 的 tick 从 4.5–5.5 ms 降到 0.75–1.14 ms；拖路时 tile 组件不再反复销毁重建（原来每次拖动建 4 个、删 6 个）。
- B3（贴花实例在 GPU 上贴合、选列、写进贴花池），规则在 `CSRoadDecalInstances.h` 开头。每轮贴花的 GPU 时间从 6.2–6.7 ms 降到 1.2 ms，拖动中阻塞 flush 为 0。代价：9 个贴花组件每帧剔除要 0.15 ms GPU；开关卡时建贴花页要阻塞 flush 19 次；拖动中路网的 `NumMarkingInstances` 读数是 0（画面正常）。
- 合起来：拖路每轮游戏线程从约 11 ms 降到 3.4–4.4 ms，拖动中的帧中位数 8.8–9.3 ms、最长 11.6–13.1 ms，GPU 长帧从 12.6–13.9 ms 降到 6.7–8.5 ms。第四轮测的时候机器上还开着另一个工程的编辑器和 Godot，没改的代码这次也快了 25–30%，所以游戏线程的降幅里有一部分是机器更空，GPU 的数字不受影响。

验收：同 3.1。B4 的 GPU 版接线后，`City.TerraceTilesGpu*` 和 `City.TerraceTile*` 都要过。

### 3.3 第三批：算法本身上 GPU

| # | 内容 | 做法 | 先决 |
| --- | --- | --- | --- |
| C3 | ~~整网预览拆成增量，路面只留路图一份~~ | 12-06 已落地，见表下一段 | 无 |
| C5 | 样条转换提速（只有整网才慢） | 用户 11-18 定：吸附等拓扑处理属于上游输入，留在 CPU。拖路时局部转换 3–5 ms，不是瓶颈；整网（加载、改设置）326–364 ms 的大头是 `ClipAlleys`（147 ms）和交叉（138 ms），要提速就在 CPU 上并行（逐采样、逐对都独立），结果逐字节不变（`Splines.Incremental`、`Splines.Palmsland` 守着）；车库扫描加网格索引 | 可选，放最后 |

C3（整网预览拆成增量、路面只留路图一份，第十轮 P1–P7）12-06 已落地：停手后不再有整网的路的工作，只在交通车道表失步时整写一次。规则在各自头文件开头：路图 `CSRoadMapGpu.h`，地面 `CSCityGround.h`，台地切割 `CSCityTerraceCut.h`，地形层 `CSRoadTerrainLayer.h`，车道 `CSRoadLanesGpu.h`，桥墩 `CSRoadBridgePiers.h`，停手 `CSRoadTiles.h` 与 `CSRoadNetworkPreview.h`。Palmsland 拖路计时（`Saved/CityEditGpu_Wave10/P7/measure_1206.md`）：停手那帧路网 tick 37–43 → 19–29 ms，拖动中最长帧 51 → 33 ms。原来的做法、步骤和风险在 `Saved/DeletedDocs_20261206/CityEditGpu_Plan.md`。

C4（交通上 GPU，编辑器里一直跑、`bShowTraffic` 默认开）11-19 已落地，规则在 `CSRoadTrafficGpu.h` 开头；关卡上实测游戏线程每帧 0.004 ms。

C6（Nanite 替身有事才 tick）11-20 已落地，规则在 `CSGpuInstancedNaniteComponent.h` 开头；`L_RoadTierMini` 上每帧 tick 的替身从 114 个降到 2 个（两个交通的），拖路时每轮一次 16 个，≤0.1 ms。

C7（按楼 data 落地）11-24 随第八轮 F8 落地，规则在 `CSCityFacade.h` 开头。楼 data 是装立面组件的那一块：路网、手放楼、楼带用的是同一种（`FFacadePage`），只标记是不是自动的（`FFacadePageSetup::bManyKeys`）。
- 自动的（路网的）：固定面积，现在 512 m 见方（边长由 `CSCity.BuildingPageTiles` 定）；每个（bank、槽、mesh）一个组件，里面各楼 dirty tile 的 GPU 实例数据首尾相接。
- 拖路只重写 GPU 实例数据，组件只在第一次有实例时建，不再每次落地都 `NewObject`；楼 dirty tile 删掉时在 GPU 上收拢，不回读。
- 改 tile 尺寸或重建内容时，自动的楼 data 整个退役（`UCSTiledMeshSet::SetGrid`），旧的一直画到新的落地；`FCSCityRetiredTile` 已删。
- 手动的（手放楼、楼带的）：一个 actor 一个，只有一个 key，落地走同一套流程。

C1（方案一）11-20 已落地，规则在 `CSCityLotsGpu.h` 开头：
- 底稿开局排一次、常驻 GPU（11-24 起在 GPU 上排，见下面的楼属性 buffer）；拖路时 GPU 只推导附近的楼块（投射到第一条碰到的路、被路切开、修回矩形或背面斜切梯形、太小的删掉），删路后回到底稿。
- 判脏用 G3 的指纹表（每个楼 dirty tile 两路：楼块、立面要读的属性场格子），楼宇段的 `HashBox` 全删了；只涂风格、悬挑不动楼块，只重写立面。
- 剩下的：
  - 小路、台地不在底稿里，每次在 GPU 上检查，所以边上可能空出小缝；
  - 第 6 节第 10 条剩下的一半，用户 12-07 改了方向：路挪开后由新露出的楼块贴路，旧楼块不再往外长。由第十一轮包 L 第 5 步做，12-08 N 卡上新测试和全套两遍都过了；拖动中和松手后各露出什么，见第 6 节第 13 条末尾。

C2（悬空体量上 GPU）11-23 已落地（用户 11-23 让本会话接着做；未提交），规则在 `CSCityAirLotsGpu.h` 开头：
- 路网的悬空体量在楼 dirty tile 的 GPU 扫描里排，排在算指纹之前。锚线（有楼块的样条段）按输入键常驻 GPU。路带 12-06 起读路图（见下，自己那条路按路图记录里的样条 id 不算），挡路的用 C1 的当前楼块和保留楼块。两块相碰时，顺序靠后的那块让开：每块只跟相邻的块比，结果不受更远处的连锁影响。
- 指纹的楼块那一路加进 tile 里的悬空体量，属性场那一路加进它们压到的格子。开着悬空体量也不再把扫到的 tile 全部重写。列表跟扫描一起回读，CPU 只按 tile 把它交给写入。
- 沿街楼带也走 GPU：单独跑一次（仍带自己的路段，`StartAirLotsRun`），回读后才写立面。CPU 的 `LayoutAirLots` 和它那几个工具函数已删。
- 12-06 起读路图（P8，设计在 `Saved/CityEditGpu_Wave10/P8/design.md`；开关 `CSCity.LotsRoadMap` 12-06 默认改 1，12-07 第 4 步连同旧路径删了），规则在 `CSCityLotsGpu.h` 开头和 Edits 段、`CSCityAirLotsGpu.h` 开头。
  - 用户 12-03 定「楼是要等路的」：楼 dirty tile 的扫描排在路图写完之后，不做「先按旧路排、再补扫」。路图在检测往返落地时就写：编辑后第 2 帧写路图，楼第 5 帧落地（w10g）。
  - 楼块和悬空体量都按路图中心线的弦 + 按预制件的净距表避路（方案 S），和以前的路段差几 cm；高架和隧道照旧挡楼块（用户 12-03 定）。
  - 开关 0、1 各跑全套，改默认后复跑，都过（12-06 p8s3full、p8on）；12-07 删了开关和旧路径、预制件 id 只登记新来的路之后复跑，R 82、C 185、T 20 全过（p8s4）。
  - 12-07 在 Palmsland 上量过开关 0 对 1（报告 `Saved/CityEditGpu_Wave10/P8/measure/report.md`）：拖动延迟一样；GPU 每次构建少约 0.55 ms（省掉路段上传和网格重排）；显存少 5.1 MB；打开关卡的差别在会话先后。每次路图更新预先算弦表的 pass 不加。
  - 剩下：`CSRoad_RoadMapRetag` 每次构建逐条路建标签、比对，Palmsland 上拖动时约 0.3 ms/构建、打开时约 0.6 ms/构建：可以按样条差分只看变了的样条的路（未排）。
- 用户 11-23：悬空体量背后（下面）暂时不需要有楼，照放。

路图（用户 11-23 提：房子要查路口、是否是路）11-23 已落地，规则在 `CSRoadMapGpu.h` 开头：
- 路网画的每条路按 CS2 几何表的 15 条贝塞尔常驻 GPU，加路口表（绕一圈按角度排的路）和 32 m 哈希网格。12-02 起（第十轮 P1）是「当前路网」：检测往返落地就写受影响的路，带改动日志和异步回读的 CPU 镜像，整网构建整份换。
- 任何 pass 绑 `FCSRoadMapParameters`、包含 `CSRoadMap.ush` 就能问：是否在路上、到外缘的带符号距离和垂足、最近的路口、路口拐角两侧是哪两条路。
- 不存距离场：路口是拓扑，桥隧上下重叠，0.5 m 一格的场在 Palmsland 上约 400 MB 起；要场的地方（材质、模糊）以后从路图按 tile 现做。
- 读者：第十轮里地面（P2，12-04 起只读路图）、台地切割（P3）、桥墩（P6）、地形层（P4，12-05 起只读路图）读路图；楼块和悬空体量（P8，12-06 起默认读，12-07 删了旧路径）也读，见 C2 段。候选：楼块推导移动正面后按垂足处的路面高度重新落座（「拖路后楼不跟高度」：`LotsDeriveCS` 照抄底稿的底高和地面平面，坡上拖路会悬空或下埋；未排）。交通车道还有一份路，以后迁过来。
- 楼 dirty tile 的指纹不加路图格子（P8 设计第 8 节）。指纹 pass 不读路，路只经推导进楼块片；楼块只读每条路的曲线 0 和预制件，两者变了楼块输入的键一定变，重推导的范围照旧精确。将来推导要读路口份额或路面高度时，要把路图改动日志的盒（`ChangesSince`）并进重推导的候选；加指纹格子没用，楼块片没重推导，重写的还是旧的。

楼属性 buffer（第 6 节第 11 条）11-24 随第八轮 L8 落地，底稿也整个搬上了 GPU（用户 11-23 定 CPU 不读楼属性 buffer），规则在 `CSCityFieldBuildingMaps.h`、`CSCityLotsLayoutGpu.h`、`CSCityLotsGpu.h` 开头：
- 属性场新开一种页（64 m，每格 32 位：密度、大小、层数、朝向各一个字节）。笔刷和框选在 GPU 上写；收笔回读的 CPU 副本只给存盘、撤销和地图用。
- 批量楼的底稿在 GPU 上排，`LayoutLots` 的规则搬进了 `CSCityLotsLayout.usf`。`City.LotsLayoutGpuParity` 和 CPU 版对拍：672 块里有 2 块正好落在阈值上、两边判得不同，其余相差不超过 0.12 cm。CPU 的 `LayoutLots` 11-26 已删（第九轮 L8 第 3 步），对拍改比冻结下来的结果。
- 画密度、大小、朝向的地方，只重排碰到的锚边（`FLotsGpu::Relayout`），结果和整网重排逐位相同。层数在推导时写进楼高（取楼块下画得最多的层数），楼块不动，只重写碰到的 tile。
- 手放楼只切批量楼块、不当投射目标（用户 11-20 定）；挪走或删掉后，那里回到底稿。
- 详情面板的 Rebuild 按钮整网重排底稿（第 6 节第 10 条）；C++ 和 Python 的 `Rebuild()`、日常编辑都不动底稿。
- 剩下的：
  - 属性场的改动不分层，任何一笔都会触发一次重排；要省，就得让场 actor 按层报改动；
  - Palmsland 上的显存没量；
  - `Relist` 兜底没有测试；
  - 第 6 节第 11 条的四问 12-07 都答了，由第十一轮包 L 做。

楼块外框提示（第 6 节第 10 条的「追加边界提示」）11-24 随 H8 落地，规则在 `CSCityLotHints.h` 开头：鼠标附近的批量楼块画一个半透明方框，被挡住的部分按屏幕深度变淡；默认开，半径 30 m。悬空体量、手放楼和楼带的楼块不画。拖路、涂笔时不等待，只有整网排底稿落地、刚打开提示时要等几次。

### 3.4 GPU 判脏与写入（11-18 新增）

用户 11-18：「我的 dirty 系统放到 GPU 了，它的判脏和写入不应该在 CPU。」G1–G4 都已落地（11-19），做法写在各自主头文件开头：

| # | 内容 | 说明在 |
| --- | --- | --- |
| G1 | 笔刷写 GPU 页（含原 B7）；附属物三层画笔、框选工具也在 GPU 上写；收笔读回一次 | `CSCityFieldGpu.h`、`CSCityFieldProps.h` |
| G2 | 地面输入常驻（原 B5），路面那份按路增量 | `CSCityGroundResident.h` |
| G3 | GPU 判脏：通用的指纹表和扫描（B1、C1 沿用），地面是第一个用的 | `CSCityGpuDirty.h`、`CSCityGroundFingerprint.h` |
| G4 | 拖笔刷时地图轮廓由 GPU 从页直接画 | `CSCityFieldGpu.h`、`CSCityFieldActor.h` |

页只在 GPU 上是最新的，所以 B4（台地矢量化）必须读 GPU 页，它的 GPU 版是必做。

还留在 CPU 上的判脏和写入（属性场的 `HashBox` 和 CPU 站位 `FootprintSite`、`SiteLot` 11-25 随第九轮 F8 全删了，楼带和手放楼的站位、判脏都在 GPU 上，规则在 `CSCitySiteGpu.h`、`CSCityStreetLotsGpu.h` 开头）：

- 每个元素落在哪些 tile：11-21 起每个 tile 的索引由 GPU 计数、求前缀和、散写（第六轮 G6，`CSCityGroundResident.h`）。每个元素的范围和每个 tile 的条数仍在 CPU 上算，因为地面 pass 拿它们当参数；要搬上 GPU，每次写之前都得先回读条数。
- 切角格子（`SquaredCells`）11-20 起只上传变了的 tile 里的页；B4 的 GPU 版接上后可以直接在 GPU 上写页，不再读回。
- `FillEmptyTerraceCells`、`SetTerraceInPolygon` 11-20 已改成在 GPU 上写。

G3 的候选：台地改了时，11-20 起只拿变了的台地 tile 外扩 4 格碰到的地面 data（B4 接线）。楼块改了时，C1 之后其实每轮都整份重做楼块、扫所有画过的 tile；第六轮 G6 起楼块按楼 dirty tile 增量换，只扫这次碰到的（`L_RoadTierMini` 拖路每轮从 45 个降到 17–19 个）。

台地现在的问题画在 [TerraceVectorize_Problems.svg](TerraceVectorize_Problems.svg)：整图版不局部及其后果、按 tile 版怎么做到局部、接上后和整图版不一样的六处、还没做的。整图版现在的流程见 [TerraceVectorize_Flow.svg](TerraceVectorize_Flow.svg)。

「一笔重写 39 个 tile」（11-18 实测）查清了：是台地矢量化本身不局部，不是判脏的问题。有三处：

- 按贪心从一段的起点分段，起点附近一改，后面的分界全跟着动；
- 闭合环从「拐得最急」的地方起头，这是对整个环取最大值；
- 线吸附到整组的主方向，这个方向是整组按长度加权的平均。

按实际算法建模：一段弯曲的 300 m 长边上咬掉 4 m，下游 151 m 处的角点都会移动。11-19 的测试 `City.TerraceTileLocality` 实测：在 100 m 圆盘边上咬掉 4 m，整图旧版移动了 27 个角点，最远 99 m；按 tile 版重算 9 个 tile，结果变了的只有 1 个。所以涂一小笔，远处的台地边也会跟着变，用户能看到；按 tile 断链的 B4 接上线才能根治。在那之前，G3 把轮廓版本一变当成所有 tile 都是候选，由 GPU 指纹筛出真正变了的。

B4 的进度：CPU 按 tile 版 11-19 写好、11-20 接上线；GPU 版 11-20 也接上了线，但比 CPU 版卡，默认先关（见 3.2 的 B4 行）。

- **接线已做**（11-20）：每一笔现在是：回读落地 → `TerraceChains` 只重算脏 tile 加一圈 → 上传变了的 tile 的切角页 → 判脏只看变了的台地 tile 附近。规则在 `CSCityFieldActor.h` 开头。
- **GPU 版接线**（11-20 已接，默认关）：由它接管矢量化，读回不等待；CPU 按 tile 版留作对拍基准，现在也是默认。下一步是 GPU 版提速；之后再让它直接写边 buffer 和页，地面不再等回读。
- **测试**：
  - CPU 按 tile 版：`City.TerraceTileLocality`、`City.TerraceTileShapes`、`City.TerraceTileCorners`，含 11-19 用户在分叉会话里问出的易错形状。
  - 接线：`City.TerraceTilesWired`、`City.TerraceStrokeLocal`、`City.GroundIncremental`（一笔只重写碰到的 tile 和一圈）。
  - GPU 版：`City.TerraceTilesGpuShapes`、`City.TerraceTilesGpuRandom`、`City.TerraceTilesGpuDeterminism`，11-20 在真 GPU 上全过，点最多差 0.0014 cm。
- **风险**：
  - 笔刷途中有 CPU 读者时，每落一笔最多等一次读回。
  - 圆边上的格子：GPU 的单精度可能和原来的双精度差一格，以 GPU 为准。
  - 指纹漏掉了某个 pass 读的东西会改结果，`City.GroundIncremental`、`City.GroundDirtyGpu` 能抓到。
  - B4 的 GPU 版与 CPU 版逐链一致，是这一串里最大的风险。

## 4. 底座

### 4.1 帧配额（原 `FrameQuotaScheduler_Plan.md`）：按需加上限

用户 12-07 在分叉会话里答第 6 节第 6 条：「它们关系不大。」会接入配额的 actor（路网、属性场、楼带、手放楼、Tiny Glade、藤蔓、浅水、布尔等）之间基本不交互，所以不做配额底座。下面三点是分叉会话提议的做法，用户没有逐条确认：

- 只在各 actor 内部按需限量，一帧做不完下帧续；
- 不做只登记的总量表，也不做全局调度；
- 实测到哪种组合同帧卡了，再针对那处加上限。

现在没有要做的。已有的上限各管各的，以后加上限照这些的写法：

| 上限 | 在哪 |
| --- | --- |
| 楼 dirty tile、地面 data 每次构建最多写 16 个（`MaxTilesPerBatch`） | `CSRoadNetworkActor.h` |
| 烘焙每 tick 2 ms、近相机先、按住鼠标不烘 | `CSGpuMeshActor.h` |
| 路面 tile 的 GPU 网格受 `GpuMeshBudget` 限制（地面不受限，统计在 `GroundGpuMeshMiB`） | `CSRoadNetworkActor.h` |
| 写入被新写入顶掉（最新的赢） | `CSMeshWrite.h`、`CSCityFacade.cpp` 的 `Look` |

顺带的遗留：`ComputeShaderLandscape*.cpp` 里有几处 flush 没走计数通道（`UCSMesh::CountedBlockingFlush()`），没排。

09-09 的原设计（三种配额、合并策略、优先级、`UCSMesh` 多帧编辑会话、只登记的总量表）和接入方清单已删，原文用 `git show 772468c:CityEditGpu_Plan.md` 取回。

### 4.2 分块网格（原 `TiledMeshDirty_Plan.md` 的城市部分）

- **烘焙分组**：~~`BakeGroup = N`~~ **11-26 实测不做**（H8，Palmsland 256 / 64 / 48 / 32 m，`Saved/CityEditGpu_Wave9/H8/Measure/Runs/20261126_113014_b42`）。随 tile 数涨的不是渲染（GPU 4.2 → 4.3 ms、draw 698 → 695），而是游戏线程每帧遍历全部 tile；小 tile 反而让拖路后的重烘从 2.08 s 降到约 1.0 s，单次烘焙从 0.85 s 降到约 0.11 s，分组会把这点抵消掉。整图换尺寸重烘一次约 100 s，只在换尺寸或加载时发生。
- **每帧遍历全部 tile**（H8 11-26 查出）：路网每帧都 tick，`TickFreeze`、`WantsFreezeTick`、`UpdateBakeStats` 各把约 5.8k 个 tile 组件走一遍，64 / 32 m 时游戏线程多 0.8 / 1.4 ms。11-26 F8 已改：`UCSTiledMeshSet` 维护冻结数、显存字节和「等着冻结」的集合（规则在 `CSTiledMeshSet.h` 开头），冻结 tick 只走这份集合，贴花适配只看有贴花待适配的 tile；N 卡 202 / 202。剩下：路网的 tick 仍每帧都跑（交通、外框光标、可见性、几个静置 0.3 s 的步骤要它），要停得让它们各自唤醒。
- ~~松手后约 300 ms 的卡顿~~（H8 11-26 查出）：已解决。11-26 改成只重混碰到的组件（331 → 119 ms），剩下的整网预览重建归 C3；12-04 S0、S1 之后，Palmsland 停手后的整网预览约 15 ms，拖动最长帧约 40 ms（`Saved/CityEditGpu_Wave10/P4/measure_1204.md`）。12-06 P7 第 S4 步删了整网预览，停手后只在车道表失步时整写一次，拖动最长帧 51 → 33 ms（`Saved/CityEditGpu_Wave10/P7/measure_1206.md`）。
- Palmsland 存盘的 tile 尺寸：用户 11-30 定维持 256 m，没采纳 H8 建议的 64 m（见 `CityTiles_Plan.md` 第 1 节）。
- **预算**：路面与地面的 GPU 网格要合进同一份预算，得给两边各留至少一块的保底，否则路面要等地面烘完才能写。
- **改 tile 大小**：
  - 改 `TileSize` 仍会把所有路面 tile 重写一遍（归属规则变了）；
  - 新旧两套 tile 在重叠处会把同一段路（和贴花）画两遍，直到旧的被覆盖完；
  - 小范围调整只重写受影响格，没做。

### 4.3 GPU 网格层（原 `Review_GpuMeshTightening.md` 还没做的条目）

| # | 问题 | 改法 | 状态 |
| --- | --- | --- | --- |
| M2 | 每个 batch、每个视图一份动态 primitive UB，GPU-Scene 多传动态 primitive，Custom Primitive Data 读不到 | 光栅批次直接用代理自己的 GPU-Scene 槽 | **11-26 实测不值得为性能做**（H8，`Saved/CityEditGpu_Wave9/H8/Measure/Runs/20261126_104350_m2`）：每个 batch 每个视图只省 5–11 µs CPU、2 µs GPU、784 B，约是这个 batch 自身开销的 3–7%；Palmsland 的 784 个路 tile 静置后都冻结成 Nanite，走不到这条路。只在未冻结的 GPU 网格需要读 Custom Primitive Data 时才有理由做 |

M1、M3、M4、M6 和审查条目 G3-01、05、08、27、36、42 由第六轮 M6 做完（11-21），规则在 `CSMesh.h` 开头：
- 只改颜色的编辑不重建 BLAS、不让 VSM 失效；
- 回读走一次 flush；
- 没绑渲染组件的网格不回读镜像；
- RT 泵先比序号再收集；
- 删了代理的自持 buffer 模式。

注意：工程的 `DefaultEngine.ini` 11-16 起关了硬件光追（`r.RayTracing=False`），按现在的配置 BLAS 那部分不运行。

[代码冗余审查](Docs/Review_CodeRedundancy.md) 里与网格层有关、复核仍在的条目：

- B9：实例交接一律重传基础网格；
- B4c：材质排序后段内三角序不可复现，只有要求烘焙逐字节可复现时才处理；
- B10：哈希收尾多份手抄。

实例剔除的遗留在 `CSGpuInstancedMeshComponent.h`。

## 5. 顺序与验收

| 批 | 内容 | 估计 | 主要测量 |
| --- | --- | --- | --- |
| 1 | A1–A10 | 4–6 天（A1 约 2 天） | 涂台地每笔游戏线程 33 → < 3 ms；拖路每轮 72 → < 20 ms；改属性场不再整轮重排 |
| 2 | B1–B4（B5、B7 已随 G2、G1 落地，B6 11-24 随第八轮落地） | 8–10 天（B4 的 GPU 版另算 3–4 天） | 拖路编辑到落地的 tick 数；贴花落地帧；台地矢量化 < 5 ms / 收笔 |
| 3 | C1（方案一）、C2、C3–C7（C3 用户 11-30 改为先做、12-06 落地，C7 11-24 随第八轮落地） | 每项 2–5 天；C4 先做（交通一直跑），其余按第 6 节的回答排 | 改设置后整图重排不再卡帧；松手帧只出耗时报告、不设门槛（用户 12-04）；交通每帧游戏线程 < 0.5 ms |
| 底座 | 4.1 配额（12-07 改为按需加上限，见 4.1）、4.2 烘焙分组、4.3 M1–M6 | 随批次穿插：4.3 的 M3、M5、M6 跟第 1 批 | 每帧 GPU 时间上限 |

每批的共同验收：

- 输出逐项不变（同 3.1）；
- `City.*`、`Tiles.*` 全过；
- 交互路径阻塞计数为 0；
- 在 Palmsland 与 `L_NCCornerTest` 上按 2.1 复测。

测量注意：编辑器在后台时帧被钳到 125 ms、actor 不 tick，启动时要关后台降频；另一个编辑器占着显存时，Palmsland 会被 `MinFreeVideoMemory` 门限卡住。

执行（11-18 起，用户：用 subagent 执行迁移）：

- 第一批分三个包并行：台地 / 地面（A1、A2、A4），预览 / 网格层（A8、A9、M3、M5），楼宇 / 楼带（A5、A6、A7、A10、A11）。
- 各包只改自己的文件，不整体编译、不开编辑器；着色器先改副本（`Saved/CityEditGpu_Wave1/`）。
- 三个包做完后，由一个集成步骤把着色器换进去、整体编译、跑 `City.*` / `Tiles.*`。
- A3 要用台地包改过的通知，等它做完再做。
- 11-18 调整：A11 撤销（CPU 判脏），A6 撤销（同上，只留 C27 的合并）。
- 11-18 集成：
  - 编译一次过。
  - 整个插件 406 条测试过 402 条，失败的只有已知 4 条：浅水 `Downhill`、`SourceSpread`，藤蔓 `StrandMatchesRecords`、`TubePath`。
  - 改过的 17 个着色器类型都确认重编了。
  - 第一批落地的是 A4、A5、A7、A8、A9、A10，加上 4.3 的 M1 第二档、M3 主体、M5，说明都写在各自主头文件开头；A1、A2 先放进了 CPU 过渡版。都没提交。
  - 没量 3.1 的验收耗时，也没跑房子演示回归。
- 11-18 实测（小关卡，离屏、关后台降频，各跑一次；数据在 `Saved/CityEditGpu_Wave1/Measure/`）：
  - **涂台地，`L_NCCornerTest`**：
    - 每落一笔 0.2–1.1 ms，原来是 63 ms。
    - 收笔那一帧 74–83 ms，其中 65–72 ms 是剩下的那次整图矢量化。
    - 收笔后那次构建 10–16 ms，原来 33 ms。
    - 松手到出网格反而变慢：只改 3–4 个 tile 时 94–127 ms，原来 62–72 ms。原因是矢量化挪到了松手之后，等 B4 解决。
  - **拖路，`L_RoadTierMini`**：
    - 每轮游戏线程 17–24 ms，大头是楼宇布局 11–15.5 ms。
    - 约 78% 的路面 tile 写入是原地写。
    - 每 4 帧有一帧卡在 GPU 上，62–78 ms，是已知的路面细分开销。
    - 停手后的预览：地面关 10.1 ms、开 11.3 ms。
  - 两处的阻塞 flush 都是 0。
  - **房子演示回归**：227 / 26，和 10-23、11-13 一样。少的那 1 条只在 House_Demo 抽到较小的 GUID 时才跑，不是退化。
- 实测发现、还没解决的问题：
  - **地面重写面太宽**（一笔碰 3–4 个 tile，重写 39 个）：原因是矢量化不局部，见 3.4，归 B4。
  - **拖动时有两个路面 tile 的组件反复销毁重建**：路的中点跨了 tile 边界。没看画面。
- 11-19 第二次集成（G1、G2，加上「只有路变了才刷新整网预览」的修复）：
  - 编译一次过，不用改代码。
  - 全量 412 条过 407 条：已知的 4 条，加上新测试 `City.GroundResident` 的一条。
  - 新测试 `City.FieldResident`、`City.FieldBrushGpu`、`Tiles.PreviewOnlyForRoads` 都过。
  - `City.FacadeField` 被 G1 弄红：显存用量改成按整个池算（含首次扩容多出的 16 个空槽），断言的上限跟着改了。
  - `City.GroundResident` 剩下的那条：tile (1, 1) 两份地面网格有一个三角形对不上（427 对 427），是地面网格 pass 本身每次跑的三角剖分不完全一样，不是 G2 的问题。第三轮已修好，原因和改法写在 `CSCityGround.h` 开头。
  - 那个测试原来的三角形匹配允许对方任意一个角，同一份网格跟自己比都有 23 个对不上，已改成角一一对应。
  - 删了没人用的 `CSCity::MakeFacadeField`。
  - 没跑房子演示回归，没复测耗时。日志在 `Saved/CityEditGpu_Wave1/Tests/wave2_*`。
- 11-19 第三次集成。第三轮四个包并行写：F 属性场与地图（G4，附属物和框选上 GPU）、G 地面判脏（G3，路面输入增量，地面网格确定化）、V 台地矢量化（B4 的 CPU 按 tile 版）、C 交通（C4）。
  - 编译一次过，不用改代码。换入 6 个着色器（改 3 个、新 3 个），用 F 的脚本生成了地图材质 `M_CityFieldMap`。
  - 全量 431 条过 425 条：已知的 4 条，加两条新的。`City.GroundResident` 已过。
    - `City.TerraceTileCorners`：三层交汇点落在 tile 边界上时，链端在对面没找到搭档。
    - `Traffic.Network`：真路网上没有一辆车换过车道；挪一条路后，一辆车都没留下。
  - 集成时改的：
    - F 的三个测试补了回读栅栏。
    - 地图预览的组件在笔划中途创建时会调 `Modify`，把笔划提前切断；加了守卫。
    - `City.GroundDirtyGpu` 先让上一项的预览收尾，免得第二次扫描冲掉要比的列表。
  - `ValidateTrafficBridge.py` 改成读 GPU 的车数。桥墩那半新测试没覆盖，所以留着；在 Template_Default 上 32 项全过。
  - 没跑房子演示回归，没测耗时。日志在 `Saved/CityEditGpu_Wave3/Integration/`。
- 集成后交回原包修（11-19）。修完整体复测：全量 431 条过 427 条，只剩已知的 4 条。房子演示回归 228 / 26，失败的 26 条和 11-18 相同；多过的一条只在 House_Demo 先被抽到时才跑。日志在 `Saved/CityEditGpu_Wave3/Final/`。小关卡上的耗时补测在跑。各包修的：
  - C 已修好：路被切成几段时，段与段之间有一条不到 1 cm 的连接车道，它被当成不能开，车开到段尾就离开了路网（CPU 旧版也这样）。现在段尾直接接到下一段；新车改放在车道 12.4 m 处，免得堵住后面路口进来的车。`Traffic.*` 10 条全过；游戏线程每帧中位约 0.003 ms，64 辆和 4,096 辆一样。路口要不要放宽见第 6 节第 8 条。
  - V 已修好：那条是测试的辅助函数误报。两处切角缺口也补上了，原来靠近 tile 角会留下小于 90° 的角、靠近边界切得不到 3 m 宽。现在跨边界的尖点先在格子上按整图的规则切，3 m 宽；碰到它的每个 tile 都从共享的格子算出同一刀。`City.Terrace*`、`City.Ground*` 23 条全过。剩下的都少见：
    - 尖于约 14° 的细长尖、边长不到约 4 m 的尖，靠近边界时只由尖头所在的 tile 自己切，可能切不足 3 m；尖头正好在边界上时不切；
    - 正好在边界穿越处、86.5–89.5° 的角不切；
    - 斜对角接触点不切：两块各自闭合，不当尖角（设计如此，是给 V 包的要求，不是用户定的）。
  - F 已改：集成时加的守卫保留；预览组件的指针改标 `NonTransactional`，组件加 `RF_TextExportTransient`；`City.FieldMapPreview` 加了撤销、重做后的检查，已过。
- 11-19 小关卡补测（数据在 `Saved/CityEditGpu_Wave3/Measure/`）。当时另一个工程的批量导入和 Lycoris 编辑器一直在跑，拖路的耗时不能和 11-18 比：
  - **拖路，`L_RoadTierMini`**（逐帧拆分、每轮花在哪、松手以后、计划里能省掉的，画在 [RoadDrag_Timing.svg](RoadDrag_Timing.svg)）：
    - 每轮游戏线程 34–48 ms。其中楼宇布局跟着翻了一倍，第二、三轮都没动它，说明是机器负载，不是退化。
    - 路面 tile 原地写 79%，阻塞 flush 0。
    - 地面开着、什么都没画时，停手后的预览帧多约 6.8 ms（`UpdateGroundShapes` 4.1、`WriteGroundTiles` 1.5、路面常驻输入 1.2），归 C3。
  - **地面 GPU 判脏，`L_NCCornerTest`，ProfileGPU**：
    - 开关卡 58 个 tile：0.26 ms。
    - 改一条路 8–12 个 tile：0.35 ms，几乎不随 tile 数涨。
    - 改一条路时，候选 8 个、判脏 8 个、写 8 个。
  - **交通**：
    - 游戏线程每帧中位 0.004 ms（256 辆、4,096 辆一样），验收「< 0.5 ms」达到。
    - GPU 一步 0.04 ms，整套 0.07–0.08 ms。
    - 要 4,096 辆时，20 s 后只开出 416 辆。
  - **新问题，交回 C，11-20 已修**：交通默认开以后，每次开关卡多 5 次阻塞 flush（11-18 是 0），首次启动交通的那一帧游戏线程 15 ms 到 1.48 s；改车数也是 5 次 flush、一帧 16–46 ms。
    - 原因：交通自己等渲染线程建缓冲区 1 次；实例组件给不带 Nanite 的引擎方块自建网格 4 次。
    - 改法：缓冲区按 4,096 辆一次建好，不等；改车数不再碰缓冲区；默认车改用开了 Nanite 的方块 `Content/CSRoadNet/Traffic/SM_TrafficBox`（新资产，还没入库，要和代码一起走）。
    - 现在开关卡、改车数、隐藏再显示、4,096 辆跑一分钟，阻塞都是 0。`Traffic.*` 11 条全过，新加了 `Traffic.NoWait`。
    - 要 4,096 辆只开出 416 辆，是小图上刷车规则的上限，不是 bug。
    - 还没看过开 Nanite 之后车的样子；`Tiles.NoWait` 和地面判脏测试里也会建交通组件，要等全套复测。
  - **同步事故**：18:00 同步盘把另一台机器上布料会话写的两个临时占位同步了过来（一个什么都不做的 `CSCityFieldBrush.usf`，一个桩版的 `CSRoadNetworkActor.cpp`），本机的真文件被挤成了冲突副本。已经按同步规则恢复，两边原件备份在 `Saved/CityEditGpu_Wave3/SyncConflict_1800/`。
  - **涂台地，`L_NCCornerTest`**（恢复后补测，数据在 `Measure/strokes/`）：
    - 每落一笔 0.04–0.13 ms，11-18 是 0.2–1.1 ms；收笔那帧 8.6–10.4 ms，11-18 是 74–83 ms。
    - 整图矢量化挪到了读回落地的那帧（收笔后两帧）：那帧 77–97 ms，其中 `TerraceChains` 67–81 ms，等 B4 接线。
    - 收笔到出网格：3–4 个 tile 变了时 124–171 ms，比 11-18 的 94–127 ms 慢，多了两帧读回和判脏往返。
    - 每一笔 58 个 tile 都是候选；拖着画的笔判脏 39 个、写 39 个，和 11-18 一样。指纹里有台地边在槽位里的顺序，所以这 39 个很可能是整图重排后边换了顺序、几何没变，还没证实。B4 接线后没碰到的 tile 链不变，这个会消失。
    - GPU：落笔 `FieldDabCS` 约 0.006 ms，地图预览 0.18 ms，判脏扫描 0.32 ms；地面网格的计数 pass 每个 tile 1.2–1.4 ms，有一个 tile 是 14 ms（没查）。
    - **新问题，交回 F，11-20 已修**：
      - 预览缓冲区扩容的那两笔，阻塞 flush 加 4，`GrowMapPreview` 还直接调了一次 `FlushRenderingCommands`；编辑器启动后的第一笔冷建 PSO 等了 411 ms，那帧 460 ms。
      - 笔刷途中的预览填色画在所有东西上面，整个 128 m 的四页染成一块方块，收笔后突然消失。
      - 改法：预览不再用组件，改由地图自己的场景代理画，读 GPU 写的顶点 buffer。填色和地图的 tile 同材质、同高度、同深度规则、同颜色，台阶边和地图的线一样画在上面。扩容在渲染线程上建、不等；一开始就留够 16 页的量。属性场注册时在后台预热五个 compute 管线。
      - 结果：10 笔里任何 flush 都是 0（原来 10 次共 455 ms）；第一笔落笔后那帧 8.3 ms（原来 460 ms）。笔刷途中和收笔后的截图平均只差 2.0/255（原来 10.4/255），剩下的差别是途中画的是格子台阶、收笔后是拉直的轮廓。F 的 21 条测试全过，要等全套复测。
      - 集成时加的守卫、预览组件的 `NonTransactional` 都随组件一起删了。
- 11-20 修完后的全套复测：432 条过 428 条，只剩已知的 4 条；新的 `Traffic.NoWait`、`Tiles.NoWait`、地面判脏测试都过，着色器没有绑定错误。日志在 `Saved/CityEditGpu_Wave3/Final2/`。
  - 车现在是近白色的方块：`SM_TrafficBox` 用的是引擎的 `BasicShapeMaterial`（默认 0.9 灰）。以前的深灰其实是引擎缺省的 `WorldGridMaterial`，不是选过的样子。要换颜色，给路网的车辆材质设一个就行。
  - 今早同步盘又把另一台的旧 `CSRoadNetworkActor.cpp` 翻了回来、删了 `CSCityFieldBrush.usf`，已再次装回，备份在 `Saved/CityEditGpu_Wave3/SyncConflict_1120/`。那台机器收下新文件之前，可能还会再翻。
- 第四轮（11-20 起），四个包并行写，规则同第三轮：不编译不跑，只做单文件编译检查；着色器副本放 `Saved/CityEditGpu_Wave4/<包>/`；每次编译检查前先查同步盘有没有动文件；做完再统一集成。`CSRoadNetworkActor.h/.cpp` 三个包共用：各改各的函数段，头文件里各占一块，只用 Edit。
  - **W（B4 接线）**：按 tile 的台地矢量化接进属性场和地面；G3 只拿变了的台地 tile 外扩 4 格当候选；`FillEmptyTerraceCells`、`SetTerraceInPolygon` 改在 GPU 上写。管属性场、台地、地面这些文件，以及 `CSRoadNetworkActor.cpp` 的地面段。
  - **T（B4 的 GPU 版）**：按 `CSCityTerraceTiles.h` 里写好的 GPU 步骤实现，和 CPU 按 tile 版逐链对拍；这一轮不接线。只加新文件。
  - **L（C1 方案一）**：开局整网排一次楼块当底稿、常驻显存；编辑时在 GPU 上只投射、切割受影响的楼块；判脏用 G3 的指纹表，换掉路网楼块的 `HashBox`。管 `CSCityLayout.*` 和 `CSRoadNetworkActor.cpp` 的楼宇段；楼带、手放楼、悬空体量不动。
  - **R（B1）**：路面检测的指纹在 GPU 上算、比，只回读脏 tile 表，去掉 CPU 的 `TileOutput` 哈希和只为它回读的边表、节点表。管 `CSRoadTiles.*` 和 `CSRoadNetworkActor.cpp` 的路面段（`WriteMeshes` 除外）。
  - **M（B8，11-20 用户在分叉会话里排进来）**：先用现有二进制在 `L_RoadTierMini` 上用 ProfileGPU 复测拖路时的长帧，再把一轮里所有 tile 的路口细分合成一次 dispatch、按层并行、复用计数免掉第二遍。管 `CSRoadGpuMesh.*`、`CSRoadMesh.usf`、`CSRoadRefine.ush` 和 `WriteMeshes`。
- 11-20 第四次集成：
  - 编译一次过，共用的 `CSRoadNetworkActor.*` 没有冲突；6 个着色器换入（改 3 个、新 3 个），48 个新改的着色器类型都编过，没有绑定错误。T 的切角 pass 首次编译各要约 40 s。
  - 全量 447 条过 442 条：已知的 4 条，加 `City.LotsGpuDeterminism`。它的毛病在测试本身：楼块 id 由样条的路径名哈希而来，同一个世界里的两个路网 id 永远不同。L 改成同一个路网前后两遍（中间开关一次 Batch Buildings 重排底稿）逐位比对，楼块相关 13 条和另外 7 条批量楼测试都过；全套还没重跑。
  - 集成时修的：
    - L 的上传里一条路删了、另一条加进同一个槽位时，两次写同一槽位会抢，删掉的那条可能赢，新路就不算障碍。集成时先改成上传前每个槽位只留最后一次写；L 随后从源头改了：同一次上传里一个槽位只有一条记录，再写就原地替换（`FLotsUpload::Write`），集成时加的那段已删。
    - R 的 `Tiles.DirtyGpu` 按组件名找 tile，引擎会给组件名重新编号，改成按 `FrozenName` 找。
  - 房子演示回归 228 / 26，每一节都和 11-19 一样。
  - 全套从约 312 s 涨到约 416 s，大头是 `City.TerraceTilesGpuDeterminism`（约 39 s）。
  - 日志在 `Saved/CityEditGpu_Wave4/Integration/`。
- 11-20 第四轮补测（小关卡，另一个工程的编辑器和批量导入一直在跑；数据和截图在 `Saved/CityEditGpu_Wave4/Measure/`）：
  - **拖路，`L_RoadTierMini`**：
    - 每轮游戏线程从 34.3 ms 降到约 11 ms，其中楼宇段从 20–27 ms 降到 0.5–1.3 ms；拖动中的帧中位约 16.5 ms，最长 22.7–26.7 ms，没有一帧超过 33 ms（11-19 有 15 帧超过，最长约 100 ms）。
    - 每 4 帧的 GPU 长帧从 78–86 ms 降到 12.6–13.9 ms：细分每轮只跑一次，共 0.45 ms；剩下的大头是贴花贴合 5.8–6.2 ms（B3）；楼块推导 0.72 ms。
    - 改路后第 4 个 tick 写路面 tile、第 5 个落地，和 11-19 稳定后的节奏一样；楼在第 2–3 个 tick 落地，比路面早。阻塞 flush 0，路面 tile 原地写 79%。
    - 截图：只有被挪那段路尽头旁边的一栋楼被切短（约 23 m → 11 m），没有重叠或怪形状；挪回后和开始时完全一样。这次拖动没碰到「投射到新路缘」的情况。
  - **涂台地，`L_NCCornerTest`**：
    - 读回落地那帧从 77–97 ms 降到 20–45 ms；其中台地轮廓重算 10–13 ms（tile 中间的笔）、27–33 ms（tile 角上的笔），还没到「每笔 < 5 ms」，等 B4 的 GPU 版接线。
    - 候选从 58 个降到 9–16 个，写入从 39 个降到 3–5 个；收笔到出网格 71–151 ms；阻塞 flush 0。
    - 截图：tile 边界处的台地边连续，没有折角或缝。当时看起来台地西端的三层交汇处多出约 1 m 旧台地边、在台地顶上立成一道薄墙；W 复查后确认不是 bug：
      - 缓存的 tile 与全部重算逐个相同，交汇点与整图版逐点相同，地面的边与轮廓一致；
      - 「多出的边」是同一个点画在两个高度：切角线画在 10 cm，台地轮廓画在 2.35 m，相机在 31.5 m 高处斜看，屏幕上就错开约 1 m；地图的线又画在所有东西上面，所以低的那条压在台地上；
      - 「薄墙」那张图其实是台地东端，是 11-13 切角规则留下的 75 cm 真台阶；
      - 东南角一个交汇点上，按 tile 版和整图版切的方向不同（两种都是直角），是按 tile 版本身的做法，没细查。
      - W 顺手把 `BuildMapLines` 改成每次重新建线（以前读地图自己的缓存，`City.TerraceStrokeMap` 等于自己比自己），并加了 `City.TerraceStrokeJunctions`，按这次的笔复现、逐层核对。
    - 台地轮廓重算的 10–33 ms：耗时跟重算的 tile 数走（中间 9 个、角上 16 个）。每个 tile 先拷一块 430 × 430 格的窗口，同一批格子最多被读 9 遍。W 估计改成每次重算共用一个窗口、并把窗口缩到每个 tile 真正要读的范围，能快 2–4 倍，结果不变。要先加计时、抓一次 Insights 再定；还没动。
  - 16:48 机器重启过，zenserver 已按备忘重新拉起。
- 11-20 第四轮收尾后全套复测：448 条过 444 条，只剩已知的 4 条（`City.LotsGpuDeterminism` 已过，新加 `City.TerraceStrokeJunctions` 也过）。日志在 `Saved/CityEditGpu_Wave4/Final/`。
- 第五轮（11-20 18:25 起，只排不需要用户拍板的项，规则同第四轮，共用规则写在 `Saved/CityEditGpu_Wave5/RULES.md`）：
  - **X（B4 的 GPU 版接线）**：用 T 写好的 GPU 版替掉 `TerraceChains` 里的 CPU `Recompute`（只含画过格子的页表、`FTerraceTileCache` 的写入口；切角格子直接在 GPU 上写进页）。目标：读回那帧的台地轮廓从 10–33 ms 降到 < 5 ms。
  - **D（B3 贴花上 GPU）**：贴花实例在 GPU 上写进 `UCSGpuInstancedMeshComponent`，去掉每个 tile 走整个子图建贴花和 ISM 操作；之后开着标线也能省掉边表、节点表回读。目标：拖路时 GPU 那帧剩下的约 6 ms 贴花贴合大头。
  - **S（B2 tile 子集在 GPU 上选）**：组合网格全网只传一次，tile 子集在 GPU 上从常驻几何选；顺带查拖动时两个路面 tile 组件反复销毁重建（11-18 起的已知问题）。目标：写路面 tile 那个 tick 的 4.5–5.5 ms。
  - **N（C6）**：Nanite 替身组件改成有事才 tick。
  - 需要用户拍板、这一轮不碰的：第 6 节第 3、6、9、10、11 条。
- 11-20 第五次集成（21:00 起，日志在 `Saved/CityEditGpu_Wave5/Integration/`）：
  - 补丁都打上，编译通过。换入了这些着色器，换之前的版本备份在 `Saved/CityEditGpu_Wave5/backup_live/`：
    - X 的 `CSCityTerraceTiles.usf`；
    - S 的 `CSRoadMesh.usf` 和 `CSRoadRefine.ush`；
    - D 的 `CSRoadDecal.usf`。
  - 全量测试在台地 GPU 路径关着时跑，450 条过 445 条：已知的 4 条没过，另外 `Tiles.Subgraph` 没过。台地 GPU 的 5 条测试单独跑，过了 4 条。
  - 房子演示回归 228 / 26，和以前一样。屏幕上看贴花正常。
  - 集成时修了 `Tiles.DetectTicks`：关掉标线后，贴花池在下一个 tick 放掉组件，每个组件阻塞 flush 一次，这张路网是 9 次。测试改成先过完这个 tick，再量编辑。
  - **台地 GPU 路径两次卡死 GPU（21:03、21:36）。**
    - 触发：`City.FieldPolygonFillGpu` 撤销、再重做「Set Terrace In Polygon」后，第二个 `CSCityTerraceTiles` 图卡住。
    - 约 1 分钟后设备被移除（`DXGI_ERROR_DEVICE_HUNG`），这一分钟里整个屏幕都卡着。
    - 处理：`CSCity.TerraceTilesGpu` 默认先改成 0，走 CPU。修好并在硬件上验过之后再改回 1。
    - X 22:54 已修好，查清和修法如下：
      - 原因：`TTSquareCS` 是一个 GPU 线程切一整个 tile 的角。那个测试的填充是五层、一格宽的斜条纹，切出成千上万的小块；切角合并每合并一次就重建一遍链端表，工作量按小块数的平方涨。离线用 C++ 跑着色器复现：第二个图里一个 504 格的 tile 要转 990,845,573 圈。CPU 一个核上 2.2 s，GPU 单线程每圈 0.6–0.9 µs，要几分钟，于是撞上本机 60 s 的超时。
      - 修法：94 个随数据走的循环都计圈，上限按 tile 格数算。超了就停、置标志，CPU 读回后记一条 Error，这些 tile 改由 CPU 算。上限多少、哪些形状会超，写在 `CSCityTerraceTilesGpu.h` 开头。
      - 第一次上真机时，编辑器启动就失败：多加的计数 buffer 让一个入口用到 17 个 UAV，上限是 16。X 立刻换回旧着色器，再把那次写挪到读回 pass。
      - 真机带 `-gpucrashdebugging` 跑了三次：9/9、10/10、10/10，没再卡死。填充那次超上限，0.65 s 就回来了。
      - 新测试 `City.TerraceTilesGpuWorkCap`。`CSCity.TerraceTilesGpu` 默认值已改回 1。
      - 新问题：504 格的 tile（252 m，路网的默认值）上，大形状一次要 0.2–0.3 s 的 GPU 时间，原先估的是 0.3–0.6 ms。这段时间整帧都等着。补测会在 `L_NCCornerTest` 上分开量 GPU 路径开和关，看真实的笔要多久，再定默认值。
  - 还没过的：
    - X：`City.TerraceOutlinesGpu` 一处计数。收笔前「一个都没算」期望是 1，实际是 2。已查清，是测试写错了：按设计，地图在台地结果落地那一帧、在属性场自己的 tick 里取轮廓，测试却以为自己的读取先到。已改成数所有 tick 加上读者，现在通过。
    - D：36 个 tile 的大路网上，分 tile 建的贴花和整网建的相比，有 106–130 个实例不一样。22:19 已修好：
      - 不一样的是两边各 53 个。它们属于十来块贴合网格，大多是一条街上的路口连接件，外加那条人行横道。每块各有一个网格点正好压在面的边上：整网建时算成落在面外，整块画成 6 列；分 tile 时算成落在面上，整块拟合成 1 列。
      - 根因：分 tile 那轮从一个着色器变体存下的角点拟合，整网则从网格里读角点。编译器对这两个变体的变换和投影取整不同，最多差 3e-8 m。
      - 修法：`CSRoadDecal.usf` 里角点、法线、过滤和投影的计算都标成 `precise`，两边逐位相同。`Decals.GpuInstances` 改成要求逐位一致（14,217 个点，0 处不同）。
      - 顺带：关标线时放掉贴花组件不再阻塞，先注销、再用 `UCSMesh::ReleaseDeferred` 不等待地放掉、最后销毁。`Tiles.DetectTicks` 那个 tick 现在要求 0 次等待。
      - `Tiles.*`、`Decals.*` 18 条全过；另外 129 条只有已知的藤蔓 2 条没过。
  - S、N 已过，D、X 已修好。D 修完后跑了一遍全套（不含台地 GPU 的 5 条）：450 条过 446 条，只剩已知的 4 条，日志在 `Integration/post_D/`。X 修完后开着 GPU 路径跑了全套（23:00，`Integration/post_X_full/`）：456 条过 451 条，除了已知的 4 条，`Tiles.PreviewOnlyForRoads` 也没过。这条关着 GPU 路径时是过的，现象是改台地、画小路、挪小路、挪路、改桥墩间距之后，路网已经算成「静置」，预览少做一次（期望 2 次，实际 1 次）。疑点：GPU 路径下，台地结果还在路上时，路网在等它，没有在测试预期的那个 tick 干活。11-21 01:00 交回 X，01:20 修好，是接线写错了，不是测试：路网在 `IsReadbackPending(World)` 为真时按住不建，这个调用本来会自己把属性场读回的格子落地；X 的接线却把台地结果的落地留给了另一个 ticker，只 tick 路网的测试从来不跑它。现在 `IsReadbackPending` 也会去收台地结果（不等待）。GPU 路径开时 49 条、默认 0 时 56 条相关测试全过。第五轮最后一遍全套（01:33）：456 条过 452 条，只剩已知的 4 条，日志在 `Integration/final_w5/`，第五轮收尾。小关卡补测 22:30 开始：拖路量 S、D、N，涂台地量 GPU 路径开和关；23:16 被用量上限打断，01:00 续上。
- 11-20 第五轮小关卡补测（8 次编辑器运行，都用 22:52 的 DLL，没有卡死或超过 2 s 的帧，数据在 `Saved/CityEditGpu_Wave5/Measure/`）：
  - 拖路（`L_RoadTierMini`）：S、D、N 都达到或超过目标，数字写在 3.2 和 3.3。截图里人行横道、路口连接件和第四轮逐个相同，拖动中标线跟着路走。`precise` 的代价测不出：相关 kernel 指令多 0–1.7%，接收面那步每个 tile 0.027 ms，和没加时一样。
  - 涂台地（`L_NCCornerTest`，每次 12 笔，GPU 路径开和关各一次）：
    - GPU 路径开时，读回那帧只剩 6.7–8.1 ms（轮廓 0.14–0.19 ms），但 `CSCityTerraceTiles` 一次 41–47 ms，最长的帧 35–43 ms，收笔到出网格 99–141 ms。
    - GPU 路径关时，最长的帧 21–34 ms，收笔到出网格 59–114 ms。
    - 结论：GPU 路径在这一关对用户更卡，默认值改回 0（X 11-21 01:20 已改，理由写在 CVar 注释里）。
    - 两边格子逐格相同（每笔后查 1681 格），但 GPU 版的轮廓总比 CPU 版少 2 个角，开关卡时就这样。X 离线查了：全在 tile (−1, 0) 里，一条链上 GPU 版是一条竖边、CPU 版是两条斜边，另一条链少一个角；关掉平局规则、改用双精度结果也一样，所以不是取整误差，要么是移植的拟合对这种长的、由路切出来的边判得不同，要么是精确平局按运算顺序判的。还没查清。
    - 地图上那条细缝只在 CPU 版和第四轮的截图里有。那附近两边的轮廓完全相同，所以缝出在用轮廓画出来的东西上（地面或地图），第四轮就有，不是这一轮引入的。
- 第六轮（11-21 01:38 起，三个包并行，共用规则写在 `Saved/CityEditGpu_Wave6/RULES.md`）：X6 = 下面的 B4 ①；G6 = B4 ②、3.4 的两条和那条细缝；M6 = 4.3 的 M1、M3、M4、M6 和审查条目 G3-01。M2 这一轮不做。这些项都不用用户拍板，第 6 节那几条仍然不碰。集成之后 X6 带编译权限在 `L_NCCornerTest` 上调速，再做小关卡补测。
  - 11-21 三个包都交了（都只做单文件编译检查，没整体编译、没上机），15:58 起集成：
    - M6（13:27）：
      - M1：只改颜色的编辑不再重建 BLAS、不让 VSM 失效。做法是编辑声明「只写顶点属性」，再由 RDG 核实没有 pass 写过位置、索引、间接参数或计数。用了 WPO、位移或像素深度偏移的材质照旧让阴影失效。
      - M3：两份手抄回读改走一次 flush 的共用回读。求包围盒从 3 次 flush 降到 2 次，采点从 2 次降到 1 次。
      - M4：没绑渲染组件的网格（实例叶子、布尔和截面的中间网格）不再回读 draw-args 镜像，RT 泵先比序号再收集。
      - M6 和 G3-01：删掉代理的自持 buffer 模式，审查条目 G3-08、27、36、42 一起做了。
      - 新测试 4 条。
    - G6（13:45）：
      - 地面五类输入都按「主人」增量换：路按路，台地边按台地 tile，楼块按楼 dirty tile，小路按 actor。
      - 每个 tile 的索引改由 `GroundResidentIndexCS` 在 GPU 上计数、求前缀和、散写；每个元素的范围和每个 tile 的条数仍在 CPU 上算，因为地面 pass 拿它们当参数。
      - 3.4 那个问题的答案：是的，C1 之后拖路时每轮都整份重做楼块、扫所有画过的 tile。现在只扫这次碰到的。
      - 新测试 3 条。
      - 细缝的判断：不是输入或 pass 的问题。分辨率一高它就几乎没了，像是沿硬边的阴影采样，补测时关掉 VSM 重拍确认。
    - X6（15:55）：
      - 2 个角的差别是已记录的第一种平局：凸起最远点恰好离线 0.7 格，CPU 双精度算成稍大于 0.7，GPU 按精确值。X6 给了补丁，让 CPU 的容差判断留 1e-9 的余量；打上后整关两边逐链相同。集成时打上，测试有平局以外的变化就撤回。
      - 提速：FitSplit 一条链一个线程组，Cut 一个切口一组 8 条线程，Square 每个 tile 单独一个 wave。离线按真实线程和屏障跑，输出与第五轮相同。按离线圈数估，这一关一笔从实测 41–47 ms 降到约 8–10 ms，还没上机量。
      - Square 按互不重叠的轮次切、异步计算队列，这一轮没做。
    - 集成（16:15）：
      - 编译一次过，两个暂存着色器换入，两个补丁都打上。
      - 全量两遍 457/452、457/453：新的 7 条测试全过；CPU 台地测试打了平局补丁后全过，补丁留着。
      - 第一遍多挂了一条 `Ground.ResizeKeepsPaintedContent`，是偶发：笔刷编辑的完成回调在扩容那次 flush 里跑，游戏线程读网格的流列表时，渲染线程正在重建它。这段代码改之前就是这样，M6 让它更容易撞上。16:18 交回 M6，16:29 修好：flush 等待期间排上来的完成回调先按住，等 flush 返回、渲染线程那边的扩容做完再跑；顺序和 flush 次数都不变，规则写在 `CSMesh.h` 开头。`Ground.*` 连跑 5 遍都过，网格层 49 条全过，新加测试 `GpuMeshObject.AsyncLandingOutsideFlush`。
      - 房子演示回归 228/26，和第五轮相同；另一遍 229/25，是一条窗户检查时过时不过。
      - 台地 GPU 测试 6 条当时没跑：机器上一直开着用户的 Steam 游戏，另一个会话也在跑 Godot 自测。18:48 游戏关了以后在真机上跑，6 条全过，没有卡死（带 `-gpucrashdebugging`）。18:50 起 X6 上机调速：先在 `L_NCCornerTest` 上量 GPU 路径开和关，需要的话再调，只有最长帧、收笔到出网格都不比 CPU 路径差、轮廓一致时才把默认值改成 1。之后补测 G6、M6 的收益，并关掉 VSM 重拍那条细缝。
      - X6 调速结果（19:51）：
        - 台地图从 41–47 ms 降到 8.0–8.4 ms（FitSplit 1.8、Square 1.9–2.0、CutFind 1.3–1.5、Cut 0.8 ms 等）。
        - 最长帧 20–28 ms，比 CPU 路径的 21–34 ms 好。
        - 12 笔轮廓逐格逐角与 CPU 相同，平局补丁起作用了。
        - 但 tile 中间的笔，网格要晚一帧（GPU 第 +3 帧落地，CPU 第 +2 帧）：这次运行排在那一帧的场景后面才上 GPU，收笔后 13–16 ms 才算完，赶不上第 +2 帧路网的 tick。所以默认值仍是 0。
      - 19:55 让 X6 再做一小轮：把这次运行排到那一帧的场景前面。三条都满足就把默认值改成 1，否则停在这里。同时补测 agent 量 G6、M6 的收益和那条细缝。
      - 第二小轮结果（20:50）：
        - 排不到更前面了。收笔发生在一帧的末尾，那一帧的场景已经排进去；这次运行本来就是收笔后第一个排的，只能跟在场景后面。
        - 试过另一种：在场景算完可见性后就去收台地结果。12 笔里 8 笔能早一个 tick 落地，路网在 18–23 ms 开建，原来是 27–28 ms。但那段时间另一个会话的 Godot 一直开着，后来用户又开了游戏，数字不干净，所以先撤回，代码留在 `X6/Tune2/` 里。
        - 默认值仍是 0。剩下要做的是把整张图压到约 4–5 ms 以内。
        - 下一步：GPU 空闲时把「可见性后收结果」那版干净地量一次，三条都满足就改成 1；不满足再请用户定，是接受 tile 中间的笔晚一帧，还是继续压缩。
      - 干净实测（11-22 02:51，没有别的程序占 GPU 时各跑两遍；下面是「可见性后收结果」版对 CPU 路径）：
        - 最长帧 25.2 ms 对 35.6 ms。
        - tile 角上的笔：第一块网格 87.6 ms 对 96.3 ms，最后一块 104.8 ms 对 119.1 ms。
        - tile 中间的笔：第一块 75.0 ms 对 79.0 ms，最后一块 102.6 ms 对 102.2 ms。
        - 轮廓 12 笔全同。
        - 只有中间最后一块晚了 0.4 ms；另外对比现有 GPU 代码，角上第一块晚 2 ms，那是 8 笔里走地面慢路的笔数不同造成的，都在测量噪声内。
        - 我定（03:00）：按噪声算，这一版放回去，`CSCity.TerraceTilesGpu` 默认改成 1，X6 编译并跑台地 GPU 测试和 `City.Terrace*`、`City.Field*`、`City.Ground*`、`Tiles.*`。改 CVar 可以随时退回 CPU 路径。
        - 03:05 已改：台地轮廓默认在 GPU 上算，CPU 版留作对照和兜底，规则写在 `CSCityFieldActor.h`、`CSCityTerraceTilesGpu.h` 开头。台地 GPU 测试 6/6，台地、属性场、地面、tile 四组 60/60。代价：超过工作量上限的场（比如五层一格宽的斜条纹）平常编辑时也会在日志里报两条警告，然后改由 CPU 算。
        - 还能再省的：把整张图压到约 4–5 ms 以内（FitSplit、Square、CutFind 各 1.3–2 ms）。
    - 第六轮收尾（11-22 03:11）：全量 464 条过 460 条，只剩已知的 4 条；房子演示回归 228/26，与基线相同；日志在 `Saved/CityEditGpu_Wave6/Integration/final_w6/`。
    - 第六轮补测（11-22 04:00，数据在 `Saved/CityEditGpu_Wave6/Measure/`）：
      - 涂台地（`L_NCCornerTest`，CPU 路径）：每笔只增量换一份台地边，不再整份重做；这一步的 CPU 时间从约 0.29 ms 降到 0.06–0.15 ms。扫的地面 data 和第五轮一样是 9–16 个，第五轮涂台地本来就没有扫全部。
      - 拖路（`L_RoadTierMini`，楼宇按批量排）：每轮扫的地面 data 从 45 个降到 17–19 个，楼块按楼 dirty tile 增量换。
      - 网格层：工程现在关着硬件光追，所以按现在的配置量不到。强制打开后，静止时 0 次 BLAS 构建；拖动时只建变了的，第五轮是每帧 16 个全收集一遍。
      - 拖路没有变慢：每轮游戏线程 3.75–4.67 ms，写 tile 的 tick 0.94–1.11 ms，阻塞 flush 0，都在两轮之间的波动内。
      - 那条细缝：是 VSM 对烘成 Nanite 的地面投出的阴影，不是看得见的几何。关掉 VSM 或者不烘 Nanite 就没了；还不清楚是烘出来的网格在那条边上不一样，还是 VSM 采样 Nanite 的方式不同。暂不处理。
    - 第六轮结束。计划里不用用户拍板的大项基本做完了，剩下的要等第 6 节第 3、6、9、10、11 条和 B4 ③ 的答复。
    - 拖路和涂台地各阶段从最早一次实测到现在的耗时，画在 [CityEdit_StageTiming.svg](CityEdit_StageTiming.svg)（11-22）：每行一个阶段，对数毫秒横轴，标了一帧的预算。
- 11-22 用户新裁定：「台地被道路裁切后如果由两段需要保留最大段。」由 T7 包做，先交设计再动代码（`Saved/CityEditGpu_Wave7/`）。我的理解：车行路把一块台地切成几块时，只留面积最大的一块，其余几块归到周围那一层，做法同切尖角；涂的格子不动，路挪开或删掉后台地恢复完整。
  - 设计（13:52 我同意）：
    - 路底下的格子也被填了高度，按字面实现每条路都会切开它所在的层；在 `L_NCCornerTest` 上会掉层 23,900 m²。所以只有路面比台地顶高或低至少半个台阶（露出墙的地方）才算切开；贴着台地顶面走的路不算切。按这个算，那一关只掉 2 小块。
    - 每次算台地轮廓前先在 GPU 上做连通分量（并查集），算出要掉层的块，GPU 和 CPU 两条路都读这份结果；CVar `CSCity.TerraceRoadCut` 可关。
    - 改路时只要碰到画过的地，就和涂台地一样等一次台地结果，估计多一帧；切法变了时还要多一次约 8 ms 的轮廓重算。拖路会不会因此明显变慢，做完要量。
  - 实现时改了一处（我同意）：只是路变了时，路网不等台地结果，结果落地后再让切法变了的地面 data 重写，免得每轮拖路都多等。
  - 状态（11-22 17:56）：
    - 代码写完、编译通过，新的全局着色器在编辑器启动时编译正常。
    - 但用户的游戏从 13:14 一直开着，还没在真机上跑过任何测试，所以 `CSCity.TerraceRoadCut` 默认先是 0。
    - 等 GPU 空出来再让 T7 按 `Saved/CityEditGpu_Wave7/notes.md` 里的顺序跑：新测试、回归、拖路和涂台地开关各量一次、全量。全过了再改成 1。
    - 离线算，`L_NCCornerTest` 上这条规则只动一块 8 m² 的细条（6 层夹在 8 层里，归到 8 层）。
  - **B4 ①：GPU 版提速**，最先做。目标是 `L_NCCornerTest` 的笔几 ms 内跑完，GPU 时间低于它省下的 8–23 ms 游戏线程时间、收笔到出网格不比 CPU 版慢，做到了再把默认值改回 1。X 的做法：
    - FitSplit：一条链一个线程组，直线拟合用前缀和、任意一段 O(1)；找最差点用组内求最大；Refine 的分界点交替轮流挪；
    - Square：互不重叠的角一轮一起切，切口相互影响的地方保持 CPU 的顺序；链端表每合并一次就地更新，不再每次重建；只重扫变了的链；
    - Cut：一个切口一个线程组，每种试宽每格一条线程；
    - 再加一条：图放到异步计算队列上，剩下的耗时不再卡帧。
    - 约 1,500–2,000 行着色器，外加一个按真实线程和屏障跑的离线仿真。先查清那 2 个角的差别，再要求新版在所有测试场和这一关的格子上与 CPU 版逐链一致。
  - **B4 ②**：地面读的台地边改成按 tile 更新，CPU、GPU 两条路都要。GPU 版直接把边 buffer 交给地面 pass、不读回的那一半，等 B4 ① 之后再做；X 在 `CSCityTerraceTilesGpu.h` 里写了要怎么做。顺带查地图上那条细缝。
  - **3.4 的两条**：
    - 元素落在哪些 tile，改成在 GPU 上计数、求前缀和、散写；
    - 复核楼块改了时，地面是不是还全部当候选。
  - **4.3 网格层**：
    - M3：两处回读拷贝改用 `CSMesh.cpp` 的一次 flush 回读；
    - M4：常驻集加「需要镜像」开关，RT 泵先比序号；
    - M6：和 G3-01 一起改；
    - M1：剩下的那一条；
    - M2：先量，再定做不做。

- 第八轮（11-23 16:30 起）。用户：「继续执行gpu迁移，把剩下的工作做完」。开工前提交了回滚点 a713f38（PCGPlugins，没推送）。共用规则在 `Saved/CityEditGpu_Wave8/RULES.md`，agent 编号在同目录 `agents.txt`。
  - T8：修好 T7 那条 `City.TerraceRoadCutGpu`，实测后把默认值打开；做 B4 ③ 的斜交修直角（用户 11-23 定）。这一轮只有它能编译、上机。
  - F8：做 B6、C7，把手放楼的 `HashBox` 搬上 GPU。先交设计。
  - L8：做楼属性 buffer（第 6 节第 11 条），局部重排底稿也放 GPU（用户 11-23 定）。先交设计。
  - 留给第九轮：4.1 帧配额；4.2 烘焙分组和 M2 先实测；C5；楼带的楼块上 GPU。11-24 又加了两项：
    - 手放楼的 `FootprintSite` 上 GPU（见 3.4）；
    - 路切台地现在每轮对整池重算，改成只算碰到的范围。T8 的设计在 `Saved/CityEditGpu_Wave8/T8/StageBound_design.md`，约一天；小图上会退回整岛，只有大图见效。
  - 同一天又定了几条：
    - 第 6 节第 10 条，用户：「Rebuild 时整网重排，并且追加边界提示」，这部分归 L8；
    - 每块楼块 / 楼的外框提示：半透明方框，按屏幕深度渐隐，鼠标位置进 custom data，只在靠近时出现，这部分另开 H8；
    - 层数取块下出现最多的那个；
    - 第 9 条「之后再说」。
  - 17:4x 用户要求「先暂停所有内容在今晚9点重启」：四个包都在安全点停下。暂停前主会话把还没上过机的 `CSCity.TerraceRoadSquare` 默认值改成 0，T8 测过后再改回。
  - 20:19 用户要求「提前重启任务」，四个包从暂停点续上。
  - 11-24 上午四个包的代码全部集成进活树（a713f38 之后没提交）。
    - **10:34 在 N 卡上跑全套，第一条 `Assets.CustomRoads` 把整机卡死，用户硬重启**：GPU 楼块布局提交后游戏线程停 70 s；没有蓝屏、没有 TDR 记录。
    - 原因没找到：同一测试在 AMD 核显上通过；N 卡上把 111 条 CSCity 管线只编译不派发，12.8 s 编完，排除驱动编译。
    - 之后所有测试改在 AMD 核显上跑（`-graphicsadapter=1`，没接显示器）。四个包按卡死隐患清单（`Saved/CityEditGpu_Wave8/RULES.md` 末节）审了自己的着色器：数据定次数的循环全部封顶、一维派发超 65535 组改二维、浮点转整数先钳范围、新建的 Slots 缓冲清零。
    - 核显上全量 CSRoadNet **180 / 173**。剩下 7 条判为核显特有：`City.FieldPropsGpu`，以及 6 条贴花逐位比较（`Decals.GpuInstances`、5 条 `Tiles.*`；a713f38 以来贴花代码没动，快速数学下两家的舍入不同），要等 N 卡全套确认。另外 `City.GroundResident` 在核显上偶发「同样输入两种网格」，是地面网格本身的不确定性，不是第八轮的问题。
    - 顺带修的真 bug：
      - 楼属性 buffer 的密度和在 AMD 上 N/N 小于 1，没画的楼块也会变窄；
      - T7 的路切台地在改 tile 尺寸后把所有 tile 报成变了；
      - `RoadsChanged` 误加台地版本号。
    - `CSCity.TerraceRoadCut` / `TerraceRoadSquare` 开和关时失败集合相同，默认值仍是 0，等 N 卡上量过 0/1 的耗时再改。
    - 13 点多 T8 又集成一项：拖路时同一时刻只有一轮路切台地在 GPU 上（新测试 `City.TerraceRoadCoalesce` 过）。
    - 各包落地了什么：B6 见 3.2；C7、楼属性 buffer 和楼块外框见 3.3；手放楼的判脏见 3.4。
    - 用户 16 点多同意后，16:34 在 N 卡上带保护单跑了 10:34 卡死整机的那条 `Assets.CustomRoads`：通过，没卡死、没冻屏。
      - 保护是 `r.RDG.Debug.FlushGPU=1` 加 CSCity 图的转换日志：pass 一个个串行跑，所以跟时序有关的问题可能被掩盖了。
      - 启动时现场编了 9,217 个着色器（5.5 min），测试本身 17 s。峰值：进程 10.8 GB、GPU 专用 4.17 GB、共享 0.07 GB。
      - 上午卡死的原因仍没找到。
    - 11-25 用户「开始」后，在 N 卡上按正常设置（不开 FlushGPU）跑全套 CSRoadNet：
      - 第一次 181 / 180，没卡死。核显上那 7 条在 N 卡上全过，确认是核显特有的问题。只失败 `City.FacadeGpuRounding`：N 卡上 1.5 个开间舍成 1。原因是 D3D 允许除法差 2.5 ulp，F8 改成先用除法估值、再用两次精确乘法修正，半数一律进位（`FacadeRoundCount`）。
      - 修完重跑：**N 卡 181 / 181**，核显 181 / 174（只剩核显特有的 7 条）。
    - T8 的台地开关 0 / 1 测量（`Saved/CityEditGpu_Wave8/T8/Measure/`，约 25 min）当时没跑，挪到第九轮。
    - 11-25 用户「提交并且继续」：第八轮提交为 019ecb7（本地 main，没推送；128 MB 的 `L_PalmslandSplines_Editable.umap` 照旧不入库）。待用户定的见第 6 节第 10、11、12 条。

- 第九轮（11-25 起）。共用规则在 `Saved/CityEditGpu_Wave9/RULES.md`。用户 11-25：「以后先暂时不管显卡之间的差异了，只测试本卡」「后面都不需要等godot关掉了」，所以只在本机 N 卡上测，由主会话带保护跑，不等 Godot。
  - 已集成，规则都在源码头注释里：
    - F8：手放楼的站位、楼带的楼块都上了 GPU，CPU 的 `FootprintSite`、`SiteLot` 和两份 `HashBox` 全删（`CSCitySiteGpu.h`、`CSCityStreetLotsGpu.h`）。第 4 段删了楼带的槽位反查表（审查 C08）：楼块的左右和槽位按 L8 的地址顺序（先右侧所有槽、再左侧）从扫描返回的地址推出，L8 的布局要保持这个顺序。行为上要知道的一处：等待构建里，楼带的布局在构建中途落地，会把所有待落地的城市写入提前到那时（原来在构建末尾）。
    - T8：路切台地只算碰到的范围（`CSCityTerraceCut.h`）。新开关 `CSCity.TerraceRoadCutBound` 默认 1，只在两个切割开关打开后起作用。11-26 又收了两处 CPU 开销：界定注定失败时提前放弃；取只改路的一轮结果只比对读回的 tile、切角页只重建可能变了的页。
    - L8：第 1 步内部层（11-25）、第 2 步街边楼块切内部楼块（11-25 晚），内部层仍默认关，见第 6 节第 13 条。
    - 测试：**N 卡全套 190 / 190**。整套跑到第 185 条时，另开的 Lycoris 编辑器把可用内存挤到 8 GB 以下，护栏停了测试；跑完的 185 条里 182 条过。两条车库测试失败，是因为路网到了显存门限（另开的编辑器和 Godot 占着显存，只剩 407 MiB）、停建 tile；`City.PropField` 是第 3 段改的测试读页数太早，已修。这 3 条和没跑到的 5 条交通测试单跑，8 / 8 过。F8 第 4 段之后，楼带的 7 条测试 7 / 7 过。11-26 机器上没有别的程序：L8 第 2 步之后全套 **191 / 191**，T8 两处收紧之后 **192 / 192**。
  - H8：Palmsland 的立面显存 11-25 已在 N 卡上量过，见第 6 节第 14 条。M2 11-26 在 `L_HouseGroundDemo` 上量了，结论见 4.3：不值得为性能做。4.2 的烘焙分组：小图在跑，Palmsland 那几关要几个小时，放在集成不用卡的时候。
  - T8 的台地开关 0 / 1 测量 11-25 在 N 卡上跑了（`Saved/CityEditGpu_Wave8/T8/Measure/Runs/20261125_174515_nvidia`；另开的编辑器和 Godot 开着，噪声大）。在 `L_NCCornerTest` 上拖路，开了切割后游戏线程每轮中位数 2.1 → 4.6 ms，超过 T8 定的 1 ms 线，整段编辑多约 31 ms；涂台地的笔刷不变慢。T8 查清多出来的约 2.6 ms 都是 CPU 上自己的活：约 1.7 ms 是「只算碰到的范围」在这张小图上注定失败（72 m 的地面 data 下，一页的改动也要约 9 × 9 页的布局），却先算完墙高和区域闭合才发现；约 0.9 ms 是每取一轮只改路的结果都整图拷格子、重建切角页和链。11-26 两处修正集成后在干净的机器上重测：拖路每轮多 1.1 ms（只开切割）/ 1.4 ms（加修直角），整段编辑多约 11 ms，拖动中帧时间中位数 9.2 → 9.7 ms，没有超过 33 ms 的帧；松手后最后一块地面晚 86 / 161 ms 显示（多写了地面）。**11-26 起 `CSCity.TerraceRoadCut`、`CSCity.TerraceRoadSquare` 默认打开**（用户 11-22、11-23 要的行为；T8 同意；打开后全套 192 / 192）：拖动时的帧不受影响，还超 T8 自定线的几行（地面晚显示、视口外 GPU 工作）是功能本身多写地面、小图上每轮跑全部页。T8 又收了两处（切角格子逐格重建；路四边形比对掐头去尾，能证明等价才走捷径）。11-26 13:04 在空闲的机器上复测（`Saved/CityEditGpu_Wave8/T8/Measure/Runs/20261126_130413_nvidia`）：拖路每轮只多 0.8 ms（最初 2.5 ms），整段编辑多约 9–10 ms，拖动中帧时间中位数 8.6 → 9.0 / 9.6 ms，最长 25 ms。
  - 暂不排：4.1 帧配额（12-07 用户答了第 6 节第 6 条，改为按需加上限，见 4.1）；C5 可选。

## 6. 待定

1. ~~楼块布局（C1）上不上 GPU~~（已定 11-18）：上。楼块布局一半是判脏（每个输入的指纹和影响范围、反向 tile 索引、选哪些 tile 重排），走 G3 的 GPU 判脏（A11 已撤）；另一半是真正的布局（沿路切楼块、梯形让出、按优先级让路、落位到地形和台地），归 C1。C1 原定由房屋会话随精简做；11-18 用户要求现在就按方案一实现，房屋会话当时离线，改由本计划的执行会话做。它的前置也都在这边：G2 里的路面与外缘常驻、G3。
   - **做法（用户 11-18 定，方案一）**：开局用现有 `LayoutLots` 整网排一次，楼块结果放进显存常驻，要用时（写楼、地面、落位）直接取，不再每轮重排。之后的编辑只改受影响的楼块：
     - 贴近道路的楼块，把临路那条边投射到路缘上，投射后再修正一次形状（立面只吃矩形 / 背面斜切梯形，修正回这两种）；
     - 投射方向用射线，射线先碰到的路才算，两栋楼不会投到同一段路上；
     - 横跨道路的楼被路切断，切剩的小块（不够最小尺寸）删掉。
   - ID：tile 更新时 CPU 那边的楼块数据整份丢掉，等 GPU 算完再由 CPU 重新生成交互数据，所以 ID 稳定不是问题。
   - 新路（用户 11-18）：「初始楼房布局做得足够大，应该占不了多少显存」。所以开局就把楼排满，不留空地；新路只切、只投射已有的楼块，不再长新楼块。
   - 删路（用户 11-19 确认）：开局那份布局当底稿常驻、不改；每次按当前的路重新投射、切割出当前楼块。删掉一条路后，那里的楼恢复成底稿的样子。
   - **TODO（方案二，暂不做）**：GPU 上把「可建」位图（路、退让、小路、台地边、保留楼块写成不可建）按连通区域切成楼块，矢量化成闭合多边形（台地那套），回读给 CPU 建交互数据。好处是天然不重叠、与台地共用矢量化；风险是位图转闭合楼体容易出奇怪图形，所以放后面。
2. ~~台地矢量化（B4）走到哪一步~~（已定 11-18）：跟路一起按变脏的 tile 重建，见 B4。
3. ~~整网预览（C3）~~（用户 11-23 先不管；11-30 改为现在先做，和路面多边形只留路图一份一起推进，见 3.3），12-06 已落地。
4. ~~交通（C4）~~（已定 11-18）：编辑器里一直跑。11-19 已落地，见 3.3 末尾。
5. ~~样条转换~~（已定 11-18）：吸附等拓扑处理属于上游输入，留在 CPU，见 C5。
6. ~~配额（4.1）~~（用户 12-07 在分叉会话里答：「它们关系不大。」）：不做配额底座、总量表和全局调度，各 actor 内部按需限量，实测到同帧卡了再针对那处加上限。这几点是分叉会话提议的，用户没有逐条确认，见 4.1。
7. ~~属性场写入（B7）上不上 GPU~~（已定 11-18）：上，并进 G1。存盘、撤销用收笔后异步回读的 CPU 副本。
8. ~~交通路口（C4）~~（已定 11-19）：保持一次只放一辆车。用户：「车道堵了就堵了，无所谓」。路网接通后，每个路口约 3–4 s 过一辆，小图和忙的路口会排长队（测试图 32 s 时，256 辆里有 113 辆停着），这是预期的样子。
9. ~~地图自己的台地填色和线~~（用户 12-07 在侧聊里答；第十一轮排了包 T，先交设计，见 `Saved/CityEditGpu_Wave11/RULES.md`）：
   - 地面 mesh 照旧画台地（顶面 + 竖墙），「只是不用画两层了」：地图那层台地填色去掉，它和地面 mesh 共面、抢深度。
   - 路围出来的区域都归为台地，没涂过的默认 0 层；以后真要影响 Landscape 再走 edit layer。这改了 11-11 的「没画就没有地面」（`CSCityGround.h` 开头）：路围出来的地方没涂过也有 0 层的地面。
   - 用户 12-07 补充：「围不成闭合图形的部分路向外扩散一定程度就行」。没围成闭合区域的路（断头路、开口街区、孤立的一段路），不算围合，改成沿路两侧向外扩一段距离，这一带没涂过的也按 0 层出地面。扩多宽由包 T 在设计里提，作为参数可调；闭合区域照旧整片填。
   - 由第十一轮包 T 做，12-08 第 1–5 步已进插件、N 卡上地面 + field + 台地 81 条和全套都过了：
     - 地图的台地填色已去掉，只剩线（无条件生效）；
     - 路围、外扩带在 GPU 上算（`CSCityGroundEnclosure`），没涂过的格子在路围里、或离外扩路边不超过 `GroundBandWidth`（默认 50 m）时按 0 层出地面；「填充地面高度」按钮会把整个路围和带子都填上；规则在 `CSCityGround.h` 开头；
     - 这些都在开关 `CSCity.GroundEnclosed` 后面，默认关。等用户开引擎看过再打开（第 6 步）；外圈路外侧扩不扩、带宽、断头圆头暂按推荐做，待答见 `Saved/CityEditGpu_Wave11/questions.md`。
   - 台地轮廓线（画在高的一侧上方 10 cm）和切角线（0 层上方 10 cm）都不做深度测试，斜看错开约 1 m：「这个问题放后面，看上去是笔刷编辑的问题，得开引擎看了」。先不动，等用户开引擎一起看。
   - 原来的问题（11-19、11-20）：收笔后地图的填色按深度画在地图高度上、被地面挡住，只有负的层看得见，0 层一条条地闪，正的层看不见；线画在所有东西上面，同一个点画在两个高度（W 查过，见第 5 节）。
   - 要在 T 的设计里答的：
     - 笔刷途中的预览填色留不留（地面收笔后才重写）；
     - 没有路网或地面关着的关卡里，涂过的台地只剩线；
     - 「路围出来」怎么算：路网的面？桥和隧道算不算？
     - 0 层在坡地上是多高；
     - 和「填充地面高度」按钮（按路的高度填空格子）怎么分工。
10. ~~C1 底稿什么时候重排~~（用户 11-23：「Rebuild 时整网重排，并且追加边界提示」）：11-24 已随 L8、H8 落地，见 3.3。~~还没答的一半：路挪开后，楼块最多往外长到最深的楼块那么深（带填充时 40 m），要不要再设小一点的上限。~~ **用户 12-07 在侧聊里改了方向**（第十一轮排进包 L，先交设计，见 `Saved/CityEditGpu_Wave11/RULES.md`）：「路挪开后应该会露出新的楼快，这意味着应该会让新的楼快贴路而不是让过去的」。
    - 路挪开后空出的地，由底稿里本来就有的楼块（第 13 条的内部层、铺满的底稿）露出来，由它们贴住新的路缘；原来的街边楼块不再跟着路往外长，上限也就不用定了。第 13 条末尾「现在的推导规则」要跟着改。
    - 这条依赖内部层，内部层现在默认关（`Lots.bInterior`）。要不要默认打开，还连着第 13 条 L8 问的两问（铺多远、内部楼什么样）；包 U 卸载远处楼 data 之后，显存的账也要重算。这些在包 L 的设计里答。
11. ~~楼的密度、大小、高度、朝向四张图~~（用户 11-20 提，11-22 批准开工，11-23 定局部重排底稿也上 GPU、CPU 不读楼属性 buffer）：11-24 已随第八轮 L8 落地，见 3.3。11-22「重构」会话起草的设计已从本文删去：其中「收笔后在 CPU 上用 `LayoutLots` 局部重排」那一步 11-23 作废，其余按 L8 的设计做了，规则在源码头注释里；原文在工程 `Saved/DeletedDocs_20261124/CityEditGpu_Plan.md`。**用户 12-07 在侧聊里答了剩下的四问**（第十一轮排了包 L，先交设计，见 `Saved/CityEditGpu_Wave11/RULES.md`）：
    - 楼块 id 用坐标转化：中心点不变，id 就不变。刷大小重新切分锚边时，中心没动的楼块保留原 id 和随机外观。这取代现在「楼块 id 来自样条 actor 名」的做法（`LayoutLotId`）。由第十一轮包 L 第 1 步做，12-08 N 卡上新测试和全套两遍都过了：中点按世界 2 m 格取整，加八个朝向和层（沿街、内部）混成 id，见 `CSCityLotsLayout.usf` 的 `LayoutCentreId`。
    - 最小缩放设下限，暂定 3 个带窗户模块的边长。原来刷到最小时进深缩到约 0.38 倍，可能小于 `MinWidth` 而被剔除。由包 L 第 3 步做，12-08 N 卡上新测试和全套两遍都过了：最小楼块尺寸取 max(`Lots.MinWidth`, 4 m, 3 × 楼型里最宽的开间)，有 `BuildingMeshes` 时不看开间；槽宽和进深都不低于它。
    - `SizeCap` 定 48 m（就是现在的默认值）。
    - 恰好落在阈值上的楼块：按 L8 的建议，把保留楼块的间距让出一点点来消掉平局；冻结下来的 CPU 结果跟着变，用户接受。
    - 不用定、只是记着：楼带以后要读楼属性 buffer（它的层数、进深、空地是种子抽的）。它的楼块 11-25 已上 GPU（第九轮 F8），读图还没接（F8 按推荐的默认先不读），`Overrides` 仍然优先；手放楼不读（手设 > 场 > 种子，房屋会话 11-22 定）。
12. ~~台地与路的两件事（T8，11-24 问）~~（用户 12-07 在侧聊里答：「接受现状，过期的先留着，新的来了再更新」。近直角切口保持现状；过期的切法照旧先落地，新的落地再覆盖，不做丢弃。无待办）：
    - 近直角的路口：修直角只管锐角一侧小于 87° 的交点；和路几乎垂直（差几度到 90°）的台地切口大致保持涂的样子。要真正切成直角，得让轮廓拟合本身知道路的存在，工作量大很多。能不能先接受现状。
    - 可选：路变了之后才落地的过期切法，要不要直接丢掉。等 N 卡上量过再定。
13. **楼块底稿按方向场铺满整片地**（用户 11-24 在分叉会话里定的方向，待第九轮实现）。用户原话：「方向场你先随便生成一个」「内部也填满楼就行。而且这样密度图什么的也更容易生效。」
    - **用户 12-08 在侧聊里重申：「底稿跟路不应该有关系，它的输入段不应该有路」。** 现在的底稿（L8，`CSCityLotsLayoutGpu.h`）正相反：锚线就是路的中心线，候选避开路的净距，路是底稿的主要输入；内部层（默认关）才是只按方向场铺、不读路的。按这条，底稿只读楼属性 buffer（见下一条）；路只在之后起作用：截断它盖住的楼块，松手后让街边那一条带贴路（分槽）。这是底稿的重做，还没排期、没设计；现在第十一轮按路做的中心 id、分槽都要跟着改。
    - 用户 12-08 在主会话里又说：「路和底稿需要解耦，底稿只和楼buffer有关。」现在底稿用到路的地方（`CSCityLotsLayoutGpu.h` 开头）：锚线和沿锚线分槽；候选避开路的净距和别的路的地面；按朝向和别的路的楼块抢地；落座（路下地形差不超过 3 m，带台基时坐在路面上）。这些都要挪出底稿，交给截断和街边贴路那一步。
      - 用户同日答：「楼buffer是指四张楼图（密度、大小、层数、朝向）」，随后改名叫楼属性 buffer（「楼buffer」11-27 是楼 data 的旧名之一，别混）；文档里原来的「四张楼图」「楼图」同日起都改叫楼属性 buffer（用户：「都改」）。所以朝向那一层就当方向场用，没画的地方要有个默认方向；楼带的保留楼块现在底稿也读，要和手动楼一样挪到推导里避让；落座（底高、地面平面）也挪到推导，「拖路后楼不跟高度」随之解决。楼块设置（最小宽度、`SizeCap` 等）当参数，不算输入，设计时确认。
      - 用户同日说明两条期望：路移走后露出底稿，之后离路近的楼贴上去（松手后分槽）；自动楼被编辑成手动楼后，底稿不变，生成时发现那里有手动楼就不生成、完成避让。后一条和 `CityLotEdit_Plan.md` 第 1 节 11-27 的原话一致，现在推导就是这样读手动楼的（`CSCityLotsGpu.h` 的 `SetManual`）。
      - 用户 12-08 在侧聊里答：「离路距离不远的楼块都会贴路，而且要检查高度。」也就是贴路不再分路：任何路，只要楼块离它不远就贴，不再看 `bPlots`；包 D 落地后 `bPlots` 可删，Retag 只补 `bAlley` 和样条 id（样条 id 还有没有读者待查）。「检查高度」按字面理解为：路和楼块的高差超过阈值（高架、隧道、台地上下）就不算近，不贴；阈值和是否沿用落座的 3 m 由设计定。
      - 用户同日说「重点解决解耦问题」，第十二轮包 D 交了设计：`Saved/CityEditGpu_Wave12/D/design.md`，规则在同目录上一级的 `RULES.md`。
        - 推荐的做法：底稿只剩方向场那一层，沿街那条带改成载入时和松手后按当前的路派生。
        - 分 D1–D5 五步，每步一个开关。
        - 设计第 11 节的 13 问，用户 12-08 答「按推荐开始」，全部按推荐定（答复抄在 `RULES.md`）。D1–D5 依次做，每步做完由主会话编译、跑测。「地图开始是密集的，道路会先截断被覆盖的楼，截断后如果出现锐角或者过小线段修复方案同台地，删除过小被裁切楼快」。也就是：
      - 开局的底稿是满的；
      - 路先截断它盖住的楼块，再做街边那一条带的重新分槽；
      - 截断后出现的锐角和过短的边，按台地的办法修（规则在 `CSCityTerrace.h`、`CSCityTerraceCut.h` 头注释）：
        - 小于 89.5° 的尖角，在 3 m 宽处垂直于较长的边切掉，最多切 10 m；
        - 和路斜交、锐角一侧小于 87° 的尖头，垂直路缘切掉；
        - 总长不到 1.5 m 的一串短边，当作一个角来量、来切；
      - 切完后小于最小尺寸（`MinWidth`、`MinDepth`）的楼块删掉；
      - 切完的形状还要修回立面能吃的矩形或背面斜切梯形（C1 的规则）。这条和上面的修法怎么叠，开工时定。
    - 做法：
      - 开局按方向场把楼块底稿铺满整片地，街区内部也排满、也建楼，底稿不再依赖路；
      - 路编辑结束（松手静置）后，只对改过的路两边一条带，按当前的路重新沿路分槽、让正面贴住路缘。这基本就是 L8 的「局部重排锚线一侧」，只是输入从排底稿时存的路换成当前的路；
      - 两层之间沿用现在的让路规则：街边楼块优先，内部的方向场楼块被裁掉或让开；
    - 实现设想：方向场的流线当作虚拟锚线，沿流线复用 L8 的 GPU 排法；楼块 id 来自流线或位置，与路无关。方向场先放一个占位，来源以后再定。
    - 好处：新路不用按 Rebuild 就有沿街楼；路挪开后空出的地本来就有楼块（用户 12-07 定由它们贴路，见第 10 条）；按楼属性 buffer 局部重排时只动笔刷下的楼块。
    - 代价和风险：
      - 方向变化的地方铺不严，会有缝、碎块、尖角，要靠让路和最小尺寸收拾，和第 1 条方案二是同一种风险；
      - 松手那一下街边楼块会跳一次、重抽长相；
      - 楼块会多很多，显存和 GPU 时间都会涨；
      - 贴路修正是新步骤，因为现在的推导不转方向。
    - **要用户定的（L8 11-25 问）**：
      - 铺多远、内部楼是什么样。默认路边 150 m（`Lots.InteriorReach`，0 = 整个可玩区域）。H8 在 Palmsland 上量得每栋楼的立面约 62.5 KiB 显存，照这个算，12.5 万栋全细节的内部楼要多 7.45 GiB（卡是 12 GB），放不下。L8 建议内部楼每栋只放一个体块、不跑立面，12.5 万栋约 0.2–0.25 GiB（估算，没量）；退一步用精简套件，约 0.7–1 GiB。
      - 切过的内部楼块后边能斜多少：现在是 0，只要矩形（`Lots.InteriorSlant`）。
    - **显存怎么控（用户 12-03 经分叉会话定）**：
      - 不做大改动：合件、远处替身、按需展开都否了，HISM 也否了。
      - 改为「卸载远处的楼 data」：只有相机附近的常驻。理由是以后立面上还会放更多附属物，光靠压缩不够。
      - 楼 data 仍放在 GPU 上，不回读到内存。换出的楼 data 回来时，在 GPU 上按楼块参数重新生成。
      - 相机跑快了突然冒出来可以接受，只要不卡主线程。
      - 远处显示的东西（每栋一两个 GPU 写的体块实例）这轮不做。
      - 第十一轮包 U 已做第 1–3 步：路网、手放楼、楼带、属性场手动楼的楼 data 都能卸，换回时在 GPU 上重生（开关和半径见 `CSCity.FacadeResidency*`）。12-08 N 卡上 7 条新测试和全套（开关 0、1 各一遍）都过了。同日 Palmsland 计量（R = 1 km，开关 0、1 各两遍）：城中心常驻 19 / 207 块，`CSCity.Rows` + `Counter` 655 → 约 67 MiB，GPU-Scene 实例 638 万 → 68 万个，RHI 显存合计约少 1.07 GB；横穿全城时换回延迟最多 4 帧，游戏线程每帧最多约 2.7 ms，阻塞 flush 为 0（详见 `Saved/CityEditGpu_Wave11/U/report.md`）。
    - 分叉里讨论的做法，只是建议，细节没定：
      - 换入换出的单位是自动楼 data（512 m 见方）；
      - 相机 R 内常驻，出了 R+Δ 才卸（滞回）；
      - 固定大小的池，满了卸离相机最远的；
      - 换回时复用楼 dirty tile 扫描，每帧限批次；
      - 附属物以后可以按件种设各自的常驻半径。
    - 要注意的地方：
      - 指纹和撤销都假设楼 data 一直常驻；
      - 手动楼 data 也要能重新生成；
      - 组件的注册、注销都在 GPU-Scene 上；
      - 换回走的扫描也要守「楼要等路」（扫描排在路图写完之后）。
    - **第二步（用户 12-03 经分叉会话定，排在上面的卸载之后）**：远处这一轮不显示的东西，以后补成每块楼 data 一个异步烘的 Nanite 静态网格。
      - 用户原话：「我的插件中还有异步创建HLOD的方案，它能否异步用到这里？」「我还是不希望卡主线程，烘焙异步跑」。
      - 可以复用两套现成的：
        - 路面 tile 的异步烘 Nanite（`CSRoadNanite.cpp`）：异步回读 → 工作线程建 MeshDescription 并 Commit → 静态网格编译器异步建 Nanite → 换上组件；
        - Nanite 截面 HLOD：`CSNaniteCut` 取截面，`CSMeshVisibilityCull` 剔除外面看不见的面。
      - 建议的流程（分叉讨论，细节没定）：
        1. 楼 data 写好、停手约 0.3 s 后，回读这一块的立面件或截面；
        2. 剔除看不见的面，工作线程建网格，异步建 Nanite，换上远处网格；
        3. 近处的楼 data 换入时把远处网格藏起来；
        4. 楼块改了就标脏，停手后重烘。
      - 🛑 不卡主线程：不走 BakeHLOD 的 MaterialBaking 烘贴图，那一步在主线程上（测试关卡一次 2.6 s，还会 Flush 渲染）。
        - 建议不烘贴图，保留立面件的源材质分段和原 UV。
        - 待核：取截面之后 UV 和材质槽还在不在。丢了的话，就从回读的实例直接拼网格，不取截面，只做可见性剔除。
      - 用户 12-08 在侧聊里定：「城市系统只在编辑器内使用」，所以运行时建不了 Nanite 不是问题，烘出的网格不存盘（transient）；排进主会话的任务，12-09 08:30 继续。
        - 开工先做小规模计量：Palmsland 几块楼 data 试烘，量单块耗时、内存峰值、烘出 Nanite 的显存，以及 Insights 里游戏线程上 Commit（序列化 bulk data、算 DDC key）和编译收尾（渲染数据初始化、换组件）各占多少毫秒。路面 tile 的烘焙也没单独量过逐帧耗时。
        - 以后一定要烘贴图，就自己写跨帧的 RDG 烘焙，不调 BakeMaterials 那种同步接口。
      - 其他注意：
        - 只能在编辑器里用；
        - 每块楼 data 的 MeshDescription 建完立刻清空（路面那边曾经 771 块涨 7 GB）；
        - 截面 HLOD 还没在 WP 关卡里实跑过。
    - 排期：用户 12-03 定「排在当前任务做完之后」，两步都等第十轮 C3 做完再开工（C3 12-06 已做完）。上面「铺多远」「能斜多少」两问用户还没单独答。
14. **楼的立面显存（用户 11-25 问「为什么现在这些楼要那么多显存」）**：
    - 用户 12-03 先说在想办法压每个实例的显存。同日经分叉会话又说「不做大的改动」，只考虑压立面件的 GPU 实例数据：朝向只存绕 z 的角，位置存相对楼原点的定点数（估计每实例 80 B 降到 16–24 B，没实测）。
    - 随后用户说「这个部分我要再考虑一下，先做别的」：压缩搁置，第 13 条改走卸载远处楼 data。
    - 已知约束：80 B 的行宽是九条打包路、剔除 pass、GPU-Scene 写入共用的契约，要守「不大改」只能给立面件的源单独加紧凑格式。
    - 原记录：H8 在 Palmsland 上用 N 卡量，23,350 栋，每栋约 62.5 KiB，第八轮前是 61.4 KiB，基本没变。大头是 11-05 起的立面套件：每栋约 198 个实例，每个是 80 B 的 GPU 实例数据加约 110 B 的 GPU-Scene。能省约 297 MiB，归 F8，要不要现在做：
    - `CSCity.Counter` 每个只有 4 字节，却占 64 KiB（RDG 缓冲池按 64 KiB 对齐），1,863 个共 115 MiB：并成一个缓冲；
    - GPU 实例数据多留的空位约 182 MiB（容量按台阶取，至少多 1/4，再补齐到 64 KiB）：收紧；
    - 关掉批量楼后立面缓冲 654 MiB 不释放，再打开就是两份（老问题，a713f38 也有）：查清是谁还拿着。
    - 每栋 62.5 KiB 的拆分（分叉会话 12-03 按上面的数估算，没实测），给第 13 条算卸载能省多少用：
      - 实例约 37 KiB：198 个 ×（80 B GPU 实例数据 + 约 110 B GPU-Scene）；
      - 容量余量约 8 KiB（全城 182 MiB，即上面「多留的空位」）；
      - 计数器按 64 KiB 对齐约 5 KiB（全城 115 MiB）；
      - 约 12 KiB 还没拆开。
      - 照每栋 62.5 KiB 算，Palmsland 约 12.5 万栋内部楼全细节要约 7.45 GiB。
15. **楼 dirty tile 更新时，地面附属物跟着重放**（用户 12-09 在主会话里提：「后续让楼dirty tile的更新也引起地面附属物的更新，因为地面附属物有一部分附属于楼」）。用户同日定：等第十二轮包 D、N 做完再设计。
    - 现状（主会话 12-09 查过代码）：
      - 附属物的离墙距离和离楼留空，都按楼块矩形算（`CSCityGroundQuery.ush` 的 `PlotDist`）。
      - 楼块按楼 dirty tile 存在地面的常驻输入里（`FGroundInputsResident::UpdateLots`），算进地面的指纹；附属物的指纹又包含地面的。所以楼块矩形一变，附属物就跟着重放（楼块落地后，`LandLots` 调 `WriteGroundAfterLots`）。
      - 楼的风格场也在附属物的指纹里（`CSCityGroundFingerprint.usf` 的 `FpFieldStyles`）。
      - 楼 dirty tile 的其他更新不带动附属物：楼块矩形和风格场都没变时附属物照旧，比如刷楼属性 buffer 的层数，或者楼在楼块里实际的墙面、退让变了。
    - 设想的做法（待设计）：
      - 把楼 dirty tile 的指纹（GPU 判脏表里那一份）按 PropReach 并进附属物那一道的指纹；
      - 楼 dirty tile 写完以后，下一次地面扫描检查它周围的地面 data；
      - 顺序沿用「地面等楼」（`WriteGroundAfterLots`）；
      - CPU 只交改动的 tile，判脏照旧在 GPU 上做。
    - 「附属于楼」的附属物如果还要读楼本身的数据（门、店面、楼的用途），那是附属物系统的扩展，另议。
16. **默认楼变大，以后底稿改由位图生成**（用户 12-11 在侧聊里说：「先暂时把默认楼变大，然后靠当前分割逻辑控制大小。我认为后续要把底图改成由位图生成，这样比较好控制。」）
    - 现在：
      - 调大默认楼的尺寸：路网的 `Frontage`（默认 16 m），需要时也调 `MaxDepth`（18 m）。
      - 小楼靠现有的分槽逻辑刷出来：大小图的 U = ∫ 1/大小，D7 只重切笔刷附近；上限 `SizeCap` 48 m。
      - 要调成多大、要不要连 `SizeCap` 一起改，还没定。
      - 改默认值会让没刷过的地方整片重切，楼块中心和 id 都会变。
    - 「大小图同时控制楼合不合并」没做。侧聊里估过两种做法，用户选了位图方向，两种都先不做：
      - 合成一栋楼：约 2–3 天；
      - 联排共墙：约 1–1.5 周，要改立面。
    - 后续：底稿改成由位图生成。和第 1 条的「方案二」是一个方向：可建位图按连通区域切成楼块，再矢量化。
      - 不同的是这里的位图是用户画的底稿输入，不是路、退让等算出的可建位图。
      - 位图怎么编码、和楼属性 buffer 什么关系，等设计时定。现在每格一个 32 位字，四张楼图各占一个字节，已经满了。
      - 已有的风险照旧：位图转闭合楼体容易出奇怪的形状。
17. **底稿铺在哪儿由绘制决定，框不跟路长**（用户 12-11 晚在侧聊里答「底稿框跟不跟路长」：「底图分布只与属性buffer和框有关，所以需要以绘制的形式决定哪里有底图。画到框外的路没有楼就没有楼了」）
    - 已定：框不跟路长。画到框外的路没有楼是预期结果；「框还是默认的时候随路只长不缩」不做。
    - 没定（侧聊在问用户）：
      - 绘制怎么落地：底稿只铺在楼属性 buffer 上画过的地方，框只当外圈上限；还是绘制取代框。
      - 密度图现有的「不建」档是默认铺、画了才不铺。要不要反过来，改成默认不铺、画了才铺。
    - 两条兜底现在照旧，去留跟着上面定：
      - 关卡第一个路网没设框时，自动给边长 `Lots.BaseSide` 的方框；
      - 其余路网、零面积的框退回沿街层。
    - 和第 16 条「底稿改由位图生成」是一个方向。
    - 临时做法已有（12-11 晚用户「先按照当前路临时绘制一下，保存绘制结果。保持解耦状态」）：路网上的 `Paint Base From Roads` 按钮，从现有的路画一次「不建」，规则见源码注释。正式的绘制方案仍按上面未定。
    - 没定：底稿实际铺到框按 64 m 格向外取整的范围，比框最多宽 64 m，框外这一圈也有楼。要不要严格裁到框。
