# 城市楼宇逻辑精简

[返回文档索引](index.md)

本文是 2026-11-16 房屋逻辑冗余审查里还没处理的城市部分。范围包括：

- `Source/CSRoadNet` 的立面 C++、立面着色器 `CSCityFacade.usf`；
- 手放楼、楼带（`ACSCityStreetActor`）、路网批量楼、属性场、悬空体量、车库、小路；
- 以及它们的测试和 Python 脚本。

已处理的：

- **11-18 第一批：** 34 条做完，已删。
- **11-20 至 11-22：** 其它会话执行 CEG 时又消掉 6 条，11-22 核过代码后已删：
  - A02、A13（kit 表缓存 `FindKitTables`）；
  - C07（属性场笔刷都走 `FieldBox`，写进 GPU 页）；
  - C27（`LayoutAfter`）；
  - C02（路网那份签名没了，不再重复）；
  - C23（那行已改写）。
- 改动要点都在源码注释里。表里标 🟡 的条目只做了一部分，并写明剩下什么。

**Tiny Glade 房子、墙、楼梯不在范围内**（用户 11-18：不需要管）。删掉之前的全文备份在工程 `Saved/DeletedDocs_20261118/Docs__Review_HouseRedundancy.md`。

行号取自 11-16 的快照，之后漂移很多，动手前请按函数名重新定位。

## 做法：精简时顺便迁移（用户，2026-11-18）

逻辑尽量放在 GPU 上，精简和迁移放在同一次改动里做：

- **冗余落在每次编辑都要跑的计算上：** 做这条冗余时，就把这段计算搬上 GPU。
  - 做的就是 [CityEditGpu_Plan.md](../CityEditGpu_Plan.md)（下文简称 CEG）里对应的那一步。
  - CPU 上那几份重复随之删掉，**不先在 CPU 上合并**。
  - 判脏和写入都在 GPU 上：CPU 只接编辑事件、传改动盒、读回脏 tile 列表。
- **GPU 上已有的重复：** 在着色器或 GPU 写入层里合并。
- **天生在 CPU 上的：** actor 的生命周期和通知、资产校验、测试与脚本，照常去重。

当前状态与分工（11-22，CEG 里也已标注）：

| 步骤 | 状态 / 归属 |
| --- | --- |
| C1 批量楼块布局上 GPU | 计划会话 11-20 已做 |
| 楼带的楼块布局 | 还在 CPU，未排 |
| B6 楼数据只传一次、包围盒原子累计 | 归「重构」会话：包围盒那块随 §6.11（密度、大小、高度、朝向四张图）一起做 |
| C2 悬空体量上 GPU | 11-23 已做（路图会话，用户让接着做；未提交） |
| C7 每个槽一个组件 | 房屋会话，同上 |
| B5 全局 buffer | 计划会话 |

各步骤与条目的对应见 3.1。

## 结论摘要

- 剩 58 条，按去向分：

  | 去向 | 条数 | 条目 |
  | --- | --- | --- |
  | 精简时一起迁到 GPU | 10 | A22、A24；C06、C08、C12、C13、C15、C16、C28、C29 |
  | GPU 上去重（着色器、GPU 写入层） | 18 | A03、A04、A19；B01、B05–B11、B13、B14、B21–B25 |
  | 留在 CPU，照常去重 | 29 | A05、A06、A10、A14、A15、A23、A25；C11、C17、C18、C24–C26、C30；E 组 15 条 |
  | 需要你拍板 | 1 | B18 |

- **先做的：**
  - A03：常量由 C++ 下发。它是所有 GPU 工作的前提，要赶在槽从 37 加到 42 之前做。
  - B18：`DoorI` 的本意要你确认。
- **楼带是剩下最大的一块 CPU 逻辑：** 楼块布局、`SiteLot`、`HashBox` 判脏、每轮重排都还在 CPU 上。楼带的楼块上了 GPU，就能一起消掉 C08、C29、C16（布局部分）和 C13 的楼带那一半。不过这一步在 CEG 里还没排。
- **GPU 侧最值得做的：**
  - B01：pass 3 每个 try 都重算一遍管道；
  - B05：相邻调用点各内联一份大函数。

## 一、方法与口径

1. 5 个只读子代理分组审查，只收能用 file:line 给出证据的条目。
2. 判断反射成员没人用之前，先查 Content 二进制（`rg -a -l -F`），同一次检索带阳性对照：`BayWidth` 命中 3 个资产，`StreetWidth` 命中 6 个。
3. 跨组重复的条目只写一处：

   | 合并掉的 | 并入 |
   | --- | --- |
   | A08 | C16 |
   | A09 | C18 |
   | A17 | B07–B09 |
   | A18 | B24 |
   | B15 | A03 |

## 二、要先处理的（P0）

| # | 位置 | 问题 | 后果 | 条目 | 进度 |
| --- | --- | --- | --- | --- | --- |
| 1 | `CSCityFacade.h` 的槽常量对 `CSCityFacade.usf` 开头的 `#define` | 槽数、风格数等常量在 C++ 和着色器两边各抄一份 | 加槽时 C++ 先改大会被静默截断。改成由 C++ 用 `SetDefine` 下发，是后续 GPU 工作的前提 | A03 | |
| 2 | `CSCityFacade.usf` 的 `DoorI` | `&& bFacade` 恒为真 | 如果本意是「有墙才放门」，这就是缺陷。**需要你确认本意** | B18 | |

## 三、迁移与去重对照

### 3.1 精简时一起迁到 GPU

| 步骤 | 一起消掉的条目 | 删掉的 CPU 代码 | 由谁做 |
| --- | --- | --- | --- |
| 楼带的楼块上 GPU（C1 扩到楼带，CEG 未排） | C08、C29、C16（布局部分）、C13（楼带那一半） | 楼带的槽位反查表、对 `LayoutLots` 的重复早退、splitmix64 与折线行走的 CPU 副本、楼带自己取曲线算半宽的那份道路准备、楼带的 `HashBox` 签名 | 未排 |
| B5 台地边、小路、路外缘、楼块进全局 buffer 和格索引 | C13（批量楼那一半）、C15 | 三种口径的保留地收集 | 计划会话 |
| B6 楼数据只传一次，包围盒在计数 pass 里原子累计 | A22、C28 | 每个 bank 的包围盒循环（按 `Block.Height` 算，高度图上了 GPU 之后会不准）；`WriteBuildingTile` 里重算 tile 尺寸和风格 kit | 「重构」会话 |
| C2 悬空体量上 GPU | A24、C16（悬空体量部分） | `CSCityAir_*` 的 CPU 工具；`AirLotId` 的导出 | 11-23 已做 |
| C7 每个路网每个槽一个组件，以及 4.2 分块网格 | C06、C12 | 手抄的楼 dirty tile 退役逻辑（`FCSCityRetiredTile` / `OldBuildingTiles`）；手放楼、楼带、路网的楼 dirty tile 三套立面输出 | 房屋会话 |

### 3.2 GPU 上去重

- **着色器 `CSCityFacade.usf`：**
  - 性能项：B01（pass 3 的管道只算一次）、B05（相邻调用点改成小 `[loop]`）、B06、B13、B21；
  - 结构项：B07–B11、B14、B22–B25。
  - 「重构」会话这一轮要改这个文件（§6.11），我这边做着色器去重时先和它对一下。
- **GPU 写入层：**
  - A03：常量下发；
  - A04：立面和地面附属物的写入管线搬进 `CSCityGpuWrite.h`；
  - A19：shader 类的样板改用宏。

### 3.3 留在 CPU 的

- **立面 C++：** A05、A06、A10、A14、A15、A23、A25。
- **楼宇与路网：**
  - C11：身份哈希，楼块 ID 要用它；
  - C17：样条采样，给 GPU 准备输入；
  - C18：车库的 Hermite → Bezier；
  - C24–C26、C30。
- **测试与脚本：** E 组 15 条。

## 四、逐组明细

「去向」的写法：

| 写法 | 意思 |
| --- | --- |
| **迁移：xx** | 做这条时，把 3.1 表里那一步一起搬上 GPU |
| **GPU 去重** | 在着色器或 GPU 写入层里合并 |
| **CPU** | 照常去重 |

### 4.1 立面 C++（12 条）

| ID | 类别 | 位置 | 问题与证据 | 去向与做法 | 置信度 | 进度 |
| --- | --- | --- | --- | --- | --- | --- |
| A03 | 漂移风险 | `CSCityFacade.h` 的槽常量对 `CSCityFacade.usf` 开头；`CSCityGpuWrite.h` 的 `MaxGpuWriteSlots` | 见 P0 第 1 条 | **GPU 去重**：用 `SetDefine` 下发，再加 `static_assert` | high | |
| A04 | duplicate | `CSCityFacade.cpp` 的 `BindSlots` 对 `CSCityGroundPropsWrite.cpp` 的同名段 | 立面和地面附属物的三段写入管线逐行同构 | **GPU 去重**：搬进 `CSCityGpuWrite.h` | high | |
| A05 | duplicate（测试回读） | `CSCityFacade.cpp` 的 `LayoutFacade`；`CSCityGround.cpp` 多处；`CSCityGroundPropsWrite.cpp` 的读回 | 阻塞等待 + 轮询有 4 份，等就绪 + 拷贝至少 8 份；两个 `Read` 已经分叉 | **CPU**：共享 `RunUntilLanded` 和返回 bool 的 `ReadBack` | high | |
| A06 | duplicate | 盒子按四分之一圈转（立面、地面、附属物集三处） | 写了三份 | **CPU**：放进公共头 | high | |
| A10 | stale | `CSCityAttachmentProfile.h` 开头 | 注释说别的楼按整盒避让，实际已按体量 | **CPU**：改注释 | high | |
| A14 | duplicate | `CSCityFacade.cpp` 的槽号逆映射（`CSCityFacade_ByOrigin` 等） | 正映射 11-18 起已用 `FacadeCornerSlot`，逆映射仍是内联的 | **CPU**：加一个逆映射函数 | medium | 🟡 部分 |
| A15 | alias（仅测试） | `CSCityFacade.h` 的 `MassFacade` | 只是转发，而且每次都把全部 GPU 实例数据回读一遍 | **CPU**：测试直接用 `LayoutFacade(...).Massing` | high | |
| A19 | duplicate | `CSCityFacade.cpp` 的 Mass / Count / Modules shader 类与宏 `CSCITY_FACADE_ATTACH_SHADER` | 三个类的样板是手写的，宏没用上 | **GPU 去重**：把宏改成通用版 | high | |
| A22 | redundant-logic | `CSCityFacade.cpp` 的 `WriteFacade` 包围盒循环 | 每个 bank 都重做一遍输入准备；按 `Block.Height` 算，高度图上了 GPU 之后会不准 | **迁移：B6**（「重构」会话） | medium | |
| A23 | duplicate | `CSCityAttachmentProfile.cpp` 对 `CSCityPlacementProfile.cpp` 的 `ValidateData` 开头 | 身份、版本、SHA-256 校验写了两份 | **CPU**：提一个小函数 | medium | |
| A24 | stale（多余导出） | `CSCityAirLots.h` 的 `AirLotId` | 只在 cpp 里用 | **迁移：C2**，随悬空体量上 GPU 一起消失 | high | 11-23 随 C2 删了 |
| A25 | null-unnecessary | `CSCityFacade.cpp` 的组件判空；`CSCityFacadeAttach.cpp` 的 `GetDefaultProfile` 判空 | 两处多余判空 | **CPU** | high | |

### 4.2 立面着色器（16 条，GPU 去重）

范围是 `Shaders/Private/CSRoad/CSCityFacade.usf`。「重构」会话这一轮要改它（§6.11），开工前先对一下。下表的 DXIL 大小是 11-18 版的：

| pass | 大小 |
| --- | --- |
| pass 1 | 129,692 B |
| pass 2 | 251,380 B |
| pass 3 | 79,232 B |

| ID | 类别 | 位置 | 问题与证据 | 做法 | 置信度 | 进度 |
| --- | --- | --- | --- | --- | --- | --- |
| B01 | redundant-logic（性能） | `AttachTry` → `FacadePipesHit`、`FacadePipesHitCorner`；`FacadePipesOf` | pass 3 每个 try 都重算整面墙的管道，`FacadePipesOf` 在 pass 3 里内联了 3 份 | 在 `FacadeAttachCS` 的 (Tier, Side) 层算一次，再往下传 | high | |
| B05 | redundant-logic（DXIL） | `FacadeTiles` ×2、`FacadeEmitStrip` ×2、`FacadeEmitColumn` ×2、`FacadeEmitPlinth` ×3 | 相邻调用点各内联一份大函数 | 照 `FacadeParapetSpan` 的写法改成小 `[loop]`，估计 pass 2 少 15–25 KB | medium | |
| B06 | redundant-logic | 同一面墙的 `FacadeWallOf` / `FacadeSpanBack` | 角格最多要算 5–7 次 | 发出角件之后跳过；或每侧缓存一次 | high | |
| B07 | duplicate | 墙格 Point/Scale、角件摆放、层号反算 | 平移公式 11-18 已合并成 `FacadeHeldAt`，但墙格和角件的摆放仍在三处各推一遍 | 加 `FacadeWallModule(...)`、`FacadeStoreyAt(Z)` | high | 🟡 部分 |
| B08 | duplicate | 槽 → 本轮下标；`FacadeEmit` 对 `FacadePipeEmit` | 5 路槽选择、侧面 → 楼的旋转各写了多份 | 加 `FacadeLocalOf(Slot)` 和一个共用的写帧函数 | high | |
| B09 | duplicate | 楼行解码、mass 解码、空中楼层底 | 位域解码 3 份，mass 解码 2 份，楼层底公式 4 份 | 拆开 `FacadeOtherOf`，加 `FacadeStoreyBaseOf` | high | |
| B10 | duplicate | `FacadeInCornerSquare` 对 `FacadeInCornerSquareOf` | 两个嵌套循环只差角格的判断；`Corners < 0` 已在 11-18 删掉 | 合成一个，用常量模式参数区分 | high | 🟡 部分 |
| B11 | duplicate | `FacadeVertexAlong/Out`、`FacadeDropOnSide`、`FacadeSidePoint`、`FacadeEndVertex` | 都是 `FacadeBuildingToSide` 作用在顶点坐标上 | 合成 `FacadeVertexOnSide(Side, V)` | high | |
| B13 | redundant-logic | `FacadeOthersHoldBox` | 9 次查询只有 5 个不同的点 | 每个 xy 只取一次 span | high | |
| B14 | duplicate | `FacadeColumnTraits` 对 `FacadeDoorColumn` | 门所在列的 clamp 写了两遍 | 抽出 `FacadeDoorIn(W)` | high | |
| B18 | 疑似缺陷 | `DoorI` | 见 P0 第 2 条 | 用户 12-07 不记得本意，删掉 `&& bFacade` | high | 12-07 已删 |
| B21 | redundant-logic | `AttachRegionWeight` | 每层、每个模块、每个区域都把全部件遍历一遍求权重和，可结果只取决于区域类别 | 随 kit 表（`FindKitTables`）在 C++ 里预先算好 | high（价值低） | |
| B22 | duplicate | `FacadeRowOf` 对 `FacadeColumnRow`；`FacadeJointAlong` 对 `FacadeCellSpan` | 同一个走格循环，只换了判断条件 | 合并 | medium | |
| B23 | duplicate | 两个入口的开头 | 「线程 → 楼 → 格」的开头和 `Key` 公式各写一份 | 加 `FacadeCellKey` | high | |
| B24 | duplicate | `FacadeHash` 对 `CSCityGroundQuery.ush` 对 `PCGMathCommon.ush` | 同一个 lowbias32 在 `Shaders/` 下有 5 份。A18 并入本条 | 放进共享 .ush。管道哈希改成只算一次会改变抽样结果，改完要看图 | high（价值低） | |
| B25 | duplicate | `max(FacadeSlotSize[Slot].xyz, 1e-3)` 等 | 小表达式散落各处 | 加 `FacadeSlotBox(Slot)` 之类的 helper | high（价值低） | |

### 4.3 城市楼宇、楼块与路网集成（15 条）

| ID | 类别 | 位置 | 问题与证据 | 去向与做法 | 置信度 | 进度 |
| --- | --- | --- | --- | --- | --- | --- |
| C06 | duplicate | `CSRoadNetworkActor` 的 `FCSCityRetiredTile` / `OldBuildingTiles` | `UCSTiledMeshSet` 的手抄版 | **迁移：C7 + 4.2** | medium | |
| C08 | redundant-logic | `CSCityStreetActor.cpp` 的槽位反查表（`CSCity::LotId` 反建） | `FLot` 不带槽位和左右 | **迁移：楼带的楼块上 GPU**，由 GPU 布局直接输出槽位 | high | |
| C11 | duplicate（耦合） | 身份哈希 4 份 | 楼带的 `Anchor.Group` 必须和网络的 `FSplineRoad::Id` 一致 | **CPU**：共用一个 `SplineId` | high | |
| C12 | duplicate（已分叉） | 手放楼、楼带、网络 tile 三处的立面输出 | 三套组件和回查逻辑，「已写」的判据也有三种 | **迁移：C7**，三处共用一套按槽位的组件集 | medium | |
| C13 | duplicate（已分叉） | `UpdateStreets` 对批量楼的道路输入 | 批量楼的道路输入 11-20 起按改动表增量缓存（A11）；楼带仍每轮自己取曲线、算半宽，`FollowedWidth` 是 `RoadWidth()` 的内联副本 | **迁移：楼带的楼块上 GPU + B5**，两边读同一份常驻输入 | medium | |
| C15 | duplicate（已分叉） | 保留地收集：网络（手放楼 + 名下楼带）、楼带（手放楼 + 之前的楼带）、小巷（关卡 ∩ 区域） | 三种口径 | **迁移：B5**，保留地进全局 buffer；口径的差别写进注释 | medium | |
| C16 | duplicate | `CSCityAirLots.cpp` 对 `CSCityLayout.cpp` 等 | splitmix64、外包盒、折线行走、回落规则、xxHash 混合各写了多份。A08 并入本条 | **迁移：C2 + 楼带的楼块上 GPU**，CPU 副本随之消失，GPU 上放进共享 .ush | high | 悬空体量部分 11-23 随 C2 删了，GPU 上的哈希与属性场格子放进 `CSCityLotsCommon.ush`；布局部分等楼带的楼块上 GPU |
| C17 | duplicate | 楼带、小巷、小路的样条采样 | 「每约 2 m 取一点」写了三份 | **CPU**：共用一个 `SampleSpline` | high | |
| C18 | duplicate | `CSCityGarage.cpp`、`CSRoadNetworkActor.cpp`、`CSRoadSplineNetwork.cpp` | Hermite → Bezier 写了三份。A09 并入本条 | **CPU**：导出 `CSRoadSplineNetwork_Segment` | high | |
| C24 | duplicate | 手写的外包盒循环 | 等价于 `FBox2D(const TArray<FVector2D>&)` | **CPU** | high | |
| C25 | duplicate | 「空 Kit 时取 `Default()`」三份；层高钳了三次 | — | **CPU**：`UCSCityFacadeKit::Resolve`、`StoreyCm` | medium | |
| C26 | duplicate | 手放楼对楼带 | 体量覆盖字段的映射写了两份 | **CPU**：抽一个内联 helper | medium | |
| C28 | redundant-logic | `WriteBuildingTile` | 每个 tile 都重算 `BuildingTileCm()` 和风格 kit | **迁移：B6**（「重构」会话） | high | |
| C29 | redundant-logic | `CSCityStreetActor.cpp` 调 `LayoutLots` 处 | 三元判断和 `LayoutLots` 自己的早退重复 | **迁移：楼带的楼块上 GPU** | high | |
| C30 | stale | `CSRoadNetworkActor.h` 的计数注释；`CSCityLayout.h` 开头 | `FieldChanged` 的注释已在 11-18 补上，其余没补 | **CPU**：补全注释 | medium | 🟡 部分 |

### 4.4 测试与脚本（15 条，CPU）

| ID | 类别 | 位置 | 问题 | 做法 | 置信度 | 进度 |
| --- | --- | --- | --- | --- | --- | --- |
| E01 | duplicate | 三份盒子楼 kit | 两两相似度 0.88–0.94 | 新建 `CSCityTestUtils.h`，提供 `BoxKit(...)` | high | |
| E02 | duplicate | `CSCityPipeTests.cpp` 对 `CSCityFacadeAttachTests.cpp` | 读附属物 DA 的函数逐字相同 | 提供 `NCPiece()`、`NCKitWithAttachments(...)` | high | |
| E05 | duplicate | 建网的开场 9 处、楼带设置 3 份 | — | `RequireLibrary`、`NewNetwork`、`SpawnStreet` | high | |
| E07 | duplicate | `CSCityGarageTests.cpp` | 抄了产线的 `ToUnreal` 和 Bezier 采样 | 导出一个 inline 的 `CSRoad::ToUnreal` | high | |
| E10 | 漂移风险 | `CSCityStreetTests.cpp` | 手工按 `I * 5` 解析 GPU 实例数据 | 加 `InstanceRows()` | high | |
| E11 | 漂移风险 | `CSCityPipeTests.cpp` | 管件包围盒照抄脚本 | 改读真实的 `SM_NCPipe_*` | medium | |
| E14 | duplicate（零碎） | 两份 `Sorted` 等六组 | — | 并入 `CSCityTestUtils.h` | medium | |
| E19 | duplicate | NightCity / CS2Road 的 `*Shots.py` | SceneCapture 截图流程整套复制 | 抽出 `ue_shots.py` | high | |
| E21 | duplicate | `nc_facevariety.py` 对 `nc_links.py` | 160 行逐字节相同 | 抽出 `nc_data.py` | high | |
| E22 | 漂移风险 | 6 份 `SLOTS` | 手抄的槽名，用 `zip` 配对会静默截断 | C++ 用 UFUNCTION 暴露槽名表 | high | |
| E24 | duplicate | 建网格的脚本 | `quad`、`box`、材质、Nanite 设置各写了多份 | 抽出 `ue_mesh_build.py` | high | |
| E25 | duplicate | 建关卡的脚本 | 去地板 21 处，`new_level` 内联了 3 份 | 抽出 `ue_levels.py` | high | |
| E26 | dead-code | `AddBlocksSteepStreet.py`（未入库） | 生成器已经包含这条路 | 确认关卡里已有之后删除 | medium | |
| E27 | 漂移风险 | 截图机位对生成器常量 | 手抄的常量已经漂移（注释写 100 m，实际是 130 m） | 机位从关卡里按 label 读 | medium | |
| E28 | duplicate | Charter Hill 线对 NCSimple 线 | 两条线两两相似度 0.98–0.99 | 合成参数化版本，或者归档 | medium | |

## 五、看起来冗余但应保留

**立面：**

- mass 行里的填充分量。
- 各 pass 各自重算管道：换来 pass 之间不需要缓冲。只有 pass 3 里每个 try 都重算才是浪费（B01）。
- 计数和模块两个 pass 共用 `FacadeCellCS`。
- `FacadeSpanBack` 是有意的廉价写法。
- SM5 不能动态索引 UAV，所以要 5 套 `FacadeRows*`。
- 便宜的防御判断：
  - `FacadeNumBuildings == 0u`；
  - `FacadeEmit` 里的 `FacadeHas`、`FacadeHasPipes`；
  - `W.StartKind != CORNER_OUTER`；
  - 门槽的 `FacadeHas`；
  - `bFits[0]`（`SHAPE_AUTO` 为 0）。
- `FacadeStyleWidth` / `Depth` 的 `FacadeHas` 守卫：11-18 起是必需的，因为没有网格的槽盒是 (1,1,1)。
- 附属物 pass 不去找交接处伸到上层角件下面的那段女儿墙：这是有意偏保守。
- 已经序列化的附属物和放置 profile 字段。
- `KitHash` 里的条件哈希和 `0x0B` 标记。

**楼宇与路网：**

- 整楼网格路径。
- `MinHeight` / `MaxHeight`。
- 多个钩子里都调重建：PIE 和 cooked 不跑构造脚本。
- 样条子类的 `UpdateSpline` 和 `GetRoadPrefabOptions`。
- 楼带自己做空地抽签。
- 几个语义不同的哈希和包含判断。
- 拖楼带时先就地重排一次。
- 手放楼落在台地上时，用的仍是 actor 自己的高度；它也不读密度、大小、高度、朝向这几张图（11-22 定，手设的优先于属性场）。
- 场的 `Set*InBox`，以及抬升通道的 CPU 侧（填高度图时的偏置）。

**测试：**

- 测试体之间最高 0.81 的相似度属于不同分支。
- 只给测试用的入口是按设计保留的。

## 六、建议的处理顺序

1. **先做：** A03 常量下发；B18 等你确认。
2. **楼宇的精简，连同迁移一起做：**
   - C2 悬空体量（消掉 A24、C16 的悬空体量部分）：11-23 已做；
   - C7 每个槽一个组件（消掉 C06、C12）；
   - 这两项归我，开工前先和「重构」会话对文件；
   - B6 归「重构」会话（消掉 A22、C28）；
   - B5 随计划会话（消掉 C15、C13 的批量楼那一半）。
3. **楼带的楼块上 GPU：** 消掉 C08、C29、C16 的布局部分、C13 的楼带那一半，以及楼带的 CPU 判脏。CEG 里还没排；楼带读那几张图也等这一步。
4. **GPU 上去重：**
   - 改着色器时顺带做 B01、B05（性能），再做 B06–B14、B21–B25；
   - GPU 写入层：A04、A19；
   - 照老规矩：先在副本上改，DXC 离线编过，比较 DXIL 大小，再看图。
5. **CPU 上的零碎：** 3.3 列的那些。
6. **测试与脚本：**
   - 测试共享头：E01、E02、E05、E14；
   - 脚本公共模块：E19、E24、E25。
