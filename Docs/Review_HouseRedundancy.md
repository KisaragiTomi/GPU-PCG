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
- **12-15 复核（按 c7f7e3e）：** 9 条已随之后的提交消掉，已删：
  - A19、A22、C06、C12、C28：019ecb7（第八轮：shader 类统一用宏，B6 一次写入带全部 bank，C7 立面按页写入）；
  - A24：a713f38（C2 悬空体量上 GPU）；
  - C08、C29：3eaeb38（楼带的楼块上 GPU）；
  - B18：aef031c（按用户 12-07 的答复删掉 `&& bFacade`）。
- **12-15 第十三轮：** A10、A23、C30、E26 做完，已删；A25、E27 做了一半。
- **12-16 第十三轮：**
  - G12：B05、B01 做完，已删；A03 做了大半，剩下两处随 G3 做完；
  - G7：C18、C24、E01、E02、E05、E07、E10、E11、E14 做完，已删。E05 按定好的做法只给新测试用，老测试不回改；
  - G3：B06–B11、B13、B14、B22、B23、B25 做完。A03 剩下的两处（`MASS_HAS_*` 对 `CSCityFacade_BankRows` 的位序、`FacadeBuildingsU` 的位段）也收进了 `CSCityFacadeShared.ush`，C++ 用 `static_assert` 核对。这几条连同 A03 整条已删；
  - G45：A04、A05、A06、A14、A15 做完，已删；
  - A25 剩下那处（`CSCityFacade.cpp` 建组件前的判空）主会话做完，已删；
  - G8（脚本去重）：E21、E22、E24、E27、E28 做完，已删。槽名改由 C++ 给出（`UCSCityFacadeKit::GetFacadeSlotNames`），截图脚本数全部槽。E19、E25 只剩 Palmsland 那部分，改动在工程 `Saved/CityEditGpu_Wave13/H/G8/patches/g8_4_palmsland_held.patch`（只在本机），等能测 Palmsland 再换进；
  - C13（楼带的道路输入改读路图）做完，已删：楼带和批量楼共用一份路表（`CSRoadNetworkActor_FillRoadTables`），路网在路图写完时排楼带；`UpdateStreets` 每轮的取线、采样和 `FollowedWidth` 那份 `RoadWidth()` 副本一起删了；高架和隧道照旧挡楼块。规则在 `CSRoadNetworkActor.h` 的 `PlotRoads`、`RoadMapReadyForStreets` 两处注释和 `CSCityStreetActor.h` 开头。
- **12-16 定不做：** B21（区域的件权重和改由 C++ 预算），已删。它要多开一张 SRV，运行时省得很少，权重取整可能翻，方向也和「逻辑尽量放 GPU」相反。
- 改动要点都在源码注释里。表里标 🟡 的条目只做了一部分，并写明剩下什么。

**Tiny Glade 房子、墙、楼梯不在范围内**（用户 11-18：不需要管）。11-18 删掉之前的全文备份（原在工程 `Saved/DeletedDocs_20261118/`）已经不在了；之后删掉的条目用 git 历史找，12-15 删之前的全文是 `git show c7f7e3e:Docs/Review_HouseRedundancy.md`。

位置 12-15 按 c7f7e3e 重新核过，表里写函数名；带行号的逐条位置在工程 `Saved/CityEditGpu_Wave13/H/audit.md`（只在本机）。动手前请按函数名重新定位。

## 做法：精简时顺便迁移（用户，2026-11-18）

逻辑尽量放在 GPU 上，精简和迁移放在同一次改动里做：

- **冗余落在每次编辑都要跑的计算上：** 做这条冗余时，就把这段计算搬上 GPU。
  - 做的就是 [CityEditGpu_Plan.md](../CityEditGpu_Plan.md)（下文简称 CEG）里对应的那一步。
  - CPU 上那几份重复随之删掉，**不先在 CPU 上合并**。
  - 判脏和写入都在 GPU 上：CPU 只接编辑事件、传改动盒、读回脏 tile 列表。
- **GPU 上已有的重复：** 在着色器或 GPU 写入层里合并。
- **天生在 CPU 上的：** actor 的生命周期和通知、资产校验、测试与脚本，照常去重。

11-22 列的几步迁移（CEG 的 C1 批量楼块、楼带的楼块、B5、B6、C2、C7）和 12-16 的楼带道路输入（C13）都已落地，随之消掉的条目已删，要迁 GPU 的已经没有了。

## 结论摘要

- 剩 9 条，按去向分：

  | 去向 | 条数 | 条目 |
  | --- | --- | --- |
  | GPU 上去重（着色器） | 2 | B24；C16 的 GPU 那半 |
  | 留在 CPU，照常去重 | 8 | C11、C15、C16 的 CPU 那半、C17、C25、C26；E 组 2 条（都是脚本，各剩 Palmsland 那部分） |

  C16 拆成两半分别计，所以两行加起来是 10。

## 一、方法与口径

1. 5 个只读子代理分组审查，只收能用 file:line 给出证据的条目。
2. 判断反射成员没人用之前，先查 Content 二进制（`rg -a -l -F`），同一次检索带阳性对照：`BayWidth` 命中 3 个资产，`StreetWidth` 命中 6 个。
3. 跨组重复的条目只写一处：

   | 合并掉的 | 并入 |
   | --- | --- |
   | A08 | C16 |
   | A18 | B24 |

4. 12-15 按 c7f7e3e 逐条复核：已不存在的删掉，只成立一部分的改写成剩下的那部分。

## 二、要先处理的（P0）

暂无。

## 三、迁移与去重对照

### 3.1 精简时一起迁到 GPU

已全部做完：最后一步（楼带的道路输入改读路图，C13）12-16 进插件。

### 3.2 GPU 上去重

- **城市着色器：** B24，lowbias32 哈希合一，价值低。
- **楼块着色器：** C16 的 GPU 那半，两份 64 位整数运算并进 `CSCityLotsCommon.ush`。

### 3.3 留在 CPU 的

- **楼宇与路网：**
  - C11：身份哈希，楼带的 `Anchor.Group` 要和路网的 `FSplineRoad::Id` 一致；
  - C15：保留地收集的三种口径，写进注释；
  - C16 的 CPU 那半：splitmix64 三份；
  - C17：样条采样，给 GPU 准备输入；
  - C25、C26。
- **测试与脚本：** E 组 2 条，都在脚本里，各剩 Palmsland 那部分。

## 四、逐组明细

「去向」的写法：

| 写法 | 意思 |
| --- | --- |
| **GPU 去重** | 在着色器或 GPU 写入层里合并 |
| **CPU** | 照常去重 |

### 4.1 立面 C++（1 条）

| ID | 类别 | 位置 | 问题与证据 | 去向与做法 | 置信度 | 进度 |
| --- | --- | --- | --- | --- | --- | --- |

### 4.2 立面着色器（1 条，GPU 去重）

范围是 `Shaders/Private/CSRoad/CSCityFacade.usf`。下表是 12-16 G3 换进后离线编的 DXIL 大小：引擎自带的 dxc（`-T cs_6_6 -HV 2021`），`Platform.ush` 打桩。绝对值和引擎实编的不同，只用来比改前改后。

| 入口 | DXIL |
| --- | --- |
| `FacadePrepareCS`（pass 0） | 35,072 B |
| `FacadeCellCS` 计数（pass 1） | 106,304 B |
| `FacadeCellCS` 模块（pass 2） | 193,868 B |
| `FacadeAttachCS` 计数（pass 1） | 24,036 B |
| `FacadeAttachCS`（pass 3） | 63,572 B |
| `FacadeAttachResolveCS` | 8,704 B |
| `FacadeAttachWriteCS` | 9,652 B |

编辑器第一次用到这些管线时驱动现编（w13f 探针，RTX 5070）：模块 4.3 s、计数 1.8 s、Attach 0.9 s。

| ID | 类别 | 位置 | 问题与证据 | 做法 | 置信度 | 进度 |
| --- | --- | --- | --- | --- | --- | --- |
| B24 | duplicate | `FacadeHash` 对 `CSCityGroundQuery.ush` 对 `PCGMathCommon.ush` | 同一个 lowbias32 在 `Shaders/` 下有 8 份（`CSRoad/` 下 7 份，另有 `PCGMathCommon.ush`）；两个指纹着色器的合并函数也相同。A18 并入本条 | 放进城市共享 .ush。纯合并不改结果，只有改哈希的输入才会改变抽样结果 | high（价值低） | |

### 4.3 城市楼宇、楼块与路网集成（6 条）

| ID | 类别 | 位置 | 问题与证据 | 去向与做法 | 置信度 | 进度 |
| --- | --- | --- | --- | --- | --- | --- |
| C11 | duplicate（耦合） | 身份哈希 4 份 | 楼带的 `Anchor.Group` 必须和网络的 `FSplineRoad::Id` 一致 | **CPU**：共用一个 `SplineId` | high | |
| C15 | duplicate（已分叉） | 保留地收集：网络（手放楼 + 名下楼带）、楼带（手放楼 + 之前的楼带）、小巷（关卡 ∩ 区域） | 三种口径，各自又加上了场里手放楼的保留区 | **CPU**：B5 已落地，收集 actor 只能在 CPU 上做；口径的差别写进注释 | medium | |
| C16 | duplicate | splitmix64：GPU 上 `CSCityLotsInterior.usf` 的 `Interior*64` 对 `CSCityLotsLayout.usf` 的 `Layout*64`；CPU 上 `CSCityLayout.cpp`、`CSCityLotsInterior.cpp`、`CSCityLotsLayoutGpu.cpp` 各一份 | GPU 两份除了前缀逐行相同；CPU 三份。A08 并入本条 | 拆两半：**GPU 去重**，并进两个文件都已 include 的 `CSCityLotsCommon.ush`，DXIL 应逐字节不变；**CPU**，共用一份 | high | 🟡 部分：悬空体量那份 11-23 随 C2 删了，GPU 上的哈希与属性场格子已放进 `CSCityLotsCommon.ush`；其余几样随 CPU 楼块布局删掉已经没有了 |
| C17 | duplicate | 楼带、小巷、小路的样条采样 | 「每约 2 m 取一点」写了三份 | **CPU**：共用一个 `SampleSpline` | high | |
| C25 | duplicate | 「空 Kit 时取 `Default()`」9 处（楼带占 5 处）；层高钳到 ≥100 cm 5 处 | — | **CPU**：`UCSCityFacadeKit::Resolve`、`StoreyCm` | medium | |
| C26 | duplicate | 手放楼、楼带、场的手动楼（`CSCityManualLots.cpp`、`CSCityManualFacades.cpp`） | 体量覆盖字段的映射在 4 个文件里各写一遍，`bLockMassing = Stack != Auto` 有 3 份 | **CPU**：抽一个内联 helper | medium | |

### 4.4 测试与脚本（2 条，CPU）

| ID | 类别 | 位置 | 问题 | 做法 | 置信度 | 进度 |
| --- | --- | --- | --- | --- | --- | --- |
| E19 | duplicate | NightCity / CS2Road 的 `*Shots.py` | SceneCapture 截图流程整套复制 | 抽出 `ue_shots.py` | high | 🟡 部分：NightCity、CS2Road 的 11 个截图脚本已改用 `Scripts/ue_shots.py`（E28 的截图部分在内）；剩 Palmsland 的 `PalmslandTestShots.py`、`RoadNetworkShots.py`、`SplineNetworkShots.py`，改动在 g8_4 |
| E25 | duplicate | 建关卡的脚本 | 去模板地板 23 处，`make_level` / `new_level` 写了 9 份 | 抽出 `ue_levels.py` | high | 🟡 部分：15 个生成器已改用 `Scripts/ue_levels.py`；剩 `MakePalmslandSplines.py`，改动在 g8_4 |

## 五、看起来冗余但应保留

**立面：**

- mass 行里的填充分量。
- 各 pass 各自重算管道：换来 pass 之间不需要缓冲。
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
- 老测试各自建路网的开场（53 个文件 83 处）不回改；共用的开场在 `Tests/CSCityTestUtils.h`，只给新测试用。
- `CSCityFacadeWallTests.cpp` 自己按规则把着色器的体量算法移植一遍，是有意的独立验证；规则用到的数取着色器的宏（`CSCityFacadeShared.ush`）。

**脚本：**

- `MakeFacadeKit.py` 的 `SLOTS`：建套件时要填的属性列表，顺序本来就和槽号不同，也不和组件数组按位置配对。
- 另外 5 个用 SceneCapture 的脚本（`CheckGroundTerracesTest`、`NCRoadCover`、`NCRoadProbe`、`RoadTierMiniCheck`、`ValidateTrafficBridge`）是检查脚本，不是拍图脚本，不走 `ue_shots`。
- `MakeLaneSnapDemo.py` 在编辑器的 Python 控制台里跑，没有 `__file__`，找不到公共模块。
- `ImportPlacementBatch.py`、`MakeGroundTerracesTest.py` 属于 Codex 那条线，不改用公共模块：前者会存那 24 个源模型（用户定过不动），后者建的是工程级测试内容。
- `MakeNCSimpleAttachmentAssets.py` 的接触预览网格是三角形、不开 Nanite，不走 `ue_mesh_build`。
- 材质脚本各自的 `wire`、各脚本的小向量函数：只有一两行，用法各不相同。

## 六、建议的处理顺序

1. **城市着色器：** B24 的哈希合一价值低，先不做。
2. **楼宇与路网 CPU：** C11、C15（只写注释）、C16、C17、C25、C26。这几条落在楼带文件或楼块布局着色器里，等用户答了楼带读楼图那一问再做。
3. **脚本公共模块：** 只剩 E19、E25 的 Palmsland 那部分（g8_4），等能测 Palmsland 再换进。
