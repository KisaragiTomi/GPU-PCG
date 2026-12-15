# PCGPlugins 代码冗余与空指针检查审查

[返回文档索引](index.md)

本文记录 2026-10-24 对 `PCGPlugins` 生产代码的一次审查。范围是 `Source/` 下四个模块，不含 `Tests/`、`Bench/`，共 260 个文件、约 10 万行，基于提交 `2e4c70e`。审查回答三件事：

- 哪些空指针检查可以证明是多余的；
- 哪些代码重复或已经死掉；
- 审查中顺带发现了哪些真实缺陷。

行号是这个快照的，动手前请按位置重新确认。处理进度直接标在各条的最后一列：

- **2026-10-24**：第二节 P0 第 1–4 条已修（`9e5991a`）。
- **2026-11-05**：按[第七节](#七建议的处理顺序)第 2 步删了死代码、单行转发与可直接删副本的重复，41 条标「✅ 2026-11-05 已删」，1 条部分处理（🟡），代码提交 `862e3d8`；另发现并删除了一个被快照提交带回来的死子系统（脏页三角缓存，约 1100 行），见[第八节](#八2026-11-05-补充复活的死子系统与旧审计遗留)。原《项目清理审计记录》（`project-cleanup-plan.md`）已并入第八节后删除。
- **2026-12-15**：第二节 P0 又修了 16 条。第 5–15、17、21 条修完；第 16、18、24 条修了一部分：K8、K11、K12 没动（K11、K12 在浅水文件里），`ResampleByLength` 的间隔没改。第 19、20 条（Tiny Glade 房子，本轮不碰）、22、23（要先定本意）、25（要改结构）没动。另修了 4.6 节末「范围外附带」的前两条，以及顺带查到的几处：`PrimNormal` 在空网格上取 -1 号三角形、`FillUVData` 负层数撞引擎断言、`ProcessAsync` 批量为 0 时除零。验证 = 增量构建 + 新测试 `PCGPlugins.ComputeShaderGenerator.BasicFunction.Inputs`、`PCGPlugins.GeometryScriptExtraEditor.Inputs`；其余改动没有测试覆盖。
- **2026-12-15（第二批）**：按[第七节](#七建议的处理顺序)第 2 步做了 4.5、4.6 两节不用先定本意的死代码与冗余逻辑：23 条修完，2 条修了一部分（L14、D13），3 条核过后不改（L12、L15、L21，原因写在各条里）。没碰：4.1、4.2（Tiny Glade）；藤蔓 `GeometryEditorActor.cpp` 的各条（没有自动测试兜底）；浅水文件里的各条（别的会话在改）；要先定本意或要连 usf 一起改的 R1、R3、R4、R6、L4、L6、L7、L10、L17。验证 = 增量构建 + 新测试 `PCGPlugins.GeometryScriptExtraEditor.Outputs`（焊接、体素合并、`FillUVData` 的正常输出）+ MeshBoolean、NaniteCut 的现有测试，共 11 条全过；MeshFill、悬崖、范围生成、GPU 树、资产处理、地形这几处的改动没有测试覆盖，只验证了编译。
- **2026-12-15（第三批）**：按[第七节](#七建议的处理顺序)第 4 步清了 4.5、4.6 两节的多余判空，29 条修完：4.5 的 N1–N4、N9、N11，4.6 的 N1–N14、N16–N24。处理原则：
  - 引擎保证非空的直接删，包括 `NewObject`、`CreateDefaultSubobject`、`GetDefault<>`、`RegisterExternalBuffer` 的结果，以及 `GetComponents`、`TActorRange` / `TActorIterator`、`TFieldIterator`、选中集产出的元素；
  - 靠调用方保证的改成 `check`。

  顺带补了两处真实的空指针风险（4.6 K16、K17）。

  没碰：
  - 藤蔓（4.5 N5、N6、N7、N10），没有自动测试兜底；
  - 浅水（4.5 N8、4.6 N15），别的会话在改；
  - 4.3、4.4 的判空（GPU 网格 14 条、生成器框架 22 条），留到下一批；
  - 4.1、4.2（Tiny Glade），本轮不碰。

  验证：增量构建通过，21 条测试全过。这 21 条是第二批那 11 条，加上 PEP 的路网存盘、ViewEdit 浮窗、窗笔刷、城市画笔各测试；日志告警与第二批完全一致。EditorShortcuts、GSEE 的植被与体素取点、笔刷模式的绘制路径、地形、资产处理、HLOD 烘焙这几处的改动没有测试走到，只验证了编译。
- **2026-12-15（第四批）**：接着清 4.3、4.4 两节的多余判空，处理原则同第三批。两节由子代理分头改，主会话逐个文件对照备份看 diff，并回原文件核对前提。
  - 4.3（14 条）：12 条修完。G3-21 已不存在：11-21 做 G3-05 时，回读改走 `ReadGraphSync`。G3-34 核过不改：它是公开 API。
  - 4.4（22 条）：18 条修完，N21 修一部分。N16、N17 已不存在：11-05 随缓存子系统删了。N20 核过不改：它是公开 API。

  顺带改了四处：
  - `UCSMesh::BeginDestroy` 的渲染命令改成 `MoveTemp` 捕获，记在 G3-09。原来按值拷贝，渲染线程先跑完时，`~FCSMeshResident` 会落在游戏线程上。
  - 实例化代理销毁时把诊断状态置为 Done，让 G3-32 的前提在本文件内成立。
  - 改了 `CSMeshBuild.h` 那句「只有分配失败返回 null」的注释（G3-11）。
  - 删了 `CommitPaintInstances` 里随 N02 走不到的判空。

  验证：
  - 增量构建约 2.3 分钟。
  - 跑了整个 ComputeShaderGenerator 模块，加上第三批另外那几组，共 337 条，168 s 全过。浅水 `Solver.Downhill`、`SourceSpread` 这次也过了。
  - 新增的告警都是多跑的测试组本来就有的，条数与 12-05 整模块那次相同；第三批那 67 条告警一条没少。
  - 以下改动没有测试走到，只验证了编译：
    - 笔刷缓存（N02 和 `CommitPaintInstances`）；
    - N03 体素那一半；
    - N13 体素回读那个调用方；
    - `IsCSGeneratedResultActor`（N15）；
    - 地形捕获（N18）；
    - `DrawSmoothSplinePoints`（N19）；
    - GDF 渲染线程任务（N22）；
    - `UCSMesh::BeginDestroy`（只在 GC 时走到）。

  判空还剩：
  - 4.1 房子 11 条、4.2 地面 16 条，属于 Tiny Glade，本轮不碰；
  - 藤蔓 4 条；
  - 浅水 2 条。
- **2026-12-15（第五批）**：接着做 4.3、4.4 两节不用先定本意的冗余逻辑与死代码，共 30 条：26 条修完，1 条核过后不改（L08，原因写在该条里），3 条已不存在（G3-22、L12、L17）。两节的重复与别名（4.3 的 8 条、4.4 的 11 条）要先定公共代码放哪，没碰。4.3、4.4 由子代理分头改（含 D15），主会话逐个文件对照备份看 diff，并回原文件核对前提；D16 由主会话做。

  顺带改了三处：
  - G3-17 之后，`FCSGpuMeshSceneProxy` 基类那份 `GetDynamicMeshElements` / `GetBatchMaterials` 没人走到，删了，`GetBatchMaterials` 改纯虚；两个叶子各有自己的实现。
  - G3-29 同款的回读检查还有 4 处：`CSGroundActor.cpp`、`CSNaniteCut.cpp`、`CSNaniteCutBake.cpp`，以及 `CSGpuInstancedMeshComponent.cpp` 两处前置的 `Pooled.IsValid()`，一并删了。
  - `MeshGeneratorLandscapeCapture.cpp` 的渲染命令 lambda 少捕获一个没用的 `TexSize`。

  验证：
  - 增量构建约 4 分 20 秒（改了 `ComputeShaderGeneral.h`、`ComputeShaderMeshGenerator.h` 等公共头）。
  - 构建通过后才删两个 usf kernel，再新开编辑器跑测：
    - `BasicFunction.usf` 的 `TreeWind`；
    - `StaticMeshPointSampler.usf` 的 `LandscapeHeightmapToTrianglesCS`，连同只有它用的 `LHM_WorldOriginXY`、`RW_TriangleVerts`。
  - 跑了与第四批相同的一组，337 条 165 s 全过，着色器编译无报错。逐条比较告警，与第四批只差 `FleshSim.Diagnostics.StackSweep` 那次碰上的 48 条遥测上报 LogHttp 网络告警。
  - 以下改动没有测试走到，只验证了编译：
    - `TriangleIntersectsBox`（L15）；
    - `AddCSSurfaceVoxelPasses`（L03）；
    - `SurfaceVoxelsToOpenGpuMesh`（L18）；
    - `GetResultAssetBaseName`（L14）；
    - GDF 点采样（L16）；
    - L13 的两个函数；
    - `BuildDefaultResultAssetPath`（G3-40）；
    - `Test()`（D15）。

  核对时发现的既有问题：
  - Colors 缓冲「清成 1」（L06 那处）其实是整数清除；L08 那处的别名让空结果丢了 VoxelSize。这两条第六批修了，见下。
  - 没改：`CSMeshOps.cpp:951-959` 有一份 L03 同款的 SRV 回退；`ComputeShaderShallowWater.cpp:909` 的 lambda 捕获了没用的 `this`。这两个文件另有改动在进行，没碰。
  - 没改：D16 之后，藤蔓调试项里有 4 个字段在 C++ 里没人读了（见 D16 那条），可以接着删，删前同样要做资产检索。
- **2026-12-15（第六批）**：用户「修复」= 修第五批核对时发现的两个既有缺陷。每条补一个测试，两个测试都先在修复前跑过、确认失败。
  - Colors 缓冲的清除（L06 那处）：
    - 缓冲区 UAV 的 `AddClearUAVPass` 只有 `uint32` 重载，`1.0f` 被转成整数 1。修复前读回的三个角点都是位模式 `0x00000001`（约 1.4e-45），不是 1.0。
    - 只有没有哪一趟写颜色的角点吃这个值：地形初始 soup（只写位置和法线），以及没有 MeshDescription、走渲染回退的静态网格。编辑器里的静态网格走 MeshDescription 提取，颜色由 CPU 给，所以 `MeshBoolean.GpuParity` 里的方块一直是白的。
    - 改法：lambda 改用 `AddClearUAVFloatPass`；`CSHelper::CreateClearedTypedBuffer` 的两个 float 重载也改用它。带 SRV 的那个当时改了，不带 SRV 的那个（布尔切分的 `CutP0` / `CutP1` 在用）漏了，出落点方案时补上。4 处调用都在 float 格式上清 0，位模式不变。
    - 输出会变：颜色缓冲只有 MeshBoolean 读（`ComputeShaderMeshBoolean.cpp:702`），它的结果里来自地形和渲染回退网格的面，顶点色从近乎 (0,0,0,0) 变成白色，与 `MeshBoolean.usf` 的注释和 CPU 路径的 `DefaultColor` 一致。
    - 新测试 `ComputeShaderGenerator.BoxSceneSoup.LandscapeCornerDefaults`：一个三角形的地形 soup，读回颜色、切线、副切线缓冲，要求颜色为白、切线为 0。
  - L08 的别名：
    - `StoreSurfaceVoxelTextureData` 的空分支先把 VoxelSize 读进局部变量，再清缓存。
    - 只在 GPU 出了体素、CPU 清洗后一个不剩时走到。修好后 `LastSurfaceVoxelData`、贴图句柄和 `LastSurfaceVoxelGPUBuffers` 的 VoxelSize 都是这次的体素尺寸，原来是 0。
    - 新测试 `ComputeShaderGenerator.MeshGenerator.EmptyVoxelStoreKeepsSize`：把成员自己传给空结果的 store，要求 VoxelSize 保留。
    - L08 那几行仍不删，理由更新在该条。
  - 验证：
    - 构建 206 s：改了公共头 `ComputeShaderGenerateHelper.h`，重编 23 个编译单元（含 `CSRoadNet`、`PCGEditorProcess`），只有既有的 C4305。
    - 跑了与第五批相同的一组加两个新测试，339 条 252 s 全过（这次另有一个 Godot 4.6 进程占着显卡，比上次慢）。逐条比较告警，与第五批完全相同，两个新测试没有告警。
    - 补不带 SRV 的那个之后：构建 186 s，只有既有的 C4305；`MeshBoolean` 4 个测试加 `LandscapeCornerDefaults` 共 5 条全过（`w12p5mb`，37 s）。
- **2026-12-15（第七批）**：用户「一起做」= 按[落点方案](Plan_StructuralDedup.md)做完 4.3、4.4 剩下的结构性去重：方案第二节直接做的 8 件，加第六节 6 件按建议定（U01 旧路径改走新接口、A01 删转发、G3-35 改 `check`、U06 估算也按 tag 筛、G3-37 不改、A02 用重定向）。15 条修完，G3-37 不改，各条写在最后一列。
  - 分工：用户要「多分几个subagent一起执行」。两轮共 5 个子代理按文件分头改（G3-07/G3-43/G3-35；U07/U09/U11；U04；布尔一侧的 A01/G3-35/U06；显存预算一侧的 U06），生成器一侧（G3-06/U05、U01、U02、A01、A02 和 U06 的共享枚举）主会话改；主会话逐个文件对照备份看 diff。最后另起一个子代理只读审查全部改动，没找到正确性问题，几处收尾见下。
  - U01 先实测再定（`Bench.SurfaceVoxels.*`，10 格、500 万三角）：
    - 改前：旧路径首轮显存增量 468.6 MB（两次相同），录进调用方的图 432.0 MB；热跑耗时在 7.8–10.5 s 之间跳（显卡另有 Godot 在用），两边的差别在这个噪声里。
    - 改后（`w12p9b`、`w12p9c`，各自单独进程）：生成器回读 474.3 MB、热跑均值 8840 ms；录进调用方的图 432.0 MB、8801 ms。生成器回读多 5.7 MB，估计是中间 buffer 从 buffer 池改由 RDG 的 transient 堆出；耗时不变。要回读时的阻塞 flush 从两次变成一次。
    - 行为变化：只有地形、没有静态网格的场景，旧路径一批都不跑、不出体素；现在地形也体素化。
  - 审查后的收尾：
    - G3-35 之后 `RecordRoadMesh` 恒为真，改成不返回值。它、`RoadBuilderShaders.cpp`、`CSNaniteCut.cpp` 在编辑里置的成功标志改用 `EditMeshSync` 的返回值；道路异步写那条走不到的告警连同标志结构删掉，同步那处的报错改成「拒绝了编辑」。
    - `BuildBoxSceneTriangleRequests` 在 U01、U02 之后没有调用方，删掉；`MakeBoxSceneCollectOptions` 注释里的「三个调用点」改成不写数（现在 6 处）。
    - 两处排版：单语句循环体去掉花括号、`if` 与语句合成一行。
    - 笔刷缓存里那行用不上的 `#include "Engine/TextureRenderTarget2D.h"`（U10 核对时看到的）删掉。
    - 不改：地形捕获一张都没渲染出来时不再 flush。拿到 false 的调用方都不读那张 RT，要读也是走引擎自带 flush 的接口。
  - 新增 4 个测试，先在改前的代码上跑过（`w12p7a`）：
    - `SurfaceVoxels.BatchedPathsMatch`：同一场景的生成器回读、生成器留下的 GPU buffer、录进调用方的图，三路比「不同格的集合」，模糊 0、1 两档。最初按体素数比，下面那个竞争让每次的数都不同，改前的代码自己跟自己比都对不上，所以改成比格；与别的格同键的格撇开不比（`CSSVTest_SameCellsApartFromSharedKeys`），这个场景没有这样的格。
    - `SurfaceVoxels.LandscapeOnly`：只有地形的场景。改前失败（旧路径不出体素），改后两路都出 7185 个格；同键的 4 个格撇开不比，见下。
    - `LandscapeCapture.Outputs`：三个捕获入口输出的像素摘要，改前改后相同。
    - `Redirects.VineSourceDebugCall`：`BP_VineSource` 里调旧函数的那个节点按重定向解析到现有函数。
  - 验证：
    - 全部改动构建 178 s，审查收尾后增量构建 196 s 和 24 s，都只有既有的 C4305。
    - 标准测试集加这 4 个，343 条 168 s 全过（`w12p9a`）。逐条比较告警，与第六批那 339 条完全相同；多出的 3 条都在新测试里，是下面那个竞争的「overflow」误报。
    - 审查收尾后重跑（`w12p10a`、`w12p10r`）：标准测试集 343 条 176 s，只有 `SurfaceVoxels.LandscapeOnly` 失败一次，录进调用方的图那一路少了一格（7184 对 7185）。查下来是下面那个竞争在同键的格上整格丢失，那一路的 pass 本批只改了注释；两条体素测试改成撇开同键的格再比、日志记下撇开几格，补跑两次（`w12p11s`、`w12p11t`）都过，地形场景撇开 4 格，3 格场景 0 格。其余 342 条的告警与 `w12p9a` 逐条相同。道路批（`TiledMesh` 和 `CSRoadNet` 13 组）83 条 262 s 全过，告警与 12-14 的 `w12pp_R` 相同。
    - 无头编辑器加载并编译 `BP_VineSource`（不存盘）：没有编译告警或报错，资产未变。加载时那两条 `LogLinker` 告警（`VineMeshComponent`、`CSDisplayComponent` 类不存在）以前的跑测都有，与本批无关。
    - 以下改动没有确认有测试走到，只验证了编译：U11（GDF 采样服务）；U09 的 `ConvertToUVATexture*`（`ComputeShaderBasicFunction.cpp` 的连通域、扩边等在用）。
  - 核对时发现的既有问题（都没改）：
    - 表面体素 kernel 有竞争（`Shaders/Private/StaticMeshPointSampler.usf` 的 `AppendSurfaceVoxel`）。两个 UAV 都不是 `globallycoherent`；抢到一个格的线程先写格、再发布下标，后到的线程只用普通读轮询 16 次：
      - 等不到下标就丢掉这次贡献（`Counter[1]++`）：3 格的测试场景每次约 70 万次，10 格的 bench 约 370 万次；
      - 读到旧的格内容就接着探测，把同一格再插一次：43132 个格出 43528–43565 个体素，约 1% 是重复的。
      - 丢之前不看槽位里是哪一格。键是 `HashCell` 的 32 位哈希，里面那步 XOR 让 (x, y, z) 与 (−x, −y, z) 在 x、y 末尾 0 的位数相同时同键；越过盒子的三角形在盒子 min 角旁留下负坐标的格，就会和角旁别的格同键。同键的两格同时插入时，后一格这段时间的贡献全丢，偶尔整格丢失。只有地形的那个测试场景有 2 对这样的格：同一份输入连跑 200 次，只有这 4 个格时有时无（各缺 2、22、15、11 次），200 次里 50 次少一格；`w12p10a` 那次失败就是这个。

      所以体素数、丢弃数、法线等累加量每次不同；不同格的集合除同键的格外不变。生成器把丢掉的贡献报成「Voxel buffer overflow … Increase MaxVoxels or VoxelSize」，是误报。模糊那档 CPU 清洗多丢的 2 个都是重复格。
    - 快速构建的静态网格提取不到。`FStaticMeshLODResources::BuffersSize` 只在 `SerializeBuffers` 里赋值，快速构建（`bDoFastBuild`）出来的网格这里是 0；`CSMeshGenInternal::ResolveResidentRenderLOD` 按 `BuffersSize <= 0` 拒掉，可这种网格的 buffer 是全的，是否常驻前面已按 `GetCurrentFirstLODIdx` 判过。`CSStaticMeshAssetSink.cpp:58` 不提交 MeshDescription 时就走快速构建。新函数把这个前提写在注释里，判断没改。
    - `CSMeshOps.cpp` 还有 4 条，`CSRoadNet` 还有两份解包，见[落点方案](Plan_StructuralDedup.md)。

## 结论摘要

- 只收 high / medium 置信度，共 338 条：

  | 类别 | 条数 |
  | --- | --- |
  | 多余判空（null-unnecessary） | 98 |
  | 冗余逻辑（redundant-logic） | 85 |
  | 重复（duplicate） | 66 |
  | 死代码（dead-code） | 50 |
  | 空指针风险（null-risk） | 22 |
  | 单行转发（alias） | 12 |
  | 其它缺陷 | 5 |

- **最该先处理的是约 25 处真实缺陷，而不是多余判空**，见[第二节](#二要先修的真实缺陷p0)。其中包括：
  - 一处对象被 GC 回收后仍被使用；
  - RDG lambda 悬空引用；
  - 缓冲大小写反；
  - 几处越界读写和整数除零；
  - 二十多处蓝图可达的空指针解引用；
  - 两处房子逻辑错误。
- 多余判空大多是机械性的，比如 `NewObject` 之后判空、守卫之后重复判空、内部函数的所有调用点都传非空。这类改动风险低，收益主要是可读性，适合修完缺陷后按模块批量清理。
- 值得做的结构性去重见[第三节](#三值得做的结构性去重p1)。最大的几块是：
  - 场景代理里已经没有使用者的「自持 buffer」模式；
  - 藤蔓构建里约 250 行不可达代码；
  - 悬崖与 MeshFill 约 200 行复制；
  - 新旧两条表面体素管线约 200 行复制；
  - 楼梯、墙、房子各写一份的延迟重求值机制。

| 组 | 范围 | 规模 | 条目 | 其中缺陷 / 风险 |
| --- | --- | --- | --- | --- |
| [4.1](#41-房子) 房子 | `CSHouse*` | 35 文件 / 1.9 万行 | 37 | 2 处逻辑缺陷 |
| [4.2](#42-地面--楼梯--墙--样条块) 地面 / 楼梯 / 墙 | `CSTinyGlade*`、`CSGround*`、`CSStairs*`、`CSWall*`、`CSSplineBlock*` | 42 / 1.7 万 | 38 | — |
| [4.3](#43-gpu-网格) GPU 网格 | `CSMesh*`、`CSGpuMesh*`、`CSGpuInstanced*` 等 | 37 / 1.7 万 | 43 | — |
| [4.4](#44-生成器框架与核心) 生成器与核心 | `ComputeShaderMeshGenerator*`、`ComputeShaderBasicFunction` 等 | 36 / 1.3 万 | 80 | 5 处缺陷、5 处风险 |
| [4.5](#45-功能模块) 功能模块 | 藤蔓、Nanite 截面、Mesh Boolean、浅水、MeshFill / 悬崖 | 36 / 1.9 万 | 45 | 1 处越界、2 处风险、2 处疑似缺陷 |
| [4.6](#46-编辑器模块) 编辑器模块 | `PCGEditorProcess`、`GeometryScriptExtraEditor`、`EditorShortcuts` | 74 / 1.5 万 | 95 | 15 处风险、3 处缺陷 |

## 一、审查方法与判定口径

1. **脚本扫描出线索。** 扫了三类：跨文件连续 8 行以上的完全重复块（生产代码 86 对）、在整个 `Source/` 里只出现一两次的函数名、`NewObject` 后紧跟判空这类机械模式。脚本结果只当线索用。
2. **6 个只读子代理逐条核实。** 按功能域分组，读调用点、对照 `D:\UnrealEngine-5.7.4-release` 的引擎源码，只收能用 file:line 给出证据的条目。
3. **人工复核。** 我又亲自复核了其中 30 多条，全部属实，见[第五节](#五复核记录)。

「多余判空」的判定标准是：能证明指针在该处不可能为空。具体包括以下情形：
- 刚由 `NewObject`、`MakeShared`、`MakeUnique` 创建（`NewObject` 先 `check` 再构造，不会返回空）；
- 构造函数里的 `CreateDefaultSubobject`；
- 同一函数里已经被守卫过，之后没有重新赋值；
- `IsValid(X)` 已经包含判空，再写 `X &&` 是重复的；
- `delete nullptr` 本身就是安全的；
- 内部函数的每个调用点都传非空——这种情况必须逐一列出调用点作证据。

不计入多余判空的情形见[第六节](#六按口径不报的检查)。

## 二、要先修的真实缺陷（P0）

「复核」列打 ✔ 的，是我亲自读代码核实过的；标「✅ 已修」的已修复，没写日期的是 2026-10-24 修的。

| # | 位置 | 问题 | 后果 | 条目 | 复核 |
| --- | --- | --- | --- | --- | --- |
| 1 | `ComputeShaderGenerator/Public/MeshGeneratorBrushCache.h:16-20` | `AMeshGeneratorBrushCache` 的三张缓存渲染目标是普通 `TObjectPtr` 成员，没有 `UPROPERTY`，模块里也没有 `AddReferencedObjects` | 下一次 GC 就会回收它们，之后继续读写已释放的对象，并交给渲染线程 | 4.4 X01 | ✔ ✅ 已修 |
| 2 | `ComputeShaderBasicFunction.cpp:354` 等（修复时查全：4 个文件共 31 处，还包括按引用捕获的 `MeshHeightTextures`） | RDG pass 的 lambda 写 `[&PassParameters]`，按引用捕获了局部指针 | `GraphBuilder.Execute()` 执行 lambda 时这个局部变量已经失效，属于未定义行为 | 4.4 X02 | ✔ ✅ 已修 |
| 3 | `ComputeShaderBasicFunction.cpp:229, 234` | `CreateRWBuffer` 的元素数和每元素字节数两个实参写反 | 结果缓冲只有所需大小的 1/4，3/4 的写入被丢弃 | 4.4 X03 | ✔ ✅ 已修 |
| 4 | `ComputeShaderMeshFill.cpp:243-257`、`ComputeShaderCliffGenerate.cpp:426-440` | 循环按资产数走，每轮却读 `GenerateDatas[i]`；切片号也用错了 | 资产数多于迭代次数时触发数组越界断言；纹理数组切片写错 | 4.5 U1 | ✔ ✅ 已修 |
| 5 | `ComputeShaderBasicFunction.cpp:165-171` | `DrawLinearColorsToRenderTarget16` 写越界 | 颜色数多于像素数时堆越界写 | 4.4 X04 | ✅ 已修（12-15） |
| 6 | `ComputeShaderBasicFunction.cpp:702, 720` | `SampleSpline` 采样失败时少 Add 一项 | 后续按下标读时越界 | 4.4 X05 | ✅ 已修（12-15） |
| 7 | `GeometryScriptExtraEditor/Public/GeometryAsync.h:19-22` | 先算 `NumInput / NumThreads`，后判 `NumThreads == 0` | 输入少于每线程处理量时整数除零，直接崩溃 | 4.6 L3 | ✔ ✅ 已修（12-15） |
| 8 | `GeometryGeneral.cpp:762-765` | 循环条件该用 `&&` 却写成 `\|\|`；空网格时先执行 `% 0` | 完成后仍空转；空网格整数除零 | 4.6 L2 | ✅ 已修（12-15）：除零；「空转」是 `\|\|` 的正常行为，不改（见 4.6 L2） |
| 9 | `GeometryGeneral.cpp:1168, 1175` | UV 层数守卫差一 | 最常见的单层 UV 网格就会解引用空指针 | 4.6 K1 | ✔ ✅ 已修（12-15） |
| 10 | `GeometryGeneral.cpp:1134, 1295, 1357` | 不判颜色层；UV 层号写死为 2 | 普通网格默认没有颜色层，一进来就崩 | 4.6 K2、K3 | ✅ 已修（12-15）：不再崩；层号仍写死 2（见 4.6 K2） |
| 11 | `GeometryMathUtils.cpp:124` 等 6 处 | 直接解引用默认为空的 `PolyPath.Path` | 蓝图引脚取默认值即崩 | 4.6 K4 | ✅ 已修（12-15） |
| 12 | `GeometryGenerate.cpp:416, 436, 467` | `VDBMeshFromActors` 不判没设网格的组件和数组里的 None | 崩溃 | 4.6 K5 | ✅ 已修（12-15） |
| 13 | `PCGEditorProcess/Private/ComputeShaderLandscape.cpp:973-977` | `SimRiver` 不判 `SpawnActor` 的结果 | 类为 None 时崩；传了非 CSSW 子类时触发致命断言 | 4.6 K7 | ✅ 已修（12-15） |
| 14 | `PCGEditorProcess/Private/ComputeShaderLandscape.cpp:442` | 在渲染线程里调用要求游戏线程的 `GameThread_GetRenderTargetResource` | 开发版触发 `check(IsInGameThread())` | 4.6 附带 | ✅ 已修（12-15） |
| 15 | `ComputeShaderBasicFunction.cpp:478, 596, 697, 829-846, 1215` | 五个蓝图可调函数不判参数或 `SpawnActor` 的结果；其中 `GenerateMapCliff` 被 `UEW_CliffGenerate` 使用 | 蓝图传 None 即崩 | 4.4 R01-R05 | ✅ 已修（12-15） |
| 16 | `GeometryGeneral.cpp:1419` 等 | `AddCustomAttribute` 永远返回 null；约 15 个 BlueprintCallable 不判 `TargetMesh` | 蓝图节点串联时崩溃 | 4.6 K8、K9 | 🟡 12-15 修了 K9，K8 没动 |
| 17 | `ComputeShaderMeshFill.cpp:245`、`ComputeShaderCliffGenerate.cpp:178-185` 等 | 资产数组可能有空元素；渲染目标没有先懒创建就被使用 | 渲染线程解引用空指针 | 4.5 K1、K2 | ✅ 已修（12-15） |
| 18 | `PCGEditorProcess` 多处 | `Box` 别名属性、`GetMeshDescription`、`CreateAsset` 的结果、`EditLayer` 等未判空 | 特定条件下崩溃 | 4.6 K10-K15 | 🟡 12-15 修了 K10、K13–K15；K11、K12 在浅水文件里，没动 |
| 19 | `ComputeShaderGenerator/Private/CSHouseActor.cpp:702-733` | 道路绕过周长起点时，判窗用的开口表是乱序的 | 窗户的取舍可能判错 | 4.1 H02 | ✔ |
| 20 | `CSHouseActor.cpp:3886, 4041` | 尖顶和门扇组件的「失效自愈」实际不生效 | 组件被销毁后补不回来，计数却照记 | 4.1 H01 | |
| 21 | `PCGEditorProcess/Private/CSAssetProcess.cpp:56` | `CaptureMeshHeight` 的出参从来不赋值 | 蓝图拿到的永远是 None，下游静默不工作 | 4.6 K6 | ✔ ✅ 已修（12-15） |
| 22 | `ComputeShaderCliffGenerate.cpp:254-276` | 2×GroupCount.X 趟 GPU pass 的输出被随后的 Blur 整幅覆盖 | 白跑；或者本意的乒乓根本没生效 | 4.5 R1 | |
| 23 | `GeometryEditorActor.cpp:4100` | `SetHiddenInGame(false)` 下一行就被改回 true | 要么是死语句，要么是显示 bug | 4.5 R6 | |
| 24 | `GeometryMathUtils.cpp:134-206` | `ResampleByLength` 的间隔算法疑似错误；`NumIterations<2` 时写到 [-1] | 结果不对；越界写 | 4.6 P6 | 🟡 12-15 修了越界写；`ResampleByLength` 的间隔没改（改了会变现有输出，待定） |
| 25 | `GeometryGenerate.cpp:823-841, 958-1004` | 在 TaskGraph 工作线程上调用 `NewObject` 和 GeometryScript | 线程不安全 | 4.6 附带 | |

## 三、值得做的结构性去重（P1）

| 主题 | 位置 | 内容 | 条目 |
| --- | --- | --- | --- |
| 场景代理的「自持 buffer」模式已无使用者 | `CSGpuMeshSceneProxy.*` | 两个子类都是 final，都借用常驻集。可以删掉两个纯虚 hook、分配块、owned 尾段、恒为零的字段，以及 5 个零调用函数 | 4.3 G3-01、G3-02 |
| 藤蔓构建里的不可达路径 | `GeometryEditorActor.cpp` | 约 250 行 CPU 体素重打包和 5 个 helper；legacy 输出路径；一个白编译的 shader 排列 | 4.5 D1、D2、D8 · 🟡 D1 已删（2026-11-05），D2、D8 未动 |
| 死掉的 GPU 辅助函数 | `ComputeShaderBasicFunction.cpp`、`ComputeShaderMeshGenerator.cpp` | `RasterizeTriangleSoupToHeightmapRDG`、约 130 行的 `UpdateTextureArray`、`DrawCopyTexture`、`BuildTextureArray`、`BlurTextureRDG`，以及它们的 shader | 4.4 D01-D05 · ✅ 2026-11-05 已删 |
| 悬崖与 MeshFill 互相复制 | 两个 cpp | 约 200 行，其中包括上面第 4 条的共有越界、白付的阻塞回读和无用 buffer | 4.5 U1、R2、R3 |
| 新旧两条表面体素管线 | `ComputeShaderMeshGenerator.cpp:2378-2573 ↔ 2705-2978` | 约 200 行 buffer 分配与 pass 设置重复。改之前要实测 TDR 和峰值显存 | 4.4 U01 · ✅ 2026-12-15 已合（旧路径改走新接口） |
| 延迟重求值机制写了三份 | 楼梯、墙、房子 | 上提到 `ACSTinyGlade`，样条观测抽成 `FCSSplineChangeObserver` | 4.2 G2-01、4.1 H24 |
| 抓手 actor 写了三份 | `CSHouse{Resize,Ridge,Height}HandleActor` | 抽一个抽象中间类，Spawn / Get 改成模板 | 4.1 H10、H18 |
| 重复的头文件 | `GeometryAsync.h`、`PCGPluginDebug.h` | CSG 里那份 `GeometryAsync.h` 没人包含；`PCGPluginDebug.h` 的 Private 副本可以删（即[结构方案](Plan_PluginStructure.md)的 `src-2`） | 4.6 D1、4.4 D12 · ✅ 2026-11-05 已删 |
| GeometryScriptExtraEditor 内部复制 | `FoliageConverter`、`GeometryGenerate`、`GeometryGeneral` | 同一段前置写了 6 份；收集逻辑 3 份；`WeldVertices` 约 230 行照抄引擎算法 | 4.6 P1-P3、P5、P9 |
| 拖动时反复重算 | 房子框架容量、楼梯把手 | 每帧多次全量重算 | 4.1 H11、4.2 G2-16 |
| 顶点打包函数 | `CSGpuInstancedMeshComponent.cpp`、`CSMeshOps.cpp`、`CSMesh.cpp` | C++ 侧还有多份；shader 侧已在 10-23 合并进 `CSPackedVertex.ush` | 4.3 G3-07 · 🟡 两份已合进 `CSPackedVertex.h`（2026-12-15），`CSMeshOps.cpp` 与 `CSRoadNet` 的未动 |

## 四、逐组明细

「置信度」列标「已复核」的，是我亲自核实过的。

### 4.1 房子

范围：`CSHouse*`，35 个文件、约 1.9 万行。路径相对 `Source/ComputeShaderGenerator/`。37 条：null-unnecessary 11、dead-code 4、duplicate 12、redundant-logic 8、alias 2。

| ID | 类别 | 位置 | 问题与证据 | 建议 | 置信度 |
| --- | --- | --- | --- | --- | --- |
| H01 | redundant-logic（缺陷） | `Private/CSHouseActor.cpp:3886, 3895, 4041, 4061` | 尖顶 / 门扇的 `bAllValid` 短路（3859 / 4025）本意是组件被销毁后自愈，但循环只在 `!IsValidIndex` 时新建，失效旧项直接 `continue`；`Discard` 只删下标 ≥ WantCount 的项，计数照样记成 WantCount（3911、4126）——失效组件永远补不回来 | 失效项原位重建并删掉 `continue`；或删掉 `bAllValid` 并改正注释 | medium |
| H02 | redundant-logic（缺陷） | `Private/CSHouseActor.cpp:730-733` | 注释说这次 `Sort` 只是兜底，不成立：环形求解会把 S0<0 的绕回段排最前（`CSHouseDoorRuns.h:140, 236-239`），596-619 先切出 0 号边、再切 N−1 号边，716 行判窗时 `CurrentOpenings` 是乱序的；而 `QueryFeatureReject` 的墩跨度判据要求按 (Edge, CenterS) 升序（`CSHouseProfile.h:1493-1496, 1541-1554`） | 在 702 之后、窗循环之前先排一次序，保留现在这次，改正 730-732 的注释 | medium（已复核） |
| H03 | dead-code | `Public/CSHouseSeam.h:370, 114` | `BuildCornerElements` / `SeamSeed` 只有单测引用；生产路径 `BuildSeamBricks`（`CSHouseActor.cpp:2658-2677`）和 `FCSHouseContact::Seed()` 各自又写了一份，单测测的不是生产路径 | 生产与单测共用一个 helper，或让单测改测生产路径 | medium |
| H04 | duplicate | `Public/CSHouseQuoin.h:98` | `IsQuoinCorner` 生产代码 0 引用（只有 `CSWallUnifyTests.cpp:394`）；`CSWall.cpp:702, 727` 把同一判据内联了两遍（阈值 1e-4 与 1e-3 不一致） | 抽共享判据，三处都调它 | high · 🟡 2026-11-16 复查：重复仍在；「阈值不一致」不成立，1e-4 是凸性阈值、1e-3 是半角阈值，各自一致（见 [房屋审查 4.4](Review_HouseRedundancy.md#44-tiny-glade-房子墙与楼梯)） |
| H05 | duplicate | `Private/CSHouseActor.cpp:3445-3476` | 藤的三条材质判据重写了 `UCSGpuInstancedMeshComponent::GetMaterialUndrawableReason`（其余三类已改用组件版），口径已分叉：只看 `InstanceMaterial`，"还在编译"也报红 | 改调 `Component->GetMaterialUndrawableReason()` | medium |
| H06 | null-unnecessary | `Private/CSHouseActor.cpp:2217` | `!FrameComponent`：2185 的 `EnsureInstancedComponent(this, …)` 保证非空（`CSGroundShaperSteps.cpp:126-135`），2188-2189 已解引用 | 删掉 `\|\| !FrameComponent` | high |
| H07 | null-unnecessary | `Private/CSHouseActor.cpp:2009` | `!PillarBrickComponent`：1985 已 Ensure，1987-1988 已解引用 | 删掉这一项 | high |
| H08 | null-unnecessary | `Private/CSHouseActor.cpp:2360, 2407, 2411, 2416` | `RebuildFrame` 第一句 `EnsureFrameComponent` 已保证组件有效且 `Num()==1`，中间的 `Build*` 不碰组件 | 删除或改 `check` | high |
| H09 | redundant-logic | `CSHouseFrame.cpp:335`、`CSHouseDecor.cpp:426`、`CSHousePillar.cpp:158`、`CSHouseTile.cpp:564`、`CSHouseVine.cpp:852` | 上传 helper 只在元素数为 0 时返回空 SRV（`ComputeShaderGenerateHelper.h:120-124`），这五处之前都挡掉了空表 | 删除或改 `check(RecordRefs.SRV)` | high |
| H10 | duplicate | `CSHouse{Resize,Ridge,Height}HandleActor.cpp` | `ConsumeDragToHost`、`OnDetachFromHost` 和两个记账字段三份逐字相同；箭头组件 + `UpdateArrowPose` 两份，`CSStairsWidthHandleActor` 是第三份 | 抽抽象中间类（三者都是 NotBlueprintable + Transient，改继承不影响资产） | high |
| H11 | redundant-logic | `Private/CSHouseActor.cpp:2874-2902` | 每次 `RebuildFrame` 最多调 9 次 `EffectiveFrameCapacity`，每次全量重算砖层预算和 `BuildGableWalls`，拖动时每帧都走 | 每轮只算一次，用参数传下去 | medium |
| H12 | duplicate | `Private/CSHouseActor.cpp:2259, 2648, 2737, 2787, 2916, 2975` | 六个砖构建函数开头同一段 `FBrickParams` 初始化；种子表达式重复 4 次、Gable 转换重复 3 次 | 抽 `MakeFrameBrickParams` / `GetBrickSeed` / `ToBrickGables` | high |
| H13 | duplicate | `Private/CSHouseDecor.cpp:87` | `CSHouseDecor::Hash01` 与 `CSHouseVine::Hash01`（:113）逐字相同，都是导出 API；柱和瓦已用后者（`CSGpuInstancedMeshComponent.cpp:84` 是第三份） | 删掉 Decor 那份 | high · ✅ 2026-11-05 已删 |
| H14 | dead-code | `Private/CSHouseActor.cpp:59` | `CSHouse_WallUV` 0 处调用；1808 行把同一式子内联了一遍 | 删除，或让 1808 改用它 | high · ✅ 2026-11-05 已删 |
| H15 | dead-code | `Public/CSHouseProfile.h:1560` | `CSHouse_FeatureRejectText` 全工程 0 调用 | 删除 | high · ✅ 2026-11-05 已删 |
| H16 | alias | `Private/CSHouseActor.cpp:79` | `CSHouse_AppendFootprintHash` 只转发 `AppendQuantizedHash`，8 个调用点（744、1116、2487、3348、3747、3852、4013、4364），1620 已直调后者 | 内联后删除 | high · ✅ 2026-11-05 已删 |
| H17 | duplicate | Frame / Decor / Pillar / Tile / Vine 的打包函数 | 五份结构相同的 RDG 打包样板（注册外部 buffer → UAV → 空表清零 → 上传 → AddPass → SetBufferAccessFinal） | 抽模板 helper，参数用 lambda 填 | medium |
| H18 | duplicate | `Private/CSHouseActor.cpp:1495-1552；1430, 1743, 1753` | `Spawn{Edge,Height,Ridge}Handle` 三个函数体相同；`Get{Roof,Height,Base}Handle` 只差 Side | `SpawnHandle<T>` + `FindHeightHandle(Side)` | high |
| H19 | duplicate | `Private/CSHouseActor.cpp:3042, 3117, 3369, 4399；3066-3078 ↔ 3144-3156` | 四个 `Is*Drawable` 包装结构相同；接缝与窗的房体 / 墙材质 / Masked 六条检查逐字相同；组件状态检查链 4 份 | 抽三个私有 helper | medium |
| H20 | redundant-logic | `Private/CSHouseActor.cpp:915` | `GetRoofDesc` 的 `bFlat` 与 `IsFlatRoof`（1290-1293）是同一判据写两份 | 共用一个判据函数 | high |
| H21 | null-unnecessary | `Private/CSHouseActor.cpp:2520, 2534, 2559, 2581, 2605, 2638, 2713, 3086` | `Contacts` 是私有非 UPROPERTY 数组，只有 2546、2560 两处写入，写入前都查了 `IsValid`，表里不可能有空 `TSharedPtr` | 删除这些判断（`AuditContacts` 保留） | high |
| H22 | null-unnecessary | `Private/CSHouseActor.cpp:1975；4294, 4301, 4372` | `CSHouse_BuildBoundsToComponent` 的 5 个调用点都在 `Ensure*` / `IsValid` 之后；摆件路上的 nullptr 分支走不到，`Num` 相等比较恒真 | 去掉 `!Component` 与恒真比较 | medium |
| H23 | null-unnecessary | `Private/CSHouseActor.cpp:180` | `ResolveGroundAndSubscribe` 唯一调用点 1029 在 1024 的 `!GetWorld()` 提前返回之后 | 改成 `if (!Ground)` | high |
| H24 | duplicate | `Private/CSHouseActor.cpp:178-244` | 地面订阅的五个函数和三个成员与 `CSWallActor.cpp:214-256` 同一套逻辑（同属 `ACSWallBase`），已出现细微分叉 | 上提到 `ACSWallBase`（注意房子的 Ground 是 EditAnywhere，墙的是 Transient） | medium |
| H25 | duplicate | `Private/CSHouseActor.cpp:4552-4616` | `DebugBakeFrameBricksSync` 与 `CSGroundActor.cpp:3098-3164` 约 40 行同构 | 抽 editor-only 共享 helper | medium |
| H26 | duplicate | `CSHouseDecor.cpp:75；CSHouseVine.cpp:201, 499；377 ↔ 506` | 按 EdgeIndex 找墙带 3 份，(S,Z)→世界坐标 2 份（注释自己写着"逐字同源"） | 提供 `FindStrip` 与 `FWallStrip::ToWorld` | high |
| H27 | null-unnecessary | `Private/CSHouseHandleActor.cpp:27` | `MakeEditorGizmoProp` 的 7 个调用点全在构造函数里，传的都是刚 `CreateDefaultSubobject` 且已解引用的指针；头文件说 GroundShaper 也在用，已过期 | 删除或改 `check` | medium |
| H28 | null-unnecessary | `Private/CSHouseActor.cpp:2557` | `ReceiveContactFrom` 两个调用点（2547、2582）都传 `this` 给另一栋房，`!From`、`From==this` 走不到 | 删掉前两个条件 | medium |
| H29 | null-unnecessary | `Private/CSHouseActor.cpp:442, 456` | `RegisterFeatureMarker` 唯一调用点 `CSHouseFeatureMarker.cpp:337` 传 `this`，默认参数 nullptr 没人用 | 去掉默认参数，改引用 | medium |
| H30 | null-unnecessary | `Private/CSHouseFeatureMarker.cpp:290, 493` | `GetComponents` 不返回空指针（引擎 `Actor.h:3899-3906`）；`IsPieceInCurrentForm` 唯一调用点就是 290 | 删除 | medium |
| H31 | null-unnecessary | `Private/CSHouseLibrary.cpp:20` | `TActorRange` 默认带 SkipPendingKill（`EngineUtils.h:631`），`IsValid(House)` 多余 | 只留 `!IsTemplate()` | medium |
| H32 | redundant-logic | `Private/CSHouseDecor.cpp:407` | `Records.Num()` = Min(ByPalette, Palettes) ≤ `Work.Num()`，`!Work.IsValidIndex` 恒假 | 删掉前一半 | high |
| H33 | redundant-logic | `Private/CSHouseActor.cpp:3396` | 围合墙路径（`CSWall.cpp:772-781`）至少写 2 个采样，`GroundGaps` 不会为空 | 删除或改 `check` | medium |
| H34 | dead-code | `CSHouseRoof.h:359, 409, 451；CSHouseProfile.h:198；CSHouseTrim.h:85；CSHouseQuoin.h:83` | 六个 inline 函数生产代码 0 引用，只有单测在用；`CSHouseActor.cpp:1853` 的注释"全部调它"与事实不符 | 标"仅单测"或挪进测试 helper，改正注释 | medium |
| H35 | alias | `Public/CSHouseFeatureMarker.h:194` | `ResolveHostAndRegister` 只转发 `HandleDrag`；测试 12 处、`TinyGladeDemoRegression.py` 1 处在调 | 暂留，迁走调用方后再删 | medium |
| H36 | redundant-logic | `Private/CSHouseActor.cpp:1010 ↔ 2495` | `Tick` 与 `CanCommitSeams` 是同一个超时表达式 | 抽 `IsGizmoDragStale()` | high |
| H37 | duplicate | `Private/CSHouseActor.cpp:2183-2215` | 砖调色板配置与 `CSWallActor.cpp:529-552` 同构；`BaseSphere` 两行全工程 8 份 | 抽 `FPaletteBuffers::SetBaseBounds` | medium |

C++、Python、资产都没有引用、但按口径不建议直接删的 UFUNCTION：`GetPillarMesh`、`IsInGroundDrag`、`HasHost`、`QueryFeaturePlacement`（对插件与工程 Content 做过二进制名字检索）。

### 4.2 地面 / 楼梯 / 墙 / 样条块

范围：`CSTinyGlade*`、`CSGround*`、`CSStairs*`、`CSWall*`、`CSSplineBlock*`，42 个文件、约 1.7 万行。路径相对 `Source/ComputeShaderGenerator/`。38 条：null-unnecessary 16、dead-code 3、duplicate 11（1 条判定保留）、redundant-logic 8。

| ID | 类别 | 位置 | 问题与证据 | 建议 | 置信度 |
| --- | --- | --- | --- | --- | --- |
| G2-01 | duplicate | `Private/CSStairsActor.cpp:421-498, 512-515` ↔ `Private/CSWallActor.cpp:127-208`（头 278-297 ↔ 314-335） | 楼梯与墙的"标脏 → 编辑器 ticker → 补票"和样条 / 根组件变换订阅逐行同构；`CSHouseActor.cpp:989-1003` 是第三份延迟补票；EndPlay / Destroyed 也两两相同。三者唯一公共基类是 `ACSTinyGlade`（楼梯不经过 `ACSWallBase`） | 延迟补票上提到 `ACSTinyGlade`（仍由 actor 自己 Tick 兑现）；样条观测抽成非 UObject 的 `FCSSplineChangeObserver` | high · 🟡 2026-11-16 复查：补票已上提到 `ACSGpuMeshActor`；样条观测、EndPlay / Destroyed 等仍重复，尾巴见[房屋审查](Review_HouseRedundancy.md#44-tiny-glade-房子墙与楼梯) D01–D03、D16 |
| G2-02 | duplicate | `Private/CSGroundActor.cpp:570-575, 603-618, 1006-1010, 1051-1060, 3223`（另有 371-384） | 同一条派生链重建序列手写 5 份，611-612 注释"只有一个位置要维护"不成立；补画循环两遍（564-568 ↔ 594-598） | 抽 `RebuildDerivedChains(bIncludeMask)` | high |
| G2-03 | null-unnecessary | `Private/CSWallBase.cpp:74-77` | 71-73 刚对三个组件调过 `EnsureInstancedComponent(this, …)`（无效就 `NewObject`），`NotReady` 分支不可达 | 删除或改 `check` | high（已复核） |
| G2-04 | null-unnecessary | `Private/CSWallBase.cpp:90` | `if (VineLeafSeasonMID)` 紧跟 `UMaterialInstanceDynamic::Create`，引擎实现末尾无条件 `NewObject` 并返回（`MaterialInstanceDynamic.cpp:120-122`） | 去掉 if | high（已复核） |
| G2-05 | null-unnecessary | `Private/CSWallBase.cpp:115` | `if (!MID) return;` 理由同上 | 删掉 | high（已复核） |
| G2-06 | redundant-logic | `Private/CSGroundActor.cpp:3233` | `PostEditUndo` 先调 `EnsureMirrorInitialized` 再调 `RebuildGroundMesh`，后者在 347-348 自己会调，第二次白扫一遍 MaxAbsHeight | 删掉 3233 | high |
| G2-07 | redundant-logic | `Private/CSWallActor.cpp:761-762` | (A∧B)∨¬B ≡ A∨¬B，761 的 `&& bBuffersReady` 多余；`EnsureVineRig` 已做过预留与交接，762 实际不可达。`CSHouseActor.cpp:3354` 同款 | 761 只留前两项，删 762 | high（等价已复核）/ medium |
| G2-08 | duplicate | `Private/CSGroundActor.cpp:2263-2289` ↔ `2727-2750`；`HashFloat` 在 474、1377、2259、2700 与 `CSGroundRockShell.cpp:328` 共 5 份 | 地被与灌木的地面侧输入哈希逐行相同（这些哈希不存盘） | 抽 `CSGround_HashFloat` 与 `HashGroundSurfaceInputs` | high |
| G2-09 | dead-code | `Public/CSWall.h:111-114` | `FCSWallSkins::TurnDegrees` 全插件零调用，非反射 | 删除 | high（已复核） · ✅ 2026-11-05 已删 |
| G2-10 | dead-code | `Public/CSStairs.h:149-153` | `CSStairs::FNode` 全插件零引用 | 删除 | high（已复核） · ✅ 2026-11-05 已删 |
| G2-11 | dead-code | `Public/CSGroundCollisionComponent.h:48` | `GetCollisionTriangleCount` 注释说给测试用，但 Source / Tests / Scripts 都没调 | 删除或在测试里用上 | high（已复核） · ✅ 2026-11-05 已删 |
| G2-12 | duplicate | `Private/CSGroundCover.cpp:444-540` ↔ `Private/CSGroundStairs.cpp:278-358` | 两份 `DebugReadInstancesSync` 的回读 lambda 与收尾几乎逐字相同 | 在 `CSShaperSteps` 抽共享回读 | medium |
| G2-13 | duplicate | `Private/CSGroundActor.cpp:3098-3165` ↔ `Private/CSHouseActor.cpp:4552-4616` | 两个烘焙自检流程同构（同 H25） | `ACSTinyGlade` 放 protected static helper | medium |
| G2-14 | duplicate | `Private/CSStairsActor.cpp:303-354` ↔ `18-47` | 踏步砖上传把 `CSStairsActor_UploadPieces` 重写了一遍 | 砖也走 UploadPieces（合并后复跑 UploadCount 单测） | medium |
| G2-15 | duplicate | `Private/CSStairs.cpp:274-297` ↔ `18-36` | `BuildRunBricks` 重写了 `CSStairs_ResampleRun`；`Min(Seg+1, …)` 也多余 | 改调 `CSStairs_ResampleRun` | medium |
| G2-16 | redundant-logic | `Private/CSStairsResize.cpp:101-106`；`Private/CSStairsWidthHandleActor.cpp:51, 58` | 一次把手归位要算 5 次完整 `BuildRuns`，一次拖动约 12 次；露台连接每次重建算两遍 | 框架只算一次再传下去 | medium |
| G2-17 | redundant-logic | `Private/CSGroundActor.cpp:2057-2060` | `EnsureSkirtDecorComponents` 返回 true 之后，`bBuffersReady` 与容量长度相等两条恒真 | 早退只留哈希比较 | medium |
| G2-18 | redundant-logic | `Private/CSGroundActor.cpp:1984, 2633, 2940` | 三处 `IsValidIndex` 三元恒真：组件数组已调成与缓冲数组同长 | 直接取下标 | high |
| G2-19 | null-unnecessary | `Private/CSTinyGlade.cpp:86` | `EnsureSlotMesh` 的 `Component ? : this` 兜底从未走到，4 个调用点都传非空组件 | 改 `check(Component)` | medium |
| G2-20 | null-unnecessary | `Private/CSTinyGlade.cpp:101` | `!Snapshot.IsValid()`：6 个来源都是 `MakeShared` 或判过非空的 `TakePending`（`!Component` 那一半保留） | 去掉快照那一半 | medium |
| G2-21 | null-unnecessary | `Private/CSWallBase.cpp:301` | `!Path.IsValid()`：只有两处调用，276 传 `MakeShared`，342 传判过的值 | 去掉 Path 那一半 | medium |
| G2-22 | null-unnecessary | `Private/CSWallActor.cpp:510` | 私有 static `WorldBoundsToComponent` 的 `!Component`：两个调用点之前组件都已保证有效 | 去掉 | medium |
| G2-23 | null-unnecessary | `Private/CSGroundShaperSteps.cpp:128` | `EnsureInstancedComponent` 的 `!Owner`：9 个调用点全传 `this` | 改 `check(Owner)` | medium |
| G2-24 | null-unnecessary | `Private/CSGroundActor.cpp:913` | `RegisterShaper` 的 `!Shaper`：唯一调用点传 `this` | 删除或 `check` | medium |
| G2-25 | null-unnecessary | `Private/CSGroundActor.cpp:2660` | `SetBuildingFootprint` 的 `!Key`：调用点传 `this` 或测试里 `NewObject` 出来的键 | 删除或 `check` | medium |
| G2-26 | null-unnecessary | `Private/CSStairsActor.cpp:509` | `HandleTerraceChanged` 的 `House &&`：静态委托，两处 Broadcast 都传 `this` | 去掉 | medium |
| G2-27 | null-unnecessary | `Private/CSWallActor.cpp:254` | `HandleAnyGroundRebuilt` 的 `IsValid(RebuiltGround)`：唯一广播点传 `this` | 直接比较 world | medium |
| G2-28 | null-unnecessary | `Private/CSGroundRockShell.cpp:571` | `BuildMesh` 的 `!ShellMesh`：唯一调用点紧跟 `EnsureSlotMesh` | 去掉或 `check` | medium |
| G2-29 | null-unnecessary | `Private/CSGroundRockShell.cpp:672` | `Displace` 的两个检查：唯一调用点之前都已保证 | 去掉或 `check` | medium |
| G2-30 | null-unnecessary | `Private/CSGroundRoadField.cpp:213` | `AddBlurPassesToTexture` 的 `!Target`：唯一调用传 `RegisterExternalTexture` 的结果（不返回空） | 去掉 | medium |
| G2-31 | null-unnecessary | `Private/CSGroundRoadField.cpp:234` | `UpdateMaskTexture` 的两个检查：唯一调用点 `CSGroundActor.cpp:494` 之前已保证 | 去掉或 `check` | medium |
| G2-32 | redundant-logic | `Public/CSGroundShaperField.h:159, 198, 204, 257, 265` | CPU 侧 `RadiusBonus` 参数从未被传值，只有 GPU 侧用 | 删 CPU 侧参数或注明原因 | medium |
| G2-33 | redundant-logic | `Private/CSGroundShaperSteps.cpp:14-79` | `GrowTo` 恒返回 true，`ReserveCapacity` 的返回值 7 个调用点全丢 | 改为 void | medium |
| G2-34 | redundant-logic | `Public/CSTinyGlade.h:227`；`Private/CSGroundActor.cpp:581`；`Private/CSStairsResize.cpp:80` | `MoveTemp` 之后紧跟的 `Reset()` 无效 | 删掉 | medium |
| G2-35 | duplicate | `Private/CSGroundShaperActor.cpp:94, 108, 166` | 同一个 MaskSdf 判定写 3 遍 | 抽 `HasMaskSdf()` | medium |
| G2-36 | duplicate | `CSGroundShaperSteps.cpp:106-122`、`CSGroundCover.cpp:428-442`、`CSGroundStairs.cpp:261-276` | `ReleaseOnRenderThread` 三份同构 | 模板化 | medium |
| G2-37 | duplicate | `Private/CSGroundActor.cpp:1261-1299` | 石阶 / 石子两对诊断函数只差 `bPebbles` | 抽私有共享实现（价值低） | medium |
| G2-38 | duplicate（保留） | `Private/CSGroundRoadField.cpp:61-72` ↔ `94-105` | 一个写 RWBuffer、一个写 RWTexture2D，RDG 参数结构必须分开声明 | 保留 | high |

其它观察：`CSGroundShaperActor.cpp:61/65/88/205` 判断 Ground 用裸 `!Ground`，其余地方用 `IsValid`——地面被删、GC 之前塑形物仍会调用这个已成垃圾的地面，建议统一成 `IsValid`；`CSGroundActor.h:1444-1446` 说"重复登记会重算"，实现（`.cpp:915`）是直接返回，注释与实现不符。

### 4.3 GPU 网格

范围：`CSMesh*`、`CSGpuMesh*`、`CSGpuInstanced*`、`CSGpuTriangle*`、`CSStaticMesh*`、`StaticMeshRenderDataPointSampler`、`CSPointArrow*`，37 个文件、约 1.7 万行。路径相对 `Source/ComputeShaderGenerator/`。43 条：null-unnecessary 14、dead-code 5（9 个符号）、duplicate 8、redundant-logic 13、alias 3；没有发现真实的空指针风险。

| ID | 类别 | 位置 | 问题与证据 | 建议 | 置信度 |
| --- | --- | --- | --- | --- | --- |
| G3-01 | redundant-logic | `Private/CSGpuMeshSceneProxy.cpp:341-343, 362-377, 512-520`；`Public/CSGpuMeshSceneProxy.h:212, 217` | "代理自持 buffer"模式已无使用者：子类只有 `FCSMeshRenderSceneProxy` 与 `FCSGpuInstancedMeshSceneProxy`，都是 final，都在构造时以非空 resident 调 `SetExternalStreams`，`RegisterStreams` / `BuildGeometry` 都是空实现。owned 分支、`bAllocateBuffers` 分配块、`GatherDrawArgs` owned 尾段都到不了；`FDrawDesc::NumPrimitives` 无写入恒 0 | 收敛成"只借用常驻集"：删两个纯虚 hook、分配块、owned 尾段与恒零字段，改写类注释 | high（子类已复核） · ✅ 2026-11-21 已删（CityEditGpu M6）：两个纯虚 hook、分配块、owned 尾段、恒零字段（`NumPrimitives` / `FirstIndex` / `MinVertexIndex` / `IndirectArgsOffset`）与随之零调用的 `SetExternalStreams` / `AddStream`；常驻集改由基类构造函数接收，实例叶子那份重复的 `Resident` 一并删去；三处类注释已改 |
| G3-02 | dead-code | `Public/CSGpuMeshSceneProxy.h:130-131, 241, 244`；`.cpp:264-274, 283-287` | 代理版 `AddStandardTriangleStreams` / `GetStreamBuffer` / `GetVertexCapacity` / `GetIndexCapacity` 零调用（同名调用都在 `FCSMeshResident` / `UCSMesh` 上） | 删除（owned 模式残留） | high · ✅ 2026-11-05 已删 |
| G3-03 | dead-code | `Public/CSGpuMeshTypes.h:294-304`；`.cpp:165-182` | 导出函数 `SetStandardStreamAccessFinal` 只有声明和定义，其余提及都是"这里不调它"的注释 | 删除，注释改指 `RestoreStreamAccess` | high（已复核） · ✅ 2026-11-05 已删 |
| G3-04 | dead-code | `Public/CSMesh.h:188-196`；`Private/CSMesh.cpp:378-389` | `FCSMeshResident::AddStream` 零调用，函数体与 `CSMesh_AppendUniqueStreamDesc`（:143-155）逐字重复 | 删除并更新引用它的注释 | high（已复核） · ✅ 2026-11-05 已删 |
| G3-05 | duplicate | `Private/CSMesh.cpp:869-924` | `ReadCountersSync` 就是 `ReadUintBufferSync(…, 2, MeshCounters, …)` 的展开（约 45 行）；"消费回读"在 `CSMeshOps.cpp:1777-1796`、`StaticMeshRenderDataPointSampler.cpp:354-422` 还各有一份 | 改为转调；再抽 `ConsumeReadbackSync` | high · 🟡 2026-11-18 部分处理（CityEditGpu M3）：`ReadCountersSync` 改为转调 `ReadUintBufferSync`；`CSMesh.cpp` 里三条回读共用拷贝与等待 GPU 的两个 helper，各一条渲染命令、一次 flush；`CSMeshOps.cpp`、`StaticMeshRenderDataPointSampler.cpp` 那两份"消费回读"当时未动 · ✅ 2026-11-21（CityEditGpu M3 余下部分）：两份"消费回读"改走 `CSMeshReadback::ReadGraphSync`（调用方录图、一条渲染命令、一次计数 flush），`ReadUintBufferSync` 也改为转调它；`ComputeWorldBoundsSync` 3 → 2 次 flush（归约不再是一次编辑），`SamplePointsSync` 2 → 1 次 |
| G3-06 | duplicate | `Private/StaticMeshRenderDataPointSampler.cpp:93-159` | `ResolveRequest` / `CreateIndexBufferSRV` ≈ `ComputeShaderMeshGenerator.cpp:779-845`；建索引 SRV 在 `CSMeshOps.cpp:662-671` 是第三份 | ✅ 已修（12-15）：`MeshGeneratorInternal.h` 加 `ResolveResidentRenderLOD`、`CreateIndexBufferSRV`、`GetPositionStrideFloats`，生成器与采样器共用（同 U05）。`CSMeshOps.cpp` 那第三份在别的会话的文件里，没动，见[落点方案](Plan_StructuralDedup.md) | high |
| G3-07 | duplicate | `Private/CSGpuInstancedMeshComponent.cpp:52-59, 1142-1147` | `PackSnorm8888` ≡ `CSMeshOps.cpp:472` 的版本；解包在 `CSMesh.cpp:46` 与本文件各一份（后者不钳 -128） | ✅ 已修（12-15）：新私有头 `Private/CSPackedVertex.h` 放 `CSPackSnorm8888` / `CSUnpackSnorm8888`，本文件与 `CSMesh.cpp` 共用；解包按 shader 的写法不钳位（打包先钳到 [−1, 1]，写不出 `0x80`）。`CSMeshOps.cpp` 的打包和 `CSRoadNet` 的两份解包没动，见[落点方案](Plan_StructuralDedup.md) | high |
| G3-08 | redundant-logic | `Private/CSGpuMeshSceneProxy.cpp:109`（另有 608、798、865，`CSGpuInstancedMeshSceneProxy.cpp:907`，`CSMeshRenderComponent.cpp:49`） | `bValid := (IndexBuffer != nullptr)`（:467），叶子不写 DrawDesc，`IndexBuffer == nullptr` 多余 | 删 6 处 IndexBuffer 判断 | high · ✅ 2026-11-21 已删（6 处，随 G3-01） |
| G3-09 | null-unnecessary | `Private/CSMesh.cpp:1170, 1230` | `Doomed` 是刚判过有效的 Resident `MoveTemp` 来、按值捕获的，lambda 里 `IsValid()` 恒真 | ✅ 已修（12-15）：两处都删了。顺带修了 `BeginDestroy`：lambda 原来按值拷贝 `Doomed`，局部那份活到 `if` 结束，渲染线程先跑完时 `~FCSMeshResident` 会落在游戏线程上（注释要避免的正是这个），改成和 `ReleaseDeferred` 一样 `MoveTemp` 捕获 | high |
| G3-10 | null-unnecessary | `Private/CSGpuMeshComponent.cpp:339` | 对 `NewObject` 结果判空（`UObjectGlobals.cpp:4964` 先 `check` 再构造，不返回空） | ✅ 已修（12-15） | high |
| G3-11 | null-unnecessary | `Private/CSMeshBuild.cpp:194` | `AllocateGpuMesh` 无条件返回 `NewObject` 结果（`CSMeshOps.cpp:557`），头文件"分配失败返回 null"的说法不对 | ✅ 已修（12-15）：判空删了，`CSMeshBuild.h` 的注释改成「不返回 null」 | high |
| G3-12 | null-unnecessary | `Private/CSGpuInstancedMeshSceneProxy.cpp:540` | `InstancedVF` 刚 `MakeUnique`，基类在 :461 紧接着无保护解引用 | ✅ 已修（12-15）：改 `check`（唯一调用方 `BindStreams` 刚建出顶点工厂，下一行无保护解引用） | high |
| G3-13 | null-unnecessary | `Private/CSGpuInstancedMeshSceneProxy.cpp:521, 526, 621` | 成员 `Resident` 只在构造时赋值，唯一构造点前已判有效 | ✅ 已修（12-15）：叶子构造函数里 `check(Resident.IsValid())` 一次，三处只删 `IsValid()` 一项，`IsAllocated()` 留着 | high |
| G3-14 | redundant-logic | `Private/CSGpuInstancedMeshSceneProxy.cpp:909` | `DrawMaterials.Num() != Sections.Num()` 恒假：构造时一一对应，之后不改 | ✅ 已修（12-15） | high |
| G3-15 | null-unnecessary | `Private/CSGpuInstancedNaniteComponent.cpp:219`（`.h:105`） | `Stats` 只在构造时 `MakeShared`，从不重新赋值 | ✅ 已修（12-15）：成员改 `TSharedRef`，用默认成员初始化（UHT 生成的 VTableHelper 构造也要能编过），`DebugGetDispatchedWriteCount` 不再判；写入 pass 里那份 `TSharedPtr` 副本改 `check` | high |
| G3-16 | redundant-logic | `Private/CSGpuMeshComponent.cpp:100`；`CSMeshBuild.cpp:20-23` | `ContainsNaN()` 已覆盖三个分量的 `IsFinite`（`Vector.h:2296`）；两个 helper 互为重复 | ✅ 已修（12-15）：两个 helper 都删了，直接用 `ContainsNaN()` | high |
| G3-17 | redundant-logic | `Private/CSMeshRenderComponent.cpp:30, 54, 79` | `ResolveBatchMaterials` 不会返回空表或空项，空表回退与默认材质兜底到不了 | ✅ 已修（12-15）：构造函数改 `check`（表非空、每项非空），默认材质兜底和两处空表回退删了；基类 `FCSGpuMeshSceneProxy` 那份 `GetDynamicMeshElements` / `GetBatchMaterials` 随之没人走到，也删了，`GetBatchMaterials` 改纯虚 | medium |
| G3-18 | null-unnecessary | `Private/StaticMeshRenderDataPointSampler.cpp:114` | `!LODResource` 判的是数组元素地址，不可能为空（`ComputeShaderMeshGenerator.cpp:811` 同款） | ✅ 已修（12-15）：只删 `!LODResource` 一项 | high |
| G3-19 | redundant-logic | `Private/StaticMeshRenderDataPointSampler.cpp:108` | 下标刚钳到 `[0, Num-1]` 且 Num>0，`IsValidIndex` 恒真（:805 同款） | ✅ 已修（12-15） | high |
| G3-20 | null-unnecessary | `Private/StaticMeshRenderDataPointSampler.cpp:143` | 局部函数唯一调用点传非空 `&elem`，下一行就解引用 | ✅ 已修（12-15）：参数改引用 | high |
| G3-21 | null-unnecessary | `Private/StaticMeshRenderDataPointSampler.cpp:358` | 两个 readback 都来自 236-237 的 `new`、按值捕获；这个分支万一走到还会泄漏两个对象 | 已不存在（12-15 核过）：11-21 做 G3-05 时这个文件的回读改走 `CSMeshReadback::ReadGraphSync`，readback 指针和这处判断都没了 | high（已复核） |
| G3-22 | redundant-logic | `Private/StaticMeshRenderDataPointSampler.cpp:341-346` | lambda 无提前 return，:336 必置真且 :339 flush 已等它跑完，`!bRenderWorkQueued` 分支到不了 | 已不存在（12-15 核过）：采样器的回读已改走 `CSMeshReadback::ReadGraphSync`，标志和这个分支都没了 | high（已复核） |
| G3-23 | null-unnecessary | `Private/StaticMeshRenderDataPointSampler.cpp:163` | 唯一调用点传 `SetNumZeroed(>0)` 后的 `GetData()`；`Count <= 0` 时循环本来也返回 0 | ✅ 已修（12-15）：改 `check(Data)`，`Count <= 0` 留着 | high |
| G3-24 | duplicate | `Private/StaticMeshRenderDataPointSampler.cpp:371-421` | `delete PointReadback; delete CountReadback;` 在 5 条退出路径各写一遍 | 已不存在（12-15 核过）：11-21 采样器的回读改走 `CSMeshReadback::ReadGraphSync`，两个 readback 对象和 5 处 `delete` 都没了 | medium |
| G3-25 | alias | `Private/CSMeshOps.cpp:518` | `UCSMeshOps::InvalidateSections` 纯转发 `Context.InvalidateSections()`，9 个调用点 | 不动（12-15）：整条在 `CSMeshOps.cpp`，那个文件归别的会话 | medium |
| G3-26 | alias | `Private/ComputeShaderMeshGenerator.cpp:3937-3980` | 三个 `Add*ToRDG` 纯转发，各只在 `ComputeShaderMeshBoolean.cpp:721/731/809` 用一次（同 A01） | ✅ 已修（12-15）：同 A01 | medium |
| G3-27 | duplicate | `Private/CSMeshOps.cpp:1175-1181` | `EnsureTexCoordSets` 又拼了一遍 `CSMesh_BuildStandardDescs` 的强制选项，两边漂移会让 `SetStreamLayoutSync` 因重复流拒掉整套布局 | 由 CSMesh 侧导出 `BuildStandardStreamDescs` | medium · ✅ 2026-11-21：导出为 `FCSMeshResident::BuildStandardStreamDescs`，`SetStreamLayoutSync` 与 `EnsureTexCoordSets` 共用 |
| G3-28 | dead-code | `Private/CSGpuInstancedMeshVertexFactory.h:100` | `GetInstanceCustomDataSRV` 零调用 | 删掉 | high（已复核） · ✅ 2026-11-05 已删 |
| G3-29 | redundant-logic | `Private/CSMeshVisibilityCull.cpp:304-305`（另有 `CSGpuInstancedMeshComponent.cpp:889, 1194, 1231, 1256`） | `ReadUintBufferSync` 成功时恰好返回 NumUints 个值且自己拒绝无效 buffer，调用方后置检查多余 | ✅ 已修（12-15）：契约写在 `CSMesh.h` 的 `ReadUintBufferSync` 声明处（成功时恰好 NumUints 个，失败时为空，无效 buffer 直接返回 false），列出的后置检查都删了；`DebugReadVisibleCountsSync` 那处改成 `check` 布局的 LOD 数不超过槽数。同款的还有 `CSGroundActor.cpp`、`CSNaniteCut.cpp`、`CSNaniteCutBake.cpp`，以及 `CSGpuInstancedMeshComponent.cpp` 另两处前置的 `Pooled.IsValid()`，一并删了。`CSMesh.cpp` 的 `ReadCountersSync` 那处前置检查留着：它打自己的告警 | medium |
| G3-30 | redundant-logic | `Private/CSGpuInstancedNaniteComponent.cpp:126, 175` | 唯一上游 `IssueGpuSceneWrite` 已保证槽数 > 0 且 Feed 有效 | ✅ 已修（12-15）：`CSGpuInstancedNanite_AddWritePasses` 开头改 `check`（槽数 > 0、Feed 有效），两处判断删了 | medium |
| G3-31 | null-unnecessary | `Private/CSGpuInstancedMeshSceneProxy.cpp:441` | `if (P) delete P;` | ✅ 已修（12-15） | high |
| G3-32 | null-unnecessary | `Private/CSGpuInstancedMeshSceneProxy.cpp:851` | 处于 Waiting 状态时 `DiagnosticReadback` 一定非空 | ✅ 已修（12-15）：删了；`DestroyRenderThreadResources` 删掉回读后把状态置为 Done，「Waiting 时回读非空」在本文件内就成立 | medium |
| G3-33 | null-unnecessary | `Private/CSPointArrowMesh.cpp:90` | 模块内部函数，两个调用点都先用 `NewObject` 兜底 | ✅ 已修（12-15）：改 `check(Target)`，`Source.IsValid()` 留着 | medium |
| G3-34 | null-unnecessary | `Private/CSGpuMeshComponent.cpp:333` | private 函数，3 个上游调用点都传非空 Outer（但 `BuildStaticMesh` 是公开 API） | 不改（12-15 核过）：`BuildStaticMesh` 是导出的公开 API，这是瞬态路径上唯一的判空；提到入口会连编辑器存资产那条不用 Outer 的路也拦掉 | medium |
| G3-35 | duplicate | `Private/CSGpuInstancedMeshComponent.cpp:1817-1825` ↔ `CSPointArrowMesh.cpp:136-144` 等 12 处 | 私有 `EditMeshSync` lambda 里对标准流的判空恒不成立（`IsAllocated` + 全掩码登记 + 标准 8 条流必在），`CSMeshVisibilityCull.cpp:377` 那条警告打不出来 | ✅ 已修（12-15）：`FCSMeshEditContext::HasStandardStreams()` + `check`，我们的 10 处（落点方案列了 9 处，`CSMeshVisibilityCull.cpp` 第二次编辑那处是核对时补的）。随之：`CSRoadNetworkActor` 的 `RecordRoadMesh` 不再返回值；它、`RoadBuilderShaders.cpp`、`CSNaniteCut.cpp` 在编辑里置的成功标志改用 `EditMeshSync` 的返回值，道路异步写那条走不到的告警删掉；`CSRoadNetworkActor`、`CSNaniteCut.cpp`、`CSMeshVisibilityCull.cpp` 的报错原因改写成「目标拒绝了编辑」（`EditMeshSync` 拒绝时仍走得到）；多余的两处 `if (MaterialIds)` 删掉。`CSMeshOps.cpp` 的 3 处没动，见[落点方案](Plan_StructuralDedup.md) | medium |
| G3-36 | duplicate | `Private/CSMesh.cpp:702-710` | `FCSMeshEditContext::Find` 重写了 `FindStreamIndex`（:608）；第三份在 `CSGpuMeshSceneProxy.cpp:276-281` | 改为转调 | medium · ✅ 2026-11-21：`Find` 转调 `FindStreamIndex`；代理那份保留（它查的是自己接过来的流表，常驻集重分配后表可能已换，转调会拿新表的下标取旧数组） |
| G3-37 | duplicate | `Private/CSMesh.cpp:173-180` | `CSMesh_RequiredBytesForDescs` 与 `GetRequiredBytes`（:638-646）只差输入容器 | 不改（12-15 定）：只有 6 行，合并的写法都比现在复杂 | medium |
| G3-38 | redundant-logic | `Private/CSGpuInstancedMeshComponent.cpp:1045` | 与 `ResolveSlotMaterial` 第一行（:1037）是同一个 `InstanceMaterial` 判断 | ✅ 已修（12-15） | high |
| G3-39 | redundant-logic | `Public/CSGpuInstancedMeshComponent.h:872` | `RebuildInstanceData(bRebuildGpuMesh = true)` 的 8 个调用点全用默认值 | ✅ 已修（12-15） | high |
| G3-40 | redundant-logic | `Private/CSGpuMeshComponent.cpp:108` | `NameSuffix` 参数唯一调用点从未传值 | ✅ 已修（12-15） | high |
| G3-41 | redundant-logic | `Private/CSMeshPool.cpp:86` | `MoveTemp` 后的 `ActiveMeshes.Reset()` 无效 | 删掉（价值低） | high · ✅ 2026-11-18 作废：`UCSMeshPool` 已整个删除（CityEditGpu M5） |
| G3-42 | dead-code | `Public/CSMesh.h:459-460` | `FCSMeshRenderThreadEdit` 的 `Get()` / `operator*` 零调用，8 个使用点只用 `operator->` | 删掉（价值低） | high · ✅ 2026-11-21 已删 |
| G3-43 | alias | `Private/CSGpuMeshComponent.cpp:417-420` | 默认材质包装函数与直调引擎函数两种写法混用 | ✅ 已修（12-15）：包装删掉，产品代码 3 处、测试 4 处改直调 `UMaterial::GetDefaultMaterial(MD_Surface)` | medium |

### 4.4 生成器框架与核心

范围：`ComputeShaderMeshGenerator*`、`MeshGenerator*`、场景捕获、`CSBoxScene*`、显存预算、调试绘制、`ComputeShaderBasicFunction` 等，36 个文件、约 1.3 万行。路径相对 `Source/ComputeShaderGenerator/`（`Public/` 或 `Private/` 省略时见文件名）。约 80 条：真实缺陷 5、空指针风险 5、null-unnecessary 22、dead-code 16、redundant-logic 18、duplicate 11、alias 3。

**真实缺陷与空指针风险**（汇总见第二节）：

| ID | 类别 | 位置 | 问题与证据 | 建议 | 置信度 |
| --- | --- | --- | --- | --- | --- |
| X01 | 缺陷（GC） | `Public/MeshGeneratorBrushCache.h:16-20` | `AMeshGeneratorBrushCache` 的 `VoxelMetaRT` / `TriangleVertexRT` / `TriangleNormalRT` 是普通 `TObjectPtr` 成员，没有 `UPROPERTY`，模块里也没有 `AddReferencedObjects`；由 `NewObject` 创建（`.cpp:1059-1061`），Outer 不保活，下一次 GC 就会被回收，之后 `IsValidCacheRT`（136-139）读已释放对象，808-810 还把它交给渲染线程。`InstanceBrushMesh`（:28）同类、风险较低 | ✅ 已修：三张 RT 与 `InstanceBrushMesh` 加 `UPROPERTY(Transient)`，强制 GC 后 RT 仍存活。另：`InstanceBrush*` 画刷参数从未有 `UPROPERTY`，`InstanceBrushMesh` 也无处赋值，Instance Brush 目前配置不了（未改，待定是否恢复成可编辑） | high（已复核） |
| X02 | 缺陷（悬空引用） | `Private/ComputeShaderBasicFunction.cpp:354`（另有 258、293、301、310、398、462、512、573、660、786、1203） | RDG lambda 写 `[&PassParameters]`，按引用捕获局部指针变量；lambda 在 `GraphBuilder.Execute()` 时才跑，`BlurTexture_Internal` 在 375 行 Execute 之前就已返回，引用指向失效栈 | ✅ 已修：改按值捕获。同类写法在悬崖生成（9 处）、MeshFill（6 处）、`CSAssetProcess.cpp`（1 处）也一并改了，包括 `&MeshHeightTextures`、`&TAPassParameters`、`&BlurPassParameters`——这些变量都声明在内层块或循环体里 | high（已复核） |
| X03 | 缺陷（缓冲大小） | `Private/ComputeShaderBasicFunction.cpp:229, 234` | `CreateRWBuffer` 签名是 (NumElements, BytesPerElement)（`ComputeShaderGenerateHelper.h:243`），两处实参写反；`ResultBuffer` 只有 4·W·H 字节，按 float4 需要 16·W·H，3/4 的写入被丢弃；231 的 `BytesPerElementFloat4` 没用上 | ✅ 已修：改正实参顺序并用上 float4 字节数 | high（已复核） |
| X04 | 缺陷（越界写） | `Private/ComputeShaderBasicFunction.cpp:165-171` | `DrawLinearColorsToRenderTarget16`（UFUNCTION）颜色数多于像素数时写 `Colors16` 越界 | ✅ 已修（12-15）：循环上界改 `TexturePixelCount` | high |
| X05 | 缺陷（越界读） | `Private/ComputeShaderBasicFunction.cpp:702, 720` | `SampleSpline` 采样失败时 `continue` 少 Add 一项，之后按 NumSpline 取 `ResampleTransform[i]` 越界 | ✅ 已修（12-15）：每条输入样条都占一项（空的也占）；`SampleSplineToTransforms` 的返回值表示时间是否匀速、不表示成败，不再拿来跳过 | high |
| R01 | null-risk | `Private/ComputeShaderBasicFunction.cpp:478-479` | `ExtentMaskFast`（BlueprintCallable，`EUW_Tests` 在用）两个 RT 参数都没判空 | ✅ 已修（12-15）：开头补判空 | high |
| R02 | null-risk | `Private/ComputeShaderBasicFunction.cpp:596, 603` | `CalTreeWindTexture` 只在 593 查了两张 RT，`InDebugView` 直接 `ResizeTarget` | ✅ 已修（12-15）：判断加上 `InDebugView` | high |
| R03 | null-risk | `Private/ComputeShaderBasicFunction.cpp:697, 719` | `SampleSpline` 的蓝图数组元素可能是 None，未判空 | ✅ 已修（12-15）：两个循环都跳过空元素 | high |
| R04 | null-risk | `Private/ComputeShaderBasicFunction.cpp:829-846` | `GenerateMapCliff`（`UEW_CliffGenerate` 在用）：类为 None 或生成失败时 `SpawnActor` 返回 nullptr 被直接解引用；`GeneratorClass` 为空时 `Generators[0]` 越界 | ✅ 已修（12-15）：没有可用的类时在销毁旧 actor 之前就返回；每次 Spawn 后判空 | high |
| R05 | null-risk | `Private/ComputeShaderBasicFunction.cpp:1215-1247` | `Test()`（WITH_EDITOR UFUNCTION）不判 `InArray` / `InDebugView`；编辑器非 PIE 下 `GetGameViewport` / `GetFirstPlayerController` 为空必崩；函数体只有一个空 pass | ✅ 已修（12-15）：补了参数、游戏视口、玩家控制器和渲染线程上资源的判空；没删（删 UFUNCTION 要先做 Content 检索） | high |

**null-unnecessary**：

| ID | 位置 | 问题与证据 | 建议 | 置信度 |
| --- | --- | --- | --- | --- |
| N01 | `Private/ComputeShaderMeshGenerator.cpp:3289` | 3285 刚 `NewObject<UTextureRenderTarget2D>`，判空走不到 | ✅ 已修（12-15） | high |
| N02 | `Private/MeshGeneratorBrushCache.cpp:217` | 216 刚 `NewObject<UHierarchicalInstancedStaticMeshComponent>` | ✅ 已修（12-15）；`CommitPaintInstances` 对它结果的判空随之删掉（`Mesh` 已先判，`GetOrCreatePaintComponent` 只在 `!Mesh` 时返回空） | high |
| N03 | `Private/ComputeShaderMeshGenerator.cpp:3332, 3429` | `GetOrCreateGeneratedDataRenderTarget` 唯一的空出口就是 N01 那条走不到的分支，8 处调用方的判空链随之多余 | ✅ 已修（12-15）：两组 RT 的判空和 Clear 兜底一起删了 | high |
| N04 | `Private/ComputeShaderMeshGenerator.cpp:153` | 匿名命名空间函数，8 处调用传入的 RT 都已检查过、尺寸由 3297 `InitAutoFormat(≥1, ≥1)` 设定 | ✅ 已修（12-15）：改 `check`，尺寸判断留着 | high |
| N05 | `Private/ComputeShaderMeshGenerator.cpp:2958` | `OutGPUVoxels = &LastSurfaceVoxelGPUBuffers`（2703），成员地址 | ✅ 已修（12-15） | high |
| N06 | `Private/ComputeShaderMeshGenerator.cpp:811` | `&RenderData->LODResources[LODIndex]` 不可能为空（PointSampler 同款） | ✅ 已修（12-15）：改引用 | high |
| N07 | `Private/ComputeShaderMeshGenerator.cpp:3614` | 3613 为空时赋 `AllocateGpuMesh`，它总是返回 `NewObject` 结果 | ✅ 已修（12-15） | high |
| N08 | `Private/ComputeShaderMeshGenerator.cpp:3714` | 同 N07 | ✅ 已修（12-15） | high |
| N09 | `Private/ComputeShaderMeshGenerator.cpp:1035` | 唯一调用 1443，1440 已保证非空 | ✅ 已修（12-15）：改 `check` | high |
| N10 | `Private/ComputeShaderMeshGenerator.cpp:958` | 唯一调用 1474 在 Resolve 成功之后，LODResource 非空、三角数 > 0 | ✅ 已修（12-15）：`LODResource` 改 `check`，其余条件留着 | high |
| N11 | `Private/ComputeShaderMeshGenerator.cpp:833` | 两个调用点：1947 下一行无条件解引用；4300 之前 4298 已判 | ✅ 已修（12-15）：`LODResource` 改 `check`，RHI 有效性检查留着 | high |
| N12 | `Private/ComputeShaderMeshGenerator.cpp:4298` | 唯一生产者只在 Resolve 成功后才 Add | ✅ 已修（12-15）：改 `check` | medium |
| N13 | `Private/ComputeShaderMeshGenerator.cpp:96-97` | 两个调用点的 readback 都来自 `new`；这条提前返回真触发还会漏 delete | ✅ 已修（12-15）：改 `check`；各条退出路径都会 delete 回读，调用方失败时也各自 delete | high |
| N14 | `Private/ComputeShaderMeshGenerator.cpp:223` | 唯一调用 3640，LevelSet 由 `createLevelSet`（make_shared）创建且已先解引用 | ✅ 已修（12-15）：改 `check` | high |
| N15 | `Private/ComputeShaderMeshGenerator.cpp:3835` | 参数来自 `GetAttachedActors`，只回调非空 owner | ✅ 已修（12-15）：改 `check` | high |
| N16 | `Private/MeshGeneratorBrushCache.cpp:128` | `InitCacheRT` 只在 1063-1065 被调，实参都是 `NewObject` 结果 | 已不存在（12-15 核过）：`InitCacheRT` 所在的缓存子系统 11-05 已删（`862e3d8`，见第八节） | high |
| N17 | `Private/MeshGeneratorBrushCache.cpp:770` | 唯一调用 336，302 的 `HasValidCacheResources` 已要求三张 RT 非空（真实风险是 X01） | 已不存在（12-15 核过）：同 N16 | medium |
| N18 | `Private/MeshGeneratorLandscapeCapture.cpp:105` | `TActorIterator` 默认跳过 `!IsValid` 的 actor（`EngineUtils.h:443/582`） | ✅ 已修（12-15） | high |
| N19 | `Private/ComputeShaderBasicFunction.cpp:939` | 911/914 保证样本与控制点 ≥ 2，buffer 一定建出 | ✅ 已修（12-15）：改 `check` | medium |
| N20 | `Private/ComputeShaderBasicFunction.cpp:178` | 非 UFUNCTION，唯一调用 172 之前 163 已判 | 不改（12-15 核过）：导出类的公开静态函数，作为公开 API 防御保留 | medium |
| N21 | `Private/MeshGeneratorLandscapeCapture.cpp:131, 303`；`Private/ComputeShaderMeshGenerator.cpp:4253, 4291` | 所有调用点传的都是 `RegisterExternalTexture` 的结果（不返回空） | 🟡 12-15 部分：`CSMeshGenInternal::RasterizeResolvedMeshesToHeightmapRDG`（私有头，唯一调用在浅水）改 `check`；另三处是公开 API（`RasterizeIndexedMeshToHeightmapRDG` 还被 PEP 跨模块调用），保留 | medium |
| N22 | `Private/GDFSampleService.cpp:163` | `JobQueue` 私有，两个入口都拒绝了空 Build | ✅ 已修（12-15）：改 `check` | medium |

**dead-code**：

| ID | 位置 | 问题与证据 | 建议 | 置信度 |
| --- | --- | --- | --- | --- |
| D01 | `Private/ComputeShaderMeshGenerator.cpp:4088-4162`（h:602-610） | `RasterizeTriangleSoupToHeightmapRDG` 全工程 0 调用，连带 `FTriangleSoupToHeightmapCS`（465-483）；`MeshGeneratorLandscapeCapture.cpp:8-9` 说它"被复用"已过时 | 连同 shader 类与 usf 入口删除 | high · ✅ 2026-11-05 已删 |
| D02 | `Private/ComputeShaderBasicFunction.cpp:1288-1418`（h:189） | `UpdateTextureArray` 唯一引用 `ComputeShaderCliffGenerate.cpp:350` 已被注释掉（约 130 行，是引擎代码的拷贝） | 删除 | high · ✅ 2026-11-05 已删 |
| D03 | `Private/ComputeShaderBasicFunction.cpp:1172-1185, 55-112` | `DrawCopyTexture` 只在 1164 有一处注释掉的调用；`FDrawCopyTexturePS` 只有它在用 | 一并删除（含 usf 入口） | high · ✅ 2026-11-05 已删 |
| D04 | `Private/ComputeShaderBasicFunction.cpp:1187-1207` | `BuildTextureArray` 0 调用（`CliffGenerate:443`、`MeshFill:260` 各内联了一份） | 删除 | high · ✅ 2026-11-05 已删 |
| D05 | `Private/ComputeShaderBasicFunction.cpp:380-403` | `BlurTextureRDG` 0 调用，且与 `BlurTexture_Internal` 重复 | 删除 | high · ✅ 2026-11-05 已删 |
| D06 | `Public/ComputeShaderSceneCapture.h:97` | `CreateRenderTarget(float)` 无定义也无调用 | 删声明 | high · ✅ 2026-11-05 已删 |
| D07 | `Public/ComputeShaderSceneCapture.h:112-113` | `PreCenter` / `PreExtent` 非 UPROPERTY、0 引用 | 删除 | high · ✅ 2026-11-05 已删 |
| D08 | `Private/MeshGeneratorBrushCache.cpp:571-576` | 两参数重载 `BuildActiveCellsFromReferencePoints` 纯转发且 0 调用 | 删除 | high · ✅ 2026-11-05 已删 |
| D09 | `Public/ComputeShaderBasicFunction.h:21-24` | `FCSSPlinePointData` 0 引用 | 删除 | high · ✅ 2026-11-05 已删 |
| D10 | `Public/CSGpuSurfaceBudget.h:10` | `MaxBytes` 0 引用 | 删除 | high · ✅ 2026-11-05 已删 |
| D11 | `Public/ComputeShaderGenerateHelper.h:19-31, 42-43, 60-63` | `CREATE_UAVB/_16/_32`、`CREATE_TEXTURE_UAV_16`、`CREATE_TEXTURE_UAV_32_OUTP` 头文件之外 0 使用 | 删除 | high · ✅ 2026-11-05 已删 |
| D12 | `Private/PCGPluginDebug.h` | 与 `Public/` 副本逐字节相同，唯一 includer `GeometryEditorActor.cpp:11`（删后回落到 Public 副本，零行为变化）；`PCG_DEBUG_ONLY` / `PCG_DEBUG_LOG` / `PCG_DEBUG_TIME_SCOPE` 无人用，`#ifndef PCGPLUGINS_DEBUG` 兜底永远不生效 | 删 Private 副本与无用宏 | high · ✅ 2026-11-05 已删 |
| D13 | `Private/ComputeShaderMeshGenerator.cpp:3140-3142` | 参数 `DebugName` 被 `(void)` 掉，3 个调用点都不传 | 删参数 | high · ✅ 2026-11-05 已删 |
| D14 | `Private/ComputeShaderMeshGenerator.cpp:2207-2237` | `NaniteTriangles` 从未被填充，2214 恒真、2237 恒为 nullptr | 删除，2249 直接传 nullptr | high · ✅ 2026-11-05 已删 |
| D15 | `Private/ComputeShaderBasicFunction.cpp:231, 697, 726, 1220-1221, 1260` | 赋值后从不读取的变量与无副作用语句（231 应按 X03 修） | ✅ 已修（12-15）：231 那项早先已按 X03 修过；其余几处（`SampleSpline` 的 `LocationUVW`，`Test()` 里的 `ViewportClient`、`SceneViewport` 和那条无副作用语句，没用的 `TextureArray` 注册）都删了 | high |
| D16 | 反射成员（仅供复核） | C++ 与资产都无引用：`SyncRenderThread`、`CalTreeWindTexture`、`CaptureLandscapeTrianglesGPU`、USTRUCT `FCSMeshData`、`FCSDebug*VoxelDirectionOptions` 的 `Thickness` / `bDrawPoints` / `PointColor` / `PointSize`（只写不读）。必须保留：`SpawnDebugSurfaceTrianglesDynamicMeshActor`（`BP_VineSource`）、`CreateLandscapeMesh`（`EUW_Tests`）、`EVisVineGPUDebugStage` | ✅ 已修（12-15）：Content 下 164673 个文件做二进制 FName 检索，列出的名字 0 命中，阳性对照（`SpawnDebugSurfaceTrianglesDynamicMeshActor` → `BP_VineSource`、`CreateLandscapeMesh` → `EUW_Tests` 等 4 个）都命中；Python、ini、json 也没有引用。列出的都删了，连同只为它们存在的着色器类 `FTreeWindShader`、`FLandscapeHeightmapToTrianglesCS` 和两个 usf kernel，以及测试里调 `CalTreeWindTexture` 的那一项。藤蔓调试项 `FVisVineSurfaceVoxelDebugOptions` 里原来只用来填这 4 个字段的 `SurfaceVoxelArrowThickness`、`bSurfaceVoxelDrawVoxelCenters`、`SurfaceVoxelCenterColor`、`SurfaceVoxelCenterPointSize`，现在 C++ 里没人读，没删 | medium |

**redundant-logic**：

| ID | 位置 | 问题与证据 | 建议 | 置信度 |
| --- | --- | --- | --- | --- |
| L01 | `Private/ComputeShaderMeshGenerator.cpp:2982-2990` | 两个标志在 lambda 里无条件置真，之后又 flush，分支不可达 | ✅ 已修（12-15） | high |
| L02 | `Private/ComputeShaderMeshGenerator.cpp:2267`；`MeshGeneratorLandscapeCapture.cpp:562-588` | 同 L01：flush 后 `bRenderWorkQueued` 恒真，else 走不到 | ✅ 已修（12-15）：`GetBoxSceneTrianglesFromGPUFiltered` 删了 `bRenderWorkQueued`（`bHasGPUOutput` 只在有输出缓冲时置真，留着）；`MeshGeneratorLandscapeCapture.cpp` 那处随 `CaptureLandscapeTrianglesGPU` 删了（D16） | high |
| L03 | `Private/ComputeShaderMeshGenerator.cpp:2464-2466, 2814-2816`；`MeshGeneratorBrushCache.cpp:901-909` | SRV 与 buffer 同时创建，`SRV ? SRV : CreateSRV(...)` 的回退永不执行 | ✅ 已修（12-15）：两处改 `check`（三个 SRV 都和各自的 buffer 一起建）；`MeshGeneratorBrushCache.cpp` 那处随缓存子系统 11-05 删了（`862e3d8`）。`CSMeshOps.cpp:951-959` 还有一份同款回退，这轮没碰 | high |
| L04 | `Private/ComputeShaderMeshGenerator.cpp:805` | Clamp 之后再查 `IsValidIndex` | ✅ 已修（12-15） | high |
| L05 | `Private/ComputeShaderMeshGenerator.cpp:1859-1875 ↔ 1923-1940` | 分支内 `IsEmpty` 不可达，同一份参考点数据上传两次 | ✅ 已修（12-15） | high |
| L06 | `Private/ComputeShaderMeshGenerator.cpp:1822-1823` | 1820 已清 0，紧接着又清 1，多一个 pass | ✅ 已修（12-15）：lambda 加清除值参数；Colors 的「清 1」原是整数清除，第六批改成 float 清除 | high |
| L07 | `Private/ComputeShaderMeshGenerator.cpp:1966-1969` | 所有 request 都经过 Init 且三角数 > 0，else 不可达 | ✅ 已修（12-15）：改 `check` | medium |
| L08 | `Private/ComputeShaderMeshGenerator.cpp:3134-3137` | `VoxelCount` 三元与重设 Size / Origin 都是重复赋值 | 不改（12-15 核过）：不是纯重复。体素被 CPU 清洗得一个不剩时，`LastSurfaceVoxelData` 已被清成默认值，三元把 Count 从 -1 定成 0，Origin 也跟着清成 0，和渲染线程写的不同；删了会改这条路径。空结果时 VoxelSize 被别名清掉的缺陷第六批已修，Size 这一行现在与渲染线程写的相同 | high |
| L09 | `Private/MeshGeneratorInternal.h:96-102` | `!ContainsNaN() && IsFinite(X)…` 重复（`Vector.h:2296-2299`） | ✅ 已修（12-15） | high |
| L10 | `Public/ComputeShaderGeneral.h:71-75, 138-142, 513` | 无用局部变量；513 重设了 494 已设的 `THREADGROUPSIZE_X` | ✅ 已修（12-15）：两处改用 `CSGEN_SHADER_PERM_ALWAYS()`；重设 `THREADGROUPSIZE_X` 那行删了，分支里只剩 Y | high |
| L11 | `Private/ComputeShaderMeshGenerator.cpp:2149` | `HasAnyTriangles` 第一行就判了 `!Impl` | ✅ 已修（12-15） | high |
| L12 | `Private/MeshGeneratorBrushCache.cpp:840` | 770 已返回过，817 是 MoveTemp 进来的，不可能变空 | 已不存在（12-15 核过）：笔刷缓存子系统 11-05 已删（`862e3d8`） | high |
| L13 | `Private/MeshGeneratorLandscapeCapture.cpp:266`；`ComputeShaderShallowWater.cpp:1180`；`PCGEditorProcess/.../ComputeShaderLandscapeRoad.cpp:346` | 两个函数不读成员却不是 static，迫使渲染线程 lambda 捕获 actor 指针 | ✅ 已修（12-15）：两个函数改 `static`，地形捕获和 `ComputeShaderLandscapeRoad.cpp` 的 lambda 不再捕获 actor。浅水那处（`ComputeShaderShallowWater.cpp:909`）还捕获着没用的 `this`，这轮没碰 | medium |
| L14 | `Private/ComputeShaderMeshGenerator.cpp:3792-3793` | `GetName()` 永不为空 | ✅ 已修（12-15） | medium |
| L15 | `Private/ComputeShaderMeshGenerator.cpp:704-707` | 唯一调用前 1500 已提前返回 | ✅ 已修（12-15）：改 `check` | medium |
| L16 | `Private/GDFSampleService.cpp:225` | 唯一入口 80 已拒绝空请求 | ✅ 已修（12-15）：改 `check` | medium |
| L17 | `Private/MeshGeneratorBrushCache.cpp:1015-1023` | 两个分支都执行 `RequestActiveCells.Empty()` | 已不存在（12-15 核过）：同 L12 | high |
| L18 | `Private/ComputeShaderMeshGenerator.cpp:3551-3556` | 数据在 3066-3078 已清洗过 | ✅ 已修（12-15）：改 `check` | medium |

**duplicate / alias**：

| ID | 类别 | 位置 | 问题与证据 | 建议 | 置信度 |
| --- | --- | --- | --- | --- | --- |
| U01 | duplicate | `Private/ComputeShaderMeshGenerator.cpp:2378-2573 ↔ 2705-2978` | 新旧两条表面体素管线约 200 行 buffer 分配、分批、pass 参数逐字重复（2338-2341 注释自己承认） | ✅ 已修（12-15）：旧路径改走新接口。`BuildBoxSceneFilteredSurfaceVoxels` 在一张图里录 `AddCSSurfaceVoxelPasses`，结果用 `QueueBufferExtraction` 交给 `LastSurfaceVoxelGPUBuffers`，要回读时拷贝也在同一张图里（`CSMeshReadback::ReadGraphSync`）；只有地形的场景现在也出体素。实测见第七批 | medium |
| U02 | duplicate | `Private/ComputeShaderMeshGenerator.cpp:2185, 2595, 2649` | 三份游戏线程收集前置，等价于 `CollectBoxSceneTriangles` + `MakeBoxSceneCollectOptions` | ✅ 已修（12-15）：前两份改用 `MakeBoxSceneCollectOptions` + `CSBoxSceneCollection::CollectBoxSceneTriangles`；第三份随 U01 删了。`BuildBoxSceneTriangleRequests` 随之没有调用方，删掉 | medium |
| U03 | duplicate | `Private/ComputeShaderMeshGenerator.cpp:4106-4161 ↔ 4184-4280` | uint 高度图目标与转换 pass 两份 | 删 D01 即消除 | high · ✅ 2026-11-05 已删 |
| U04 | duplicate | `Private/MeshGeneratorLandscapeCapture.cpp:226-291 ↔ 340-412` | 多地形捕获循环两份 | ✅ 已修（12-15）：三个入口共用文件内的 `CSMeshGenLC_RenderLandscapeHeightmaps`，转换 pass 由回调给；新测试 `LandscapeCapture.Outputs` 改前改后三张输出的像素摘要相同 | medium |
| U05 | duplicate | `Private/ComputeShaderMeshGenerator.cpp:783-819 ↔ StaticMeshRenderDataPointSampler.cpp:95-127` | LOD 解析前置逐行重复（同 G3-06） | ✅ 已修（12-15）：同 G3-06 | medium |
| U06 | duplicate | `Private/ComputeShaderMeshGenerator.cpp:1654-1742 ↔ CSGpuMemoryBudget.cpp:240-309` | 显存预检估算与真实提取各写一份场景枚举，2136 要求两者口径一致只能靠手工同步 | ✅ 已修（12-15）：`CSMeshGenInternal::ForEachBoxSceneStaticMesh` 两边共用；估算也按 `RequiredActorTags` 筛，经 `ConfirmGpuMemoryBudgetForBoxScene` → `CheckBoxSceneTriangleBudget` → `EstimateBoxSceneTriangles` 传下去，布尔两处传各自的 tag。不传 tag 时请求与估算都不变 | medium |
| U07 | duplicate | `Public/ComputeShaderGeneral.h` 6 处 THREADGROUPSIZE、5 个 `Create*Permutation` | SetDefine 三连与排列工厂重复（参数结构体属于不同 shader，保持独立） | ✅ 已修（12-15）：THREADGROUPSIZE 三连 8 处收成 inline 的 `SetThreadGroupSizeDefines`（只设 X、Y 的 2 处不动，补 Z 会触发重编），4 个单维排列工厂的函数体收成 `CreateSingleDimensionPermutation` 模板，各类保留原名 | medium |
| U08 | duplicate | `Private/ComputeShaderBasicFunction.cpp:334-359 ↔ 380-403` | Blur 的 pass 设置两份 | 删 D05 即消除 | high · ✅ 2026-11-05 已删 |
| U09 | duplicate | `Public/ComputeShaderGenerateHelper.h:213-241, 150-172` | `CreateClearedTypedBuffer` 4 个重载、`ConvertToUVATexture*` 3 个版本函数体两两相同 | ✅ 已修（12-15）：带 SRV 的两个 `CreateClearedTypedBuffer` 转调同类型不带 SRV 的那个再建 SRV；`ConvertToUVATexture*` 其余 3 个转调按 `FIntPoint` 的那个，签名和默认参数不动 | medium |
| U10 | duplicate | `Private/ComputeShaderMeshGenerator.cpp:3294-3298, 147-150 ↔ MeshGeneratorBrushCache.cpp:129-133, 121-124` | RT 初始化 / 释放两个 TU 各一份 | 已不存在（12-15 核过）：`MeshGeneratorBrushCache.cpp` 那份已删，只剩 `ComputeShaderMeshGenerator.cpp` 一份；那边留下的一行 `#include "Engine/TextureRenderTarget2D.h"` 第七批删了 | medium |
| U11 | duplicate | `Private/GDFSampleService.cpp:250-253 ↔ 374-377` | GDF 参数与采样器设置逐字相同 | ✅ 已修（12-15）：收成文件内的 `SetupGDFParametersWithSamplers`；没有测试走到 | medium |
| A01 | alias | `Private/ComputeShaderMeshGenerator.cpp:3937-3980` | 三个 static 纯转发到 `CSGpuTriangleUtilities`，各一处调用（同 G3-26；头注释 928-934 说是刻意设计） | ✅ 已修（12-15）：三个转发删掉，布尔改直调 `CSGpuTriangleUtilities` 的 `AddTriangleLBVHBuildPasses` / `AddFastWindingMultipolePasses` / `AddVertexWeldPasses`；include 挪到布尔的 cpp，两个头的相关注释改写 | medium |
| A02 | alias | `Private/ComputeShaderMeshGenerator.cpp:3693-3696` | 已废弃的 UFUNCTION，`BP_VineSource` 仍在引用 | ✅ 已修（12-15）：`Config/DefaultPCGPlugins.ini` 加一条 `+FunctionRedirects` 指到 `DrawDebugBoxSceneSurfaceTrianglesGPU`，删掉旧 UFUNCTION，`BP_VineSource` 不重存；新测试 `Redirects.VineSourceDebugCall` 核对它的调用节点都解析到现有函数 | high |
| A03 | alias | `Private/CSFixedScreenBillboardComponent.cpp:65` | `GetAllocatedSize` 遮蔽基类且行为相同 | 删除（收益小） | medium · ✅ 2026-11-05 已删 |

### 4.5 功能模块

范围：藤蔓 / 空间殖民、Nanite 截面 HLOD、点笔刷、MeshFill / 悬崖 / 范围生成、Mesh Boolean、浅水，36 个文件、约 1.9 万行。路径相对 `Source/ComputeShaderGenerator/`。45 条：null-unnecessary 11、null-risk 2、dead-code 8、duplicate 6、redundant-logic 17、alias 1。

| ID | 类别 | 位置 | 问题与证据 | 建议 | 置信度 |
| --- | --- | --- | --- | --- | --- |
| R1 | redundant-logic（疑似缺陷） | `Private/ComputeShaderCliffGenerate.cpp:254-276` | `GenerateTargetHeightCal` 每次跑 2×GroupCount.X 趟 `GenerateTargetHeight`：每趟读不变的 `RDG_TargetHeight`、写 `TmpRDG_TargetHeight`，lambda 只交换 shader 里只有声明的 `RW_TempA/B`；:276 把初值拷回；随后 :284-299 的 Blur 以 `RDG_TargetHeight` 为输入整幅覆盖输出——循环结果从未被读 | 二选一：删掉循环与乒乓（输出不变）；或按原意做真正的乒乓。先在编辑器比对两种输出 | high |
| D1 | dead-code | `Private/GeometryEditorActor.cpp:2739-2852`，另有 1581-1766 的 5 个 helper | `VineLeaf_BuildVineBuildInput` 两个调用点传的 `VoxelData` 都是空对象（:3848、:5008），CPU 体素重打包段、`BuildVineVoxelHashSlots`、`BuildVineTargetBucketBuffers`、`GetVineTargetBucketCell`、`Hash/SameVineVoxelCell` 都不可达；3 个计时出参恒为 nullptr | 删掉 `VoxelData` 参数、CPU 段、5 个 helper 与计时出参（约 250 行），`EnsureVineTargetBucketDummyBuffers` 保留 | high · 🟡 2026-11-05 部分处理（CPU 体素重打包、5 个 helper、`VoxelData` 与 3 个计时出参已删；`FVineBuildInput` 的 CPU 体素数组字段仍供吸附关闭时的哑缓冲用，未动） |
| D2 | dead-code | `Private/GeometryEditorActor.cpp:2363-2374、1959-1968、1859-1866` | `FVineMeshPassOutputs` 只在 :3051、:3157 构造，都设 `bBaseStreams = true` 并给了 IndirectArgs / MeshCounters：legacy 输出分支、scratch 兜底、3 个 `Out*UAV` 字段都不可达，`FVVVoxelCS` 的 `FBaseStreams=false` 排列白编译；:1863 的注释与事实相反 | 删开关与 legacy 路径（或在 `ShouldCompilePermutation` 排除 false 排列），修正注释 | high |
| R3 | redundant-logic | `Private/ComputeShaderMeshFill.cpp:269-281`；`ComputeShaderCliffGenerate.cpp:452-464` | 3 个 FindPixel buffer 和 `RW_Deduplication`、`RW_FilterResulteMult` 在 usf 里只有声明；3 个 UAV 都建在同一个 `Tmp_CountBuffer` 上，清零互相覆盖 | 删掉这些 buffer、纹理、清零、绑定与 usf 声明 | high |
| R2 | redundant-logic | `Private/ComputeShaderMeshFill.cpp:464-469`；`ComputeShaderCliffGenerate.cpp:85-90` | `ReadLinearColorPixels` 读出的 `LinearSamples` 没人用，紧接着又 `ReadRenderTargetRaw` 读同一张 RT——每次生成多一次阻塞 GPU 回读 | ✅ 已修（12-15）：两处的 `ReadLinearColorPixels` 都删了 | high |
| U1 | duplicate（含缺陷） | `Private/ComputeShaderCliffGenerate.cpp:35-161、321-607` ↔ `ComputeShaderMeshFill.cpp:143-416、423-543` | 约 200 行几乎逐行相同。两份共有同一个越界：循环到 `MeshDataAssets.Num()`，每轮却读 `GenerateDatas[i]`（只有 NumIteration 个元素，MeshFill :243-257、Cliff :426-440）；而且这里该用的切片号是 `i`，不是 `GenerateDatas[i].SelectIndex` | 越界 ✅ 已修：切片号改为资产号 `i`，3 资产 × 1 次迭代实测正常。去重还没做：抽自由函数到 `Private/CSMeshFillShared.h`（不要插中间 UCLASS，蓝图资产依赖现有层级） | high（越界已复核） |
| D3 | dead-code | `Private/GeometryAsync.h` | CSG 里没人包含它，唯一包含点解析到 GSEE 那份（同 g6 的 D1） | 删掉 CSG 这份 | high · ✅ 2026-11-05 已删 |
| R4 | redundant-logic | `Private/ComputeShaderMeshFill.cpp:103-126` | 重叠查询只贡献"带 Tag 的"子集，紧接着遍历全世界的 Tag 又全加一遍（还有重复）；`OverlapOutActorsWithoutTag` 没人用 | 删掉重叠查询；若本意是"盒内且带 Tag"则删第二段，需作者确认 | high |
| U3 | duplicate | `Private/GeometryEditorActor.cpp:114-150、443-465、591-610、674-693`，绑定 2097-2392 | 4 个 VVVoxel shader 声明并逐行绑定同一组 19 个参数；本文件已对 TriangleSurface / GDF 用 `SHADER_PARAMETER_STRUCT_INCLUDE` | 新建 `FVineVoxelLookupParameters` 并 STRUCT_INCLUDE，约省 140 行 | medium |
| U2 | duplicate | `Private/GeometryEditorActor.cpp:1445-1472 ↔ 1826-1852` 等 5 处 | 约 30 个标量在两个 bundle 声明、58 行逐字段拷贝、45 行局部别名、20 多个位置参数里重复 | 抽 POD `FVineMeshScalars`，约省 120 行 | medium |
| K2 | null-risk | `Private/ComputeShaderMeshFill.cpp:245-246、480`；`ComputeShaderCliffGenerate.cpp:109、428-429` | `MeshDataAssets` 是 EditAnywhere 数组，资产字段默认 nullptr，`IsParameterValidMult` 只查长度——空元素或没填高度图就在渲染线程崩 | ✅ 已修（12-15）：`IsParameterValidMult` 逐个查资产及其高度图、网格 | medium |
| K1 | null-risk | `Private/ComputeShaderCliffGenerate.cpp:178-185` | `GenerateTargetHeightCal` 是 BlueprintCallable，不调 `CheckTexture`，三张 RT 只在那里懒创建也不在校验里 | ✅ 已修（12-15）：开头先调 `CheckTexture()`，再查那三张 RT | medium |
| R6 | redundant-logic（疑似缺陷） | `Private/GeometryEditorActor.cpp:4100` | `TubeVineSource->SetHiddenInGame(false)` 下一行经 :3541 → :3267 被改回 true | 本意隐藏就删这行；本意显示就是 bug，需调换顺序 | high |
| U4 | duplicate | `Private/ComputeShaderMeshBoolean.cpp:1124-1192 ↔ 2095-2144` 等 | Snapshot 与 GpuMesh 两个入口的校验、成本模型、收集选项、溢出判断、capture 填充约 70 行相同 | 抽 3 个 helper | medium |
| D8 | dead-code | `Private/GeometryEditorActor.cpp:2716-2722、2045、2060-2062` | 用 pooled GPUVoxels 构建这条路总被哑缓冲分支或 FusedVoxels 抢先，走不到 | 不打算恢复就删参数、成员与分支 | medium |
| U5 | duplicate | `Private/GeometryEditorActor.cpp:3220-3240 ↔ PCGEditorProcess/Private/ComputeShaderLandscapeRoad.cpp:22-41` | 两个"能否生成"判断逐行相同（同 g6 的 P7） | CSG Public 提供共享函数 | high |
| D6 | dead-code | `Private/ComputeShaderShallowWaterVoxel.cpp:20-23` 及整个类 | `ACSShallowWaterVoxelCapture` 是空壳：`BuildTerrainVoxelGrid` 没人调，buffer 从未分配，类在代码与资产里都没被引用 | 删函数与字段；无计划可删整个类（先确认外部关卡没放置） | high |
| D5 | dead-code | `Public/ComputeShaderMeshFill.h:232-241` | `FCSGenerateParameter::IsValid` / `IsValidMult` 没人调且函数体一字不差，USTRUCT 在代码和资产里零引用 | 至少删两个函数 | high · ✅ 2026-11-05 已删 |
| D4 | dead-code | `Private/GeometryEditorActor.cpp:1493、3272` | `NormalizeVineAxisOrFallback`、`RebuildVineDisplayInstances` 只有定义处 | 删除连同悬空注释 | high · ✅ 2026-11-05 已删 |
| R5 | redundant-logic | `Private/GeometryEditorActor.cpp:3242-3257、3343-3344` | `ApplyVineReferenceComponentsHiddenInGame` 唯一调用在构造函数，而构造函数 :3322、:3330 已设过；里面的判空不可能成立 | 删函数与两行调用 | high |
| R13 | redundant-logic（性能） | `Private/GPUSkeletalTreeComponent.cpp:158` | 每帧对每根骨骼做一次 `Name.ToString().StartsWith`，结果只取决于骨骼名 | ✅ 已修（12-15）：`FBoneData` 加了 `bBranch`，重建骨骼表时按名字算一次 | high |
| N2 | null-unnecessary | `Private/ComputeShaderMeshBoolean.cpp:2413-2415` | :2375 的 `Capture.IsValid()` 已查过同样 9 个 buffer | ✅ 已修（12-15）：删掉。同一个 lambda 里对 Context 各条流的判空归 4.3 G3-35，没动 | high |
| N4 | null-unnecessary | `Private/MeshBooleanRepair.cpp:383` | 输入都来自 `RegisterExternalBuffer`，不返回 null | ✅ 已修（12-15）：三个 buffer 的判空改成 `check`，只留计数判断（唯一调用点是 `RepairCapture`） | high |
| N1 | null-unnecessary | `Private/ComputeShaderMeshBoolean.cpp:903` | 构造函数里 `CreateDefaultSubobject` 后马上 `if (BoundsCube)`；类无 FObjectInitializer 构造、无 C++ 子类 | ✅ 已修（12-15）：平铺展开。`CreateDefaultSubobject<T>` 按必需子对象创建，不接受 `DoNotCreate` 覆盖 | high（已复核） |
| N3 | null-unnecessary | `Private/ComputeShaderMeshBoolean.cpp:1324、1410` | 回读对象的分配与字节数 > 0 取决于同一个 WeldDistance 条件 | ✅ 已修（12-15）：两处都删了；`PipelineConfig` 按值捕获、中间没改过焊接距离，算字节数的地方注明了这个前提 | high |
| N5 | null-unnecessary | `Private/CSVineScatter.cpp:42、52、214、304、382` | `SurfaceActor` 恒为 `X ? X : this`；helper 调用点都已判空或已解引用；`GetComponents` 跳过空组件 | 删掉，:382 只留 `!World` | high |
| N6 | null-unnecessary | `Private/GeometryEditorActor.cpp:2958、3128` | `!Target`、`!bValid`、`!bUseGPULines` 在每个调用点之前都已保证 | 删掉；保留 World、IsEditInFlight 与 ensure | high |
| R7 | redundant-logic | `Private/GeometryEditorActor.cpp:3827-3830` | `CurveControl` 懒创建与 :4913 重复，同一条调用链 | 删 3827-3830 | high |
| N10 | null-unnecessary | `Private/GeometryEditorActor.cpp:1502` | 唯一调用点前一行已 `NewObject` | 去掉 `!CurveControl` | high |
| N7 | null-unnecessary | `Private/GeometryEditorActor.cpp:3293、1519、1566` | 调用点传 `this`，`InFoliageType` 已判空 | 只留 `!World` | high |
| N8 | null-unnecessary | `Private/ComputeShaderShallowWater.cpp:357、576、1069` | lambda 实参已判非空；`!World` 之前 `CheckAndCreateTexture` 已检查 `GetWorld()` | 删掉 | high |
| R11 | redundant-logic | `Private/ComputeShaderMeshFill.cpp:145-146`；`ComputeShaderCliffGenerate.cpp:323` | 唯一调用者 `Generate` 已做过同样校验 | ✅ 已修（12-15）：删掉，保留 `GenerateDatas.Num()==0` | high |
| R10 | redundant-logic | `Private/CSRangeGeneratorActor.cpp:114-119` 等 | `Empty()` 之后的分支不可达；死局部变量、重复 `SetupAttachment`、只转发 Super 的 Tick | ✅ 已修（12-15）：不可达分支、死局部变量、重复的 `SetupAttachment` 和两个只转发的 Tick 都删了，tick 开关保留。拍摄循环里没人读的 `RandomVector` 留着：它从全局随机数取两次，删了同一种子下的拍摄朝向会变 | high |
| U6 | duplicate | `Private/ComputeShaderShallowWater.cpp:335-353 ↔ 1050-1062` 等 | 浅水初始化里 4 段小代码各重复 2 到 4 份 | 抽 `EnsureSceneDepthRT` 等 helper | medium |
| R9 | redundant-logic | `Private/CSNaniteCutHLODActor.cpp:94-98、112` | 已按排除标签剔除一遍，`MakeSources` 再判恒假（WP builder 需要那次判断，那里别动） | ✅ 已修（12-15）：`PrepareSources` 传 `NAME_None`；WP builder 那次没动 | high |
| R12 | redundant-logic（性能） | `Private/GeometryEditorActor.cpp:4957-4966` | 每个源都重建一遍全部 target 的查找数组再丢掉 | target 数组只算一次 | high |
| D7 | dead-code | `Public/GeometryEditorActor.h:33、39、78、82、84、86、266` | 6 个 UPROPERTY 在 C++ / shader / 脚本里零读取；`InstanceBound` 只写不读 | `InstanceBound` 直接删；其余先确认蓝图不读 | high |
| R8 | redundant-logic | `Private/ComputeShaderMeshBoolean.cpp:1195-1209` 等 | 两个 constexpr 标志恒为 true，相关分支全是常量分支 | ✅ 已修（12-15）：两个标志删了，常量分支只留恒真那一支 | high |
| N9 | null-unnecessary | `Private/CSNaniteCutHLODActor.cpp:86、90` | `TActorRange` 与 `GetComponents` 不产出 null | ✅ 已修（12-15） | high |
| N11 | null-unnecessary | `Private/CSNaniteCutHLODActor.cpp:169-170、250、252-253、289-291` | 依赖 `MakeSourcesFromComponents` 的一一对应与 Mesh 已判空 | ✅ 已修（12-15）：`PrepareSources` 里用 `check` 断言下标表与源一一对应，三处改成直接取下标；`Source.Mesh` 的判空也去掉了（`AppendNaniteCuts` 开头就把结果数组设成与源等长） | medium |
| R14 | redundant-logic | `Private/ComputeShaderMeshFill.cpp:69、75-79` | `Super::OnConstruction` 刚做过同样的事 | ✅ 已修（12-15）：删了重复的 `AttachToComponent` 和 5 个 `OrthoWidth` | high |
| R17 | redundant-logic | `Private/ComputeShaderMeshFill.cpp:149、178-179` 等 | 赋值后从未读取的变量 | ✅ 已修（12-15）：MeshFill 里的都删了，没等 U1。两个文件里的 `Tmp_FilterResult_Number*` 不算：它们的 UAV 建在 `Tmp_CountBuffer` 上、清零照常执行，归 R3 | high |
| R15 | redundant-logic | `Private/GeometryEditorActor.cpp:30-34、87` | include 与 :13-17 重复；`GV_ENABLE_PERF_LOGS` 宏没人用 | 删掉 | high |
| R16 | redundant-logic | `Private/ComputeShaderCliffGenerate.cpp:24-34` | 构造函数与 `OnConstruction` 都只转发 Super | ✅ 已修（12-15） | high |
| A1 | alias | `Private/CSNaniteCut.cpp:944-947` | `IsExcludedByTag` 只转发 `ComponentOrOwnerHasTag` | 保留（与 `IsPickedByTag` 成对，是 public API） | medium |

按口径未报：`VineGpuMesh` 判空与 `RebindVineGpuMeshIfMissing`（资产陈旧兜底）；`GeometryEditorActor.cpp:4100` 解引用 `TubeVineSource`、`CSNaniteCutHLODActor.cpp:152` 解引用 `HLODMeshComponent` 都没守卫，与同文件写法不一致，但目前没有已知资产会把它们存成 null。

### 4.6 编辑器模块

范围：`PCGEditorProcess/`、`GeometryScriptExtraEditor/`、`EditorShortcuts/`，74 个文件、约 1.5 万行。路径相对 `Source/`；`GSEE` = `GeometryScriptExtraEditor`，`PEP` = `PCGEditorProcess`，`ES` = `EditorShortcuts`。95 条：null-risk 15、null-unnecessary 24、dead-code 14、duplicate 18、redundant-logic 21、alias 3。

**空指针风险与逻辑缺陷**（汇总见第二节）：

| ID | 类别 | 位置 | 问题与证据 | 建议 | 置信度 |
| --- | --- | --- | --- | --- | --- |
| K1 | null-risk | `GSEE/Private/GeometryGeneral.cpp:1168, 1175` | `UVAttribTransf` 守卫写 `NumUVLayers() < UVNum`，差一：层数恰好等于 UVNum 时放行，`GetUVLayer(UVNum)` 返回空（`DynamicMeshAttributeSet.h:178-185`），1180 / 1191 解引用；默认 UVNum=1 + 单层 UV 网格就会崩 | ✅ 已修（12-15）：源层改 `UVNum < 0 \|\| NumUVLayers() <= UVNum`，目标层改 `<=`；原有层的分支按源元素 ID 写目标，目标没有的元素跳过并报失败。没改：目标没有这层时新建的元素没挂到三角形上，传过去的 UV 用不上 | high（已复核） |
| K2 | null-risk | `GSEE/Private/GeometryGeneral.cpp:1295, 1357` | `FillUVData` 写死 `GetUVLayer(2)`，UVLayerNum<3 时为空；没有颜色层时 `PrimaryColors()` 为空 | ✅ 已修（12-15）：缺第 2 层 UV 或颜色层时警告并跳过，负层数也先返回；层号仍写死 2、也没自动开颜色层 | high |
| K3 | null-risk | `GSEE/Private/GeometryGeneral.cpp:1134` | `ColorAttribTransf` 不判 `PrimaryColors()`，`UDynamicMesh` 默认不开颜色层，普通网格一进来就崩 | ✅ 已修（12-15）：两个 overlay 判空，缺了按失败返回 | high |
| K4 | null-risk | `GSEE/Private/GeometryMathUtils.cpp:124, 131, 168, 175, 211, 227` | `ResampleByCount` / `ByLength` / `ConvertPolyPathToTransforms` / `CurveU` 直接 `*PolyPath.Path`，默认构造的 `Path` 是空 `TSharedPtr`；同文件 `SmoothLine`（:109）判了 | ✅ 已修（12-15）：四个函数开头都判 `PolyPath.Path.IsValid()` | high |
| K5 | null-risk | `GSEE/Private/GeometryGenerate.cpp:416, 436, 467` | `VDBMeshFromActors` 遇到没设网格的 SMC / ISM 或数组里的 None actor 都会解引用空；同文件另两个函数都判了 | ✅ 已修（12-15）：空 actor、没网格的 ISM 和静态网格组件都跳过 | high |
| K6 | null-risk | `PEP/Private/CSAssetProcess.cpp:56` | `CaptureMeshHeight` 的出参 `OutRenderTarget2D` 从未赋值，蓝图拿到永远是 None，接 `CalculateMeshHeight` 会在 :107 提前返回 | ✅ 已修（12-15）：补了赋值 | high（已复核） |
| K7 | null-risk | `PEP/Private/ComputeShaderLandscape.cpp:973-977` | `SimRiver`（UFUNCTION）不判 `SpawnActor` 结果；`ActorClass` 为 None 时返回空，传非 CSSW 子类时 `CastChecked` 直接致命 | ✅ 已修（12-15）：类为空或不是 `ACSShallowWaterCapture` 的子类时警告返回；Spawn 后判空 | high |
| K8 | null-risk | `GSEE/Private/GeometryGeneral.cpp:1419` | `AddCustomAttribute` 永远 `return nullptr`，蓝图串到不判空的节点就崩；`LandscapeExtra.cpp:118`、`GeometryGeneral.cpp:194` 失败时也返回空 | 改为返回 TargetMesh（12-15：本模块的节点都判空了，串起来不再崩；`AddCustomAttribute` 本身没改，它的函数体是写入再读回的测试代码，L7 的越界写也在里面，改还是删待定） | high |
| K9 | null-risk | `GSEE/Private/GeometryGeneral.cpp:54` 等约 15 处 | 一批 BlueprintCallable 不判 `TargetMesh`（54/93/125/191/203/236/876/1129-1130/1165-1166/1283/1376，`GeometryGenerate.cpp:1201`，`LandscapeExtra.cpp:162`，`GeometryVisualization.cpp:21`）；同模块 `VDBExtra.cpp` 判了 | ✅ 已修（12-15）：所列函数都补了判空，两个属性转移函数按失败返回 | medium |
| K10 | null-risk | `PEP/Private/ComputeShaderLandscape.cpp:171, 509, 833, 873, 883, 977` | 序列化的别名 UPROPERTY `Box`（指向 `GeneratorBounds`）5 处判空、6 处不判，与 `BP_VineSource` 那次同类风险 | ✅ 已修（12-15）：`OnConstruction` 里 `Box` 为空时改指回 `GeneratorBounds`，其余各处判空 | medium |
| K11 | null-risk | `PEP/Private/CSShallowWaterProcess.cpp:574` | `ResultMeshComponent` 未判空，同文件 :75 / :508 判了 | 补判空 | medium |
| K12 | null-risk | `PEP/Private/CSShallowWaterProcess.cpp:439` | `GetMeshDescription(0)` 没有 LOD0 源模型时可能返回空（`StaticMesh.cpp:6661-6663`） | 判空并打日志 | medium |
| K13 | null-risk | `PEP/Private/CSAssetProcess.cpp:254, 265, 123` | `CreateAsset` 被拒时返回空，:254 / :265 直接解引用；:123 的 RT 资源未判空就进渲染线程 | ✅ 已修（12-15）：渲染目标资源判空；`CreateAsset` 被拒时警告返回 | medium |
| K14 | null-risk | `PEP/Private/CSLandscapeEditLayerBase.cpp:202` | 没判 `EditLayer`，同文件其它三处判了 | ✅ 已修（12-15）：统一成 `Layer && Layer->EditLayer` | medium |
| K15 | null-risk | `PEP/Private/CSAssetProcess.cpp:440, 447` | BlueprintCallable 参数没判空，`InDebugView` 为空时在 :330 崩 | ✅ 已修（12-15）：补参数判空；`ConveretAndSaveRTAsset` 在 RT 为空时不再新建资产 | medium |
| K16 | null-risk | `GSEE/Private/FoliageConverter.cpp:29-114` | （12-15 清判空时发现）5 个蓝图函数 `GetStaticMesh`、`GetFoliageType`、`GetAllInstancesTransform`、`RefreshFoliage`、`AddFoliageType` 不判 `GWorld` 就建 `TActorIterator`；没有世界时（比如在 commandlet 里跑 Python）撞上引擎的 `check(CurrentWorld)`。同文件其它函数都判了 | ✅ 已修（12-15）：开头补 `if (!GWorld)` | medium |
| K17 | null-risk | `PEP/Private/CSAssetProcess.cpp:56-101` | （12-15 清判空时发现）`CaptureMeshHeight`（蓝图可调）直接用 `GWorld` 和三次 `SpawnActor` 的结果 | ✅ 已修（12-15）：判 `GWorld`；三个 actor 都生成完再一起判空，有一个失败就把已生成的销毁后返回 | medium |
| L2 | 缺陷 | `GSEE/Private/GeometryGeneral.cpp:762, 765` | `while (complete==0 \|\| attempt<maxAttempts)` 应为 `&&`（完成后仍空转）；空网格时 :765 先执行 `% 0`，`<1` 保护来不及 | ✅ 已修（12-15）：对 0 提前返回。`\|\|` 没改：模拟 N=1..20000，`\|\|` 最多 256 趟、槽位总够；改 `&&` 后从 N=211 起有 11965 个 N 槽位不够（211 → 6×35=210） | high |
| L3 | 缺陷 | `GSEE/Public/GeometryAsync.h:19, 22` | `NumInput / NumThreads` 写在 `NumThreads==0` 守卫之前，输入少于每线程处理量时整数除零 | ✅ 已修（12-15）：守卫移到除法前；`ThreadPointNum` 为 0 也提前返回 | high（已复核） |
| P6 | 缺陷（疑似） | `GSEE/Private/GeometryMathUtils.cpp:134-206` | `ResampleByCount` 与 `ByLength` 采样循环相同；`ByLength` 用 `Interval = ArcLength / N`，疑似算错；守卫 `<1` 却读 [1]，NumIterations<2 时写 [-1] | ✅ 已修（12-15）：越界在 `ResampleByCount`（`ByLength` 早已在 `NumIterations < 2` 时返回）：补 `< 1` 返回，少于两个点的路径也返回空。没做：抽 `ResampleUniform`；`ByLength` 按 `ArcLength / N` 取间隔，最后一段是其它段的两倍 | high |

**null-unnecessary**：

| ID | 位置 | 问题与证据 | 建议 | 置信度 |
| --- | --- | --- | --- | --- |
| N1 | `ES/Private/EditorShortcutInvoke.cpp:129` | `FindCallableFunction` 的 3 个调用点（`Subsystem.cpp:126/209/257`）都已判非空 | ✅ 已修（12-15）：改 `check` | high |
| N2 | `ES/Private/EditorShortcutInvoke.cpp:102` | `IsBindable` 的调用点传的都非空 | ✅ 已修（12-15）：改 `check`（还有一个调用点在 `TFieldIterator` 循环里，也不会传空） | high |
| N3 | `ES/Private/EditorShortcutInvoke.cpp:152` | `CallFunction` 两个调用点都已判过（`GetDefaultObject` 不返回空） | ✅ 已修（12-15）：改成两个 `check` | high |
| N4 | `ES/Private/EditorShortcutSubsystem.cpp:304, 297` | 私有 `GetOrCreateInstance` 唯一调用点前已判；结果来自 `IsValid` 筛过的缓存或 `NewObject` | ✅ 已修（12-15）：`ResolveTarget` 末尾的判空和报错删了（抽象类在前面已走 CDO 分支，到不了 `NewObject`）；`GetOrCreateInstance` 开头改 `check` | high |
| N5 | `ES/Private/EditorShortcutSubsystem.cpp:207`；`Invoke.cpp:185` | 选中集来自 `USelection::GetSelectedObjects`，已滤掉空 | ✅ 已修（12-15）：照建议改，:207 现在也会跳过同一轮里被前一次调用销毁的 actor | high |
| N6 | `ES/Private/EditorShortcutInputProcessor.cpp:72` 等 8 处 | `GetDefault<>` 没有时会当场创建，不会返回空 | ✅ 已修（12-15）：8 处都删了；`TagLibrary` 里的兜底值与属性默认值相同，一并删 | medium |
| N7 | `ES/Private/EditorShortcutTagLibrary.cpp:38` | 唯一调用点 :154 之前 :141 已判 | ✅ 已修（12-15）：改 `check` | high |
| N8 | `ES/Private/EditorShortcutSetupLibrary.cpp:78` | `CreateNewGraph` 内部 `NewObject` 并已解引用 | ✅ 已修（12-15） | high |
| N9 | `GSEE/Private/FoliageConverter.cpp:132` 等 6 处 | `GetAllFoliageTypesForSource` 只收非空项 | ✅ 已修（12-15） | high |
| N10 | `GSEE/Private/GeometryGenerate.cpp:587, 1297` | `GetComponents` 只返回非空组件 | ✅ 已修（12-15） | high |
| N11 | `GSEE/Private/GeometryGenerate.cpp:595` | 与 :592 是同一个对象，:587 已判 | ✅ 已修（12-15） | high |
| N12 | `GSEE/Private/GeometryGenerate.cpp:153, 178` | 文件内整条调用链传入的都非空 | ✅ 已修（12-15）：:153 改 `check`，:178 只留 `SampleBox` 判断 | high |
| N13 | `GSEE/Private/GeometryGenerate.cpp:1007, 897` | 元素来自 lambda 里的 `NewObject`，`ProcessAsync` 原样收集 | ✅ 已修（12-15）：:1007 那处删了；:897 在 `UsePointVDB` 死分支里，已随 D10 删掉 | high |
| N14 | `PEP/Private/CSAssetProcess.cpp:79` | `check(NewRenderTarget2D)` 紧跟 `NewObject` | ✅ 已修（12-15） | high（已复核） |
| N15 | `PEP/Private/CSShallowWaterProcess.cpp:87, 452` | 两条分支都已证明非空；`RT_ResultVelHeight ?` 已由提前返回保证 | 删掉 | high |
| N16 | `PEP/Private/CSBrushEdModeBase.cpp:195, 197, 241` | :191 `CreateBrushComponent` 总会赋值；私有 `TraceBrushRay` 重复判 ViewportClient | ✅ 已修（12-15）：:195/:197 删了，`TraceBrushRay` 改 `check` | high |
| N17 | `PEP/Private/ComputeShaderLandscapeRoad.cpp:280, 147` | 私有函数，唯一调用点前已判 | ✅ 已修（12-15）：两处改 `check`。两张 RT 是 Transient 的 UPROPERTY，但调用方 `RebuildRoad` 刚判过，两个函数都是 private、不是 UFUNCTION | high |
| N18 | `PEP/Private/RoadBuilderShaders.cpp:142, 36, 347` | 调用点参数都来自 `RegisterExternalBuffer` 或已判过 | ✅ 已修（12-15）：三处都改 `check`（都在 Private 头、不导出），`Splines.Num()==0` 留着 | high |
| N19 | `PEP/Private/SelectedActorViewportOverlayBase.cpp:687, 688, 241` | 私有函数唯一调用点前已 `IsValid`；`TFieldIterator` 不产出空 | ✅ 已修（12-15）：:241 删了，:687/:688 合成一个 `check` | high |
| N20 | `PEP/Private/CSLandscapeEditLayer.cpp:26` | `TActorIterator` 默认跳过 `!IsValid` | ✅ 已修（12-15） | medium |
| N21 | `PEP/Private/CSInstanceBrushEdMode.cpp:91` | 私有函数唯一调用点 :44 前 :40 已判 | ✅ 已修（12-15）：照建议改，函数改成 static，开头 `check(Target)` | high |
| N22 | `PEP/Private/PCGEditorProcess.cpp:291, 303, 315, 327` | 广播点传的都是 `this` | ✅ 已修（12-15）：改 `check`；审查之后加的 `StartCityFieldPaint` 同样处理（唯一广播点也传 `this`）；`StartInstanceBrush` 判的是 `Cast` 结果，没动 | medium |
| N23 | `GSEE/Private/GeometryGeneral.cpp:1679`；`PEP/.../ComputeShaderLandscape.cpp:732` | 存活对象的 `GetOutermost()` 不会为空 | ✅ 已修（12-15）：两处都删了；`ComputeShaderLandscape.cpp` 那处的 `World` 来自 `GetWorld()`，留着判空 | medium |
| N24 | `PEP/Private/ComputeShaderLandscape.cpp:694` | `DebugResult` 只在 `R_Debug != nullptr` 时赋值 | ✅ 已修（12-15） | high |

**dead-code**：

| ID | 位置 | 问题与证据 | 建议 | 置信度 |
| --- | --- | --- | --- | --- |
| D1 | `ComputeShaderGenerator/Private/GeometryAsync.h` | 整份文件没有任何地方包含（唯一 include `GeometryGenerate.cpp:57` 解析到 GSEE 那份，两份只差一行注释）；`Parallel_For` 两份都 0 调用 | 删 CSG 那份与 `Parallel_For` | high · ✅ 2026-11-05 已删 |
| D2 | `GSEE/Public/GeometryGeneral.h:103` | `TreeWindMergeComponents` 空函数体、无调用 | 删除 | high · ✅ 2026-11-05 已删 |
| D3 | `GSEE/Public/GeometryGeneral.h:159` | `FindNearestComponents` 模板从未实例化；`FWindTreeReduceData` 随之没用 | 删除 | high · ✅ 2026-11-05 已删 |
| D4 | `GSEE/Public/GeometryGeneral.h:154` | `SaveDynamicMeshToStaticMesh(UDynamicMesh*, int32)` 无调用 | 删除 | high · ✅ 2026-11-05 已删 |
| D5 | `GSEE/Public/GeometryMathUtils.h:31` | `FindNearPointIteration` 两个重载无调用，删后 `UPointFunction` 成空类 | 删除 | high · ✅ 2026-11-05 已删（`UPointFunction` 删空后整个类一并删除，资产零引用） |
| D6 | `GSEE/Public/GeometryMathUtils.h:127` | `CountIf`、`Reduce_Custom` 两个重载无调用 | 删除 | high · ✅ 2026-11-05 已删 |
| D7 | `GSEE/Public/GeometryAttribute.h:64` | 非 inline 的 `GetAttrib` 写在 Public 头里（再被别的 TU 包含就 LNK2005）；`PointInt` 与 6 个属性宏无人用（VV/VP 前缀还写错）；被 `GeometryGeneral.cpp` 包含了两次 | 删除 | high · ✅ 2026-11-05 已删 |
| D8 | `PEP/Private/SelectedActorViewportOverlayBase.h:34` | `CreateDetailsCategoryOverlayWidget` 无调用，函数体与 `CreateOverlayWidget` 相同 | 删除 | high · ✅ 2026-11-05 已删 |
| D9 | `PEP/Private/RoadBuilderShaders.cpp:11` | `ROAD_SHADER` 宏从没用过 | 删除 | high · ✅ 2026-11-05 已删 |
| D10 | `GSEE/Private/GeometryGenerate.cpp:847` | `bool UsePointVDB=false; if (UsePointVDB)`，约 108 行永不执行（含候选重复块 855-890） | ✅ 已修（12-15）：死分支删了，活分支退一级缩进；`CollectMeshsMultThread` 的 `VoxelSize` 参数只有死分支用，一并删了（它不是 UFUNCTION，唯一调用点同步改了） | high |
| D11 | `GSEE/Public/VDBExtra.h:92` | `VDBParticleList::Add` 无调用 | ✅ 已修（12-15） | medium |
| D12 | `GSEE/Private/FoliageConverter.cpp:370`；`GeometryMathUtils.cpp:309-311` | `AddFoliage`、`Reduction` 是空函数体 UFUNCTION | ✅ 已修（12-15）：按 FName 检索了 16.5 万个资产，两个函数名和所在的 `UFoliageConverter`、`UGeneralMath` 两个类都是 0 处（对照：`WindDataForTree`、`WeldDynamicMesh` 在 `EUW_TreeWind` 里能查到），Python 脚本里也没有调用，删了 | medium |
| D13 | `GSEE/Private/GeometryGeneral.cpp:233` 等 | `WindDataForTree` 十几个写了不读的局部变量；出参 `OutHolePositions` 从未写入；`DiscardPoint` 分支恒假 | 🟡 12-15 删了 14 个只声明或只写不读的局部变量、本地结构体里 3 个没人用的字段，以及恒为 0 的 `DiscardPoint` 两处判断（`VI_DiscardPoint` 属性挂在输出网格上，留着）。没做：出参 `OutHolePositions` 填还是删待定（`EUW_TreeWind` 在调这个函数）；调试色里的 `MakeRandomColor` 留着（耗全局随机数） | high |
| D14 | `GSEE/Private/GeometryGeneral.cpp:1326-1345` | `FillUVData` 对每个三角形的每个顶点算一次测地路径，结果直接丢掉；外加一批死局部变量 | ✅ 已修（12-15）：测地路径和死局部变量删了，输出由新测试 `PCGPlugins.GeometryScriptExtraEditor.Outputs` 核对。`TriangleColor` 留着，它连着下面「范围外附带」里颜色层用 UV 元素号作下标的问题 | high |

**duplicate / redundant-logic / alias**：

| ID | 类别 | 位置 | 问题与证据 | 建议 | 置信度 |
| --- | --- | --- | --- | --- | --- |
| P1 | duplicate | `GSEE/Private/FoliageConverter.cpp:118, 151, 192, 224, 298, 347` | 同一段前置（GWorld → IFA(create=true) → FoliageTypes[0] → FindInfo）6 份，"取第一个 IFA" 2 份 | 提 `FindFoliageInfoForMesh`；getter 改传 `bCreateIfNone=false` | high |
| P2 | duplicate | `GSEE/Private/GeometryGenerate.cpp:958-1004 ↔ 1037-1074` | `CollectMeshsMultThread` 与 `CollectMeshs` 逐实例流程相同，LOD 拷贝（826 ↔ 1024）也重复 | 提 `CopyStaticMeshLOD` / `BuildCulledInstance` | high |
| P3 | duplicate | `GSEE/Private/GeometryGenerate.cpp:726 ↔ 1098；772 ↔ 1153` | 扫掠搭建与 Editor 选择重复 | 提 `AppendBoundarySweep` | high |
| P4 | duplicate | `GSEE/Private/GeometryGenerate.cpp:516-529 ↔ 675-689` | 地形裙边收尾相同 | 提 `FinishWithLandscapeSkirt` | high |
| P5 | duplicate | `GSEE/Private/GeometryGenerate.cpp:413-488, 576-646, 1286-1326` | 三份收集逻辑已各自走样（见 K5） | 提 `CollectStaticMeshPlacements` | medium |
| P7 | duplicate | `PEP/Private/ComputeShaderLandscapeRoad.cpp:22` | `CSRoad_CanGenerateFor` 与 `GeometryEditorActor.cpp:3220` 的 `VineLeaf_CanGenerateFor` 逐行相同 | 移到 CSG 作公共 helper | high |
| P8 | duplicate | `GSEE/Private/VDBExtra.cpp:64-107` | "粒子 → LevelSet" 与 `ComputeShaderMeshGenerator.cpp:3606` 相同，两份粒子表的非有限值过滤已不一致 | 在 CSG 统一一份 | medium |
| P9 | duplicate | `GSEE/Private/GeometryGeneral.cpp:883` | `WeldVertices` 约 230 行基本照抄引擎 `FMergeCoincidentMeshEdges::Apply`，5.7 已暴露所需选项 | 改用引擎算子并对照结果 | medium |
| P10 | duplicate | `PEP/Private/CSAssetProcess.cpp:112, 282, 440`；`CSShallowWaterProcess.cpp:585, 610` | "关卡路径 Split + Append" 5 份，且 Append 原地改写原字符串；正确实现在 `ComputeShaderMeshGenerator.cpp:3801` | 提 `GetLevelAssetFolder` | medium |
| P11 | duplicate | `GSEE/Private/LandscapeExtra.cpp:79, 172`；`PEP/.../CSLandscapeEditLayerBase.cpp:28` | 找地形 3 份，`ProjectPoint` 逐点调用每次都重新查 | 提 `FindFirstLandscape` 并缓存 | medium |
| P12 | duplicate | `GSEE/Private/LandscapeExtra.cpp:256-276 ↔ 315-339；297-308` | 法线计算与 pow2 循环重复 | 提 `ComputeHeightNormal` | medium |
| P13 | duplicate | `PEP/Private/PCGEditorProcess.cpp:228-323` | 4 份 Start、4 份 Register 与叶子模式样板 | 提 `TCSBrushEdMode<TTarget>` | medium |
| P14 | duplicate | `ES/Private/EditorShortcutsModule.cpp:16` | `AuditBindings` 与 `Subsystem.cpp:92-142` 流程与文案重复 | 提 `CollectStaticProblems` | medium |
| P15 | duplicate | `GSEE/Private/GeometryGenerate.cpp:105 ↔ 338-341` | 同一个表面点数估算公式 | 提 `EstimateSurfacePoints` | medium |
| P16 | duplicate | `PEP/Private/ComputeShaderLandscape.cpp:607-613 ↔ 654-660；867-868 ↔ 797-798` | 参数填写重复 | 提 lambda（收益小） | medium |
| P17 | duplicate | `PEP/Private/PCGEditorProcess.cpp:342-358` | 同一份骨骼列表加了两遍 | 提 `AddBones` lambda | medium |
| P18 | duplicate | `PEP/Private/CSLandscapeEditLayerBase.cpp:201-217 ↔ 251-261` | 写基础层收尾相同且已走样（见 K14） | 提 `WriteHeightToBaseLayer` | medium |
| L1 | redundant-logic | `GSEE/Private/GeometryGeneral.cpp:1098` | `WeldVertices` 的 if / else 两支完全一样；:911 三元两边相等；多个死局部变量 | ✅ 已修（12-15）：if / else 合并，三元和死局部变量删了；另补了结尾对 `EquivalenceSets` 的释放（合并会顺带删掉或封闭别的边，那些边的表原先没人释放）。P9 没做 | high |
| L4 | redundant-logic | `GSEE/Private/GeometryGenerate.cpp:326` | `ShouldSampleBounds` 循环后仍 `return true`，参数 `BBoxVectors` 不起作用 | 先定本意 | high |
| L5 | redundant-logic | `GSEE/Private/GeometryGenerate.cpp:125` | `GridSteps` 至少返回 1，三元多余 | ✅ 已修（12-15） | high |
| L6 | redundant-logic | `GSEE/Private/LandscapeExtra.cpp:374-409` | `CreateLandscapeMeshTextureData` 建好平面就丢弃，返回值恒空，`TextureSize` 没用 | 删除或补完实现 | high |
| L7 | redundant-logic | `GSEE/Private/GeometryGeneral.cpp:1394-1398` | 两个读回循环无效果；:1394 用顶点 ID 写三角形属性 | 删除并修正 | high |
| L8 | redundant-logic | `GSEE/Private/GeometryGeneral.cpp:73` | 默认构造的选择集必然为空 | ✅ 已修（12-15） | high |
| L9 | redundant-logic | `GSEE/Private/FoliageConverter.cpp:325` | `BaseComponent` 默认就是 nullptr | ✅ 已修（12-15） | high |
| L10 | redundant-logic | `GSEE/Private/GeometryVisualization.cpp:86, 123-128` | :56 已 `Max(GridSize,2)`；颜色与循环无关且与注释不符 | 去掉三元；颜色按注释实现 | high |
| L11 | redundant-logic | `PEP/Private/CSAssetProcess.cpp:161-177, 275` | 为两个从不读的数组把整个目录的资产都加载一遍；给按值参数赋 null 无意义 | ✅ 已修（12-15） | high |
| L12 | redundant-logic | `PEP/Private/CSAssetProcess.cpp:357` | 新建路径上 :344 已转过一次 | 不改（12-15 核过）：不是重复。`UpdateTexture(CTF_Default)` 会按像素格式重设压缩方式（HDR 设 `TC_HDR`，R16F / R32F 设 `TC_HalfFloat`），新建路径上第二次转换正好把前面设的 `TC_HDR_F32` / `TC_HDR` 改回引擎默认，删了新建资产的压缩方式会变。哪个是本意待定 | medium |
| L13 | redundant-logic | `PEP/Private/CSShallowWaterProcess.cpp:486-487, 505-506` | 保存之后又标脏 | 调换顺序或去掉 | medium |
| L14 | redundant-logic | `PEP/Private/ComputeShaderLandscape.cpp:965-970` | 查出来的 Actors 没用，每次覆盖只剩最后一个 | 🟡 12-15 删了没用的 `GetAllActorsOfClass`。「找到即 break」没做：现在取的是最后一个，改成第一个会换掉选中的 actor | high |
| L15 | redundant-logic | `PEP/Private/ComputeShaderLandscape.cpp:870` | :863 的 `CopyLandscapeData` 里（:284）已读过一次 | 不改（12-15 核过）：`CopyLandscapeData` 末尾调了 `RequestLandscapeUpdate(true)`，两次读之间地形可能已经变了，证明不了是重复 | medium |
| L16 | redundant-logic | `PEP/Private/PCGEditorProcess.cpp:334` | :54 必定加 Root，`IsEmpty` 恒假 | ✅ 已修（12-15） | high |
| L17 | redundant-logic | `GSEE/Private/GeometryMathUtils.cpp:53` | :52 已乘过一次 `Frequency`，又乘一次 | 先确认本意（改了输出会变） | medium |
| L18 | redundant-logic | `GSEE/Private/GeometryVisualization.cpp:21` | 只读操作用了 `EditMesh`，多广播一次修改，且忽略 ID 空洞 | ✅ 已修（12-15） | medium |
| L19 | redundant-logic | `GSEE/Private/LandscapeExtra.cpp:222-237, 104` | 死局部变量；重复取 :90 已有的值 | ✅ 已修（12-15）：另给 `ReadLandscapeHeightInBox`、`ProjectPoint` 补了 `LandscapeInfo` 判空（地形还没注册到世界时为空） | high |
| L20 | redundant-logic | `GSEE/Private/GeometryGenerate.cpp:1186` | 中断器永远返回 false | ✅ 已修（12-15）：直接用基类 `IVoxelBasedCSG::FInterrupter`，它的 `wasInterrupted` 本来就返回 false | medium |
| L21 | redundant-logic | `PEP/Private/ViewEditCategoryViewportOverlay.cpp:7` | 唯一调用点已判 `IsValid` | 不改（12-15 核过）：基类有意把 `SupportsActor` 留成纯虚（见 `ViewEditCategoryViewportOverlay.h` 头注释），子类这一行 `Actor != nullptr` 删了也省不下什么 | medium |
| A1 | alias | `PEP/Private/CSBrushEdModeBase.cpp:108` | `CapturedMouseMove` 与 `MouseMove` 逐行相同 | `return MouseMove(...)` | high · ✅ 2026-11-05 已删 |
| A2 | alias | `GSEE/Private/LandscapeExtra.cpp:79, 172` | `GetWorldFromContextObject(GWorld, …)` 等价于 GWorld | ✅ 已修（12-15） | medium |
| A3 | alias | `PEP/Private/GeometryEditorFunction.cpp:17` | 纯转发，注释说明为兼容 BP 保留 | 保留，仅登记 | high |

范围外附带（已核实，与判空 / 冗余无关）：`PEP/.../ComputeShaderLandscape.cpp:442` 在 `ENQUEUE_RENDER_COMMAND` 里调用要求游戏线程的 `GameThread_GetRenderTargetResource`（✅ 12-15 已修）；`CSLandscapeEditLayerBase.cpp:172/190` 读回结果没查大小就用（✅ 12-15 已修）；`GeometryGeneral.cpp:386/515/553` 的 `ComponentDatas[ClassNum]` 可能触发 TMap 的 check；`GeometryGeneral.cpp:1363` 颜色 overlay 用 UV 元素 ID 作下标；`GeometryGenerate.cpp:823-841/958-1004` 在 TaskGraph 工作线程上调用 `NewObject` 和 GeometryScript。

12-15 清判空时另记下、没改的三处：
- `FoliageConverter.cpp` 里按网格找植被类型的函数：`StaticMesh` 传 None 时，`GetAllFoliageTypesForSource(nullptr)` 会匹配到没有网格的植被类型，接着对它操作。不会崩，但结果不对。
- `EditorShortcutSubsystem::CallOnSelectedActors` 执行绑定的函数期间一直拿着裸 actor 指针。前一次调用销毁的 actor 现在会被 `IsValid` 跳过（N5），但如果被调的函数当场触发 GC（比如加载地图），后面的迭代会用到已释放的对象。
- `CSBrushEdModeBase.cpp:168`：每个笔刷模式的球体都建在临时包里、名字都是 `CSBrushSphere`。两个笔刷模式同时存在时，建第二个会在原地重建第一个的球体，两个模式最后共用一个组件。这是读代码推出来的，没实测。

## 五、复核记录

下列条目我亲自读过代码，部分还对照了引擎源码，结论都属实：

- **4.1 房子**：H02。`CSHouse_SolveRoadRuns` 的说明写明，闭环时可能有一条 `S0 < Lo` 的绕回段，见 `CSHouseDoorRuns.h:140`。`QueryFeatureReject` 要求开口表按 (EdgeIndex, CenterS) 升序，见 `CSHouseProfile.h:1493-1496`。
- **4.2 地面 / 楼梯 / 墙**：
  - G2-03：`EnsureInstancedComponent` 要么保留有效组件，要么 `NewObject`。
  - G2-04、G2-05：引擎 `UMaterialInstanceDynamic::Create` 末尾无条件 `NewObject` 并返回。
  - G2-07。
  - G2-09、G2-10、G2-11：全插件 grep 只出现在声明处。
- **4.3 GPU 网格**：
  - G3-01：`FCSGpuMeshSceneProxy` 只有两个子类，都是 `final`。
  - G3-03、G3-04、G3-28：grep 确认。
  - G3-21、G3-22。
- **4.4 生成器与核心**：
  - X01：成员不是 `UPROPERTY`，模块里也没有 `AddReferencedObjects`。
  - X02：`BlurTexture_Internal` 在 `Execute` 之前就返回了。
  - X03：`CreateRWBuffer` 的签名见 `ComputeShaderGenerateHelper.h:243`。
  - 脚本扫出、子代理确认的 N01、N02（`NewObject` 之后紧跟判空）。
- **4.5 功能模块**：
  - U1 的越界：`GenerateDatas` 只有 NumIteration 个元素，循环却走到 `MeshDataAssets.Num()`。
  - R6：只读了 4100-4101 两行，「被改回 true」那一处没有逐行跟。
  - N1：构造函数里 `CreateDefaultSubobject` 之后立即判空。
- **4.6 编辑器模块**：
  - K1：守卫是 `<`，`GetUVLayer(UVNum)` 越界返回空。
  - K6：出参从不赋值。
  - L3：先除后判零。
  - N14：`NewObject` 之后立即 `check`。

其余条目由子代理按同一标准核实（每条都附了 file:line 证据），我没有逐条复核。

## 六、按口径不报的检查

下列判空即使看起来多余，也一律视为必要，不计入：

- **构造函数之外，对 `UPROPERTY` 组件 / 对象指针的判空。** 本项目有真实案例：`BP_VineSource` 的 `VineGpuMesh` 在资产里存成了 null，代码靠 `RebindVineGpuMeshIfMissing` 兜底。
- **`UFUNCTION` / BlueprintCallable 的参数**，以及蓝图、Python 能调到的入口。
- **以下调用的返回值：** `Cast<>`、`FindObject` / `LoadObject`、`TWeakObjectPtr::Get()`、`SpawnActor`、`GetWorld()`（可能跑在 CDO、编辑器或 commandlet 上）、`GEngine` / `GEditor`、`SceneProxy`、渲染资源。
- **GC 或异步边界之后**再访问的对象。
- **导出 API 的防御性检查**：公开接口留着无害，表里只标「可删」。
- **零引用的 `UFUNCTION` / `UPROPERTY`。** 即使 C++ 里零引用也不判为死代码，因为蓝图、Python、资产可能在用；只列出来供用 Reference Viewer 复核。例如 4.1 末尾的 4 个函数、4.4 D16。

## 七、建议的处理顺序

1. **先修[第二节](#二要先修的真实缺陷p0)。** 按模块分批，每批跑 `RunTests PCGPlugins` 和演示回归，基线见测试记录。第 1-4 条会写坏内存或触发断言，优先级最高（已于 2026-10-24 修复）。
2. **删死代码和死子系统。** 第三节前三项和各组的 dead-code，收益大、风险小。
3. **结构性去重。** 需要先定落点：放基类还是 helper，要不要插中间类（插中间类会影响蓝图资产的类层级）。2026-12-15 出了[落点方案](Plan_StructuralDedup.md)：4.3、4.4 剩下的 19 行逐条核过，8 件可以直接做、6 件待定，没有一件需要插中间类。当天按方案做完（第七批）；剩下的在别的会话的 `CSMeshOps.cpp` 里，另有 `CSRoadNet` 的两份解包待定，见方案。
4. **多余判空。** 按模块批量清理，机械、低风险；可以改成 `check` 的地方，优先改 `check` 而不是直接删。

## 八、2026-11-05 补充：复活的死子系统与旧审计遗留

### 8.1 脏页三角缓存子系统（已删）

`AMeshGeneratorBrushCache` 里的「体素分页三角形缓存」（`EnsureTriangleCache*`、`UpdateMeshGeneratorCacheByBox`、`ClearMeshGeneratorCache`、`DrawDebugActiveVoxels` 等 9 个 UFUNCTION，`FCSMeshGeneratorTriangleCacheRequest` / `Handle` / `VoxelCacheState`、`FCSDebugActiveVoxelOptions` 四个结构体，以及 `StaticMeshPointSampler.usf` 的 `ClearDirtyVoxelCacheCS`、`ScatterTrianglesToVoxelCacheCS`）：

- 2026-08-12 `fd95aff` 以「产出无人消费」删过一次；2026-08-14 的工作区快照提交 `bd46db7` 把另一份旧工作区原样提交上来，整套又回来了（`MeshGeneratorBrushCache.cpp` +969 行）。本审查 10-24 的 X01（三张缓存 RT 不是 `UPROPERTY`）修的就是它。
- 2026-11-05 复核：C++ 唯一调用点是藤蔓表面体素调试箭头（`AVineContainer::DrawDebugVineSurfaceVoxelArrows`），只为把 `GeneratorBounds` 摆好；主生成路早就改成直接摆盒子。工程与插件 Content 二进制检索 9 个 UFUNCTION 名与结构体名零命中（阳性对照 `GenerateMapCliff` 命中 `UEW_CliffGenerate`）。已删除（`862e3d8`），调试那条路改为直接摆盒子。设计文档保留为历史：ComputeShaderMeshGeneratorVoxelTriangleCache.md。
- 教训：快照式提交会把别处删掉的东西带回来。合并他处工作区之前，先对照 `git log --diff-filter=D` 看有没有「复活」的文件块。

### 8.2 旧审计（2026-08）遗留候选

原《项目清理审计记录》（2026-08 的跨模块审计，编号 `csg-*`、`gse-*`、`shaders-*` 等）2026-11-05 按符号对当前代码重查：其中 14 个代表性符号已不存在（`PrepareVVLinesProjected`、`AppendTriangleMeshData`、`CalculateGradient`、`FillSharedGroup`、`SW_SmoothHeight`、`CS_Promote`、`BlurPixelOrig`、`CPF_Findislands`、`SS_RASTERIZESPLINE`、`SelectionMechanic` 等），对应条目作废。`xmodule-1/2`（两份重复头）即本文 4.6 D1 / 4.4 D12，已删。仍然存在、**未按当前代码复核**的 PCGPlugins 候选如下：

| 旧编号 | 位置 / 符号 | 原结论 | 风险 |
| --- | --- | --- | --- |
| `shaders-16` | `MeshFill.usf` 的 `FMESHFILL_TEST` 调试 kernel + 蓝图 `CurvaturePostTest` | 调试残留 | 高：蓝图在引用 |
| `csg-5` | `FMeshFillMult` 排列 | 16 种模式里 5 种从不派发，128 个排列全在编译 | 中 |
| `gse-12` 一带 | `UGeneralMath` | 空桩函数库 | 低（先查资产引用） |
| `hierarchy-11` | `EnqueueGDFJob` | 零生产者 | 中 |
| `pcgep-5` | `MaterialTest` | 死调试函数 | 低（先查资产引用） |
| `gse-14` 一带 | `CreateLandscapeMeshTextureData` | 恒返回空 | 中 |
| `hierarchy-18` | `IsFiniteVector` 多份 | 谓词重复 | 低 |
| `gse-16`、`hierarchy-14` | `GeometryGeneral.cpp` 大段注释代码 | 注释掉的旧实现 | 低 |
| `xmodule-3`、`xmodule-4`、`xmodule-5` | OpenVDB 粒子管线两份、DynamicMesh→UStaticMesh 保存三份、同步回读样板约 9 份 | 跨模块重复（与本文 4.5 P8、4.6 P8 有重叠） | 中 |
| `hierarchy-6` | `ACSCliffGenerateCapture` / `ACSFillTarget` | 重复成员与捕获逻辑，可上提共同基类（与本文 4.5 U1 同源） | 中 |
| `critic-2`、`pcgep-20`、`gse-30` | 三个 `Build.cs` | 依赖重复列出、`Foliage` 未用 | 低 |

旧文档里 PCGPlugins 之外的条目（`mcp-*`、`aitool-*`、`game-*`、工程根目录与工程 `Config` 的卫生项）不属于本插件文档的范围，没有搬过来；需要时从 git 历史取：`git show 671b693:Docs/project-cleanup-plan.md`。
