# PCGPlugins 文档

**这是唯一的文档清单**：README「设计文档」一节只链接这里。新增、删除文档时只改这一处。

2026-11-12 起的约定：已实现或已放弃的功能不留 md，说明写在源码注释里（各模块的主头文件开头有「设计要点 / 规则 / 没做」一段）；这里只留**还没实现的计划与调研**、**带待办的审查**，以及 Tiny Glade 的一份摘要。删掉的文档可从 git 取回（`git show 46b57a0:<路径>`），当时工作区的版本另备份在工程 `Saved/DeletedDocs_20261112/`。

## 已实现功能的说明在哪

| 功能 | 看这里 |
| --- | --- |
| GPU 网格对象层、流与计数契约 | `Source/ComputeShaderGenerator/Public/CSMesh.h` |
| GPU 网格光追 BLAS 与 Lumen surface cache | `CSGpuMeshSceneProxy.h` |
| GPU 实例化、实例剔除与实例编号（开关与实测） | `CSGpuInstancedMeshComponent.h` |
| Nanite 截面 HLOD | `CSNaniteCut.h` |
| GPU 布料、角色碎成布条 | `CSClothSim.h`、`CSClothBandSplit.h` |
| 藤蔓 GPU 常驻、GDF 吸附 | `GeometryEditorActor.h` |
| VDB 网格生成 | `GeometryScriptExtraEditor/Public/GeometryGenerate.h` |
| 实例笔刷 | `MeshGeneratorBrushCache.h` |
| Landscape 图层编辑框架 | `PCGEditorProcess/Public/ComputeShaderLandscape.h` |
| CS2 道路 GPU 移植（约定、精度、与原版差异） | `Source/CSRoadNet/Public/CSRoadNet.h` |
| dirty 驱动的网格 actor 的共同父类：标脏后每 tick 兑现一次、冻结开关 `bBakeNanite` 与节奏（路网、Tiny Glade 都派生自它） | `ComputeShaderGenerator/Public/CSGpuMeshActor.h` |
| 一块网格的两种显示形态：编辑时画 GPU 网格、静置后画 Nanite 烘焙，何时画哪种的统一规则 | `ComputeShaderGenerator/Public/CSMeshRenderComponent.h`（Two forms of one mesh）、`CSMeshBake.h`、`CSMeshWrite.h` |
| 分块网格：tile 大小热调、旧 tile 画到新 tile 落地（城市路面与地面在用） | `ComputeShaderGenerator/Public/CSTiledMeshSet.h` |
| 路网分 tile 局部更新（哪条路归哪个 tile、一次编辑弄脏哪些 tile） | `CSRoadNet/Private/CSRoadTiles.h` |
| 路图：路网画的路常驻显存（轮廓曲线、路口、网格），任何 pass 查是否是路、离路缘多远、最近路口、拐角两侧的路 | `CSRoadNet/Private/CSRoadMapGpu.h`、`Shaders/Private/CSRoad/CSRoadMap.ush` |
| 悬空体量：路网的在楼 dirty tile 的 GPU 扫描里排、算进指纹，沿街楼带的单独跑一次 GPU | `CSRoadNet/Private/CSCityAirLotsGpu.h`、`CSCityAirLots.h` |
| 城市地面（只读高度图、单层 mesh）、台地（含切掉小于 90° 的尖角） | `CSRoadNet/Private/CSCityGround.h`、`CSCityTerrace.h` |
| 城市地面附属物（三层画笔层、每个 mesh 一份 profile、GPU 按地面 data 放置） | `CSRoadNet/Public/CSCityGroundProps.h` |
| GPU 立面套件；立面写入的流程（楼的盒子怎样变成墙面模块：两张 RDG 图、计数回读、风格 bank）见 [CityBuildings_Facade.svg](../CityBuildings_Facade.svg)（图画的是 11-23 B6、C7 之前的写法：现在一次写入只建一个 job、按楼 data 落地，以头文件为准） | `CSRoadNet/Public/CSCityFacadeKit.h`、`CSRoadNet/Private/CSCityFacade.h` |
| 批量楼的楼块：底稿在 GPU 上排、编辑时只推导附近的楼块；楼属性 buffer（密度、大小、层数、朝向）；编辑器里鼠标附近的楼块外框 | `CSRoadNet/Private/CSCityLotsGpu.h`、`CSCityLotsLayoutGpu.h`、`CSCityFieldBuildingMaps.h`、`CSCityLotHints.h` |
| 手放楼的判脏（GPU 指纹） | `CSRoadNet/Private/CSCityBuildingPrint.h` |
| 立面附属件、可放置区域、夜之城附属物简模 | `CSCityAttachmentProfile.h`、`CSCityPlacementProfile.h` |
| Palmsland 道路关卡导入 | `Scripts/ImportCS2Roads.py` |

## Tiny Glade

- [Tiny Glade 复刻：摘要](TinyGlade/index.md)（架构、D1–D14 裁决编号、用户裁决、没做完的事；源码注释里的「D6」「裁决三」指的就是它）

## 计划与调研（未实现）

- [城市编辑：CPU 部分搬上 GPU 的计划](../CityEditGpu_Plan.md)（插件根；2026-11-18：路网、楼宇、地面每种编辑在 CPU 上做什么及实测耗时，三批迁移项，帧配额、分块烘焙、GPU 网格层收紧这些底座。原「分块脏区」「帧配额调度」「GPU 网格收紧审查」三份没做的部分并在这里；台地图：[现在的问题](../TerraceVectorize_Problems.svg) / [整图版流程](../TerraceVectorize_Flow.svg)；[拖路耗时](../RoadDrag_Timing.svg)；[各阶段耗时：最早实测 → 现在](../CityEdit_StageTiming.svg)；[楼宇各阶段在 CPU 还是 GPU](../CityBuildings_GpuMigration.svg)）
- [城市各套 tile 整理：剩下没做的](../CityTiles_Plan.md)（插件根；11-30 已实现：所有 tile 从世界原点起、取 32 m × 2^k，路面 tile 和楼 dirty tile 按世界坐标归属，楼 dirty tile 256 m，地面格 32 m，旧花坛推车退役。没做的：自动的楼 data 按米定、楼 dirty tile 和地面 data 并入路面 tile、地面只等碰得到的楼 dirty tile、迁移代码的去留；地面 32 m 的耗时和画面没测）
- [楼块交互：拖动楼块与手动楼 data](../CityLotEdit_Plan.md)（插件根；11-27 已实现：手动楼块表在 GPU、归属性场 actor，路网 derive 直接读；抓手每帧从 GPU 读，拖动自动楼转成手动，拖走后原处照底稿长回来；手放楼按按钮进表，一个关卡只认第一个 BP_CityLotEdit；车库跟着进表。11-30：选中抓手，左上角浮窗里改 8 个参数（套件、风格套件、高度、退让、体量、转角），自动楼改了就原地变成手动楼。没做的：进表后变回 actor、车库换路网、面板里的车库和宽深轮廓；待确认：出现距离、BP_CityLotEdit 放哪些关卡）
- [GPU 批量刚体沉降](GpuRigidSettle_Plan.md)（粒子簇形状匹配，布料的姊妹篇）
- [GPU 肉模拟：开源方案对比与 RDG 肉-肉交互选型](GpuFleshSim_Survey.md)（2026-11-11 调研，11-12 补充）
  - [人体肉的分层：骨、肌肉、脂肪、皮肤](GpuFleshSim_HumanLayers.md)（2026-11-12）
  - [P0 + P1 原型实现](GpuFleshSim_Impl.md)（2026-11-12：VBD 四面体 + 肉体之间点-三角接触 + 截断 + 动量校正，`ACSFleshActor` 摆进关卡即可看；20 条自动化测试全过，两球对撞 / 十块落箱 0 穿插；残留与耗时实测、边-边接触与性能是下一步）
- [藤蔓生成异步改造方案](../VineAsyncPipeline_Plan.md)（插件根；2026-10-08，待定；流程图 [当前](VineAsync_CurrentFlow.svg) / [目标](VineAsync_TargetFlow.svg)）
- [独立藤蔓运行时 Actor：Nanite 表面生成方案](../VineRuntimeSkill_Plan.md)（插件根；2026-10-08 草案）
- [CSSceneDirty3D：场景级三维 Dirty 区域系统](cs-scene-dirty-3d-design.md)（设计，未接入）
- [夜之城楼宇：立面升级、楼间连接与分块](NightCity_Buildings_Plan.md)（2026-11-18 由三份合并：三栋楼的模组拼接拆解与立面升级五阶段；楼间连廊、电线、管线；World Partition 持久化、远景与稳定 ID。已落地的建筑语法、立面套件、附属物、局部 tile 更新已删去）
- [城市区域三角形：地面附属物放在哪](CityZoneTriangles_Plan.md)（2026-11-13 方案：三维可站立面三角形，边只标是不是门，人行道分三带；附属物一侧的偏好与打分已随地面附属物系统落地，这里只留区域层）

## 审查（带待办）

- [代码冗余与空指针检查审查](Review_CodeRedundancy.md)（338 条，进度标在各条末列）
- [城市楼宇逻辑精简](Review_HouseRedundancy.md)（11-16 房屋冗余审查的城市部分，11-22 核过剩 58 条；用户 11-18：精简时顺便把逻辑迁上 GPU，Tiny Glade 不管。10 条随 CityEditGpu_Plan 的楼宇步骤一起做（C2 11-23、B6 和 C7 11-24 已做，对应条目审查里还没删；楼带的楼块上 GPU 未排），18 条在 GPU 上去重，29 条 CPU 零碎）
- [PCGPlugins 结构优化方案](Plan_PluginStructure.md)（阶段 1 已做，搬家类阶段未动）
- [MeshBoolean 焊接流程的失败情况](meshboolean-weld-failure-cases.md)（Houdini 复现截图）

## 其它

- 浅水模拟：生命周期图 [shallow-water-lifecycle.svg](shallow-water-lifecycle.svg)、体素地形构建流程图 [ShallowWater_VoxelGridBuild_Flow.svg](ShallowWater_VoxelGridBuild_Flow.svg)；水面材质 Custom 副本的工具链见 `Scripts/CSSWCustom/README.md`
- [Motion Matching 与动画预测插件移植说明](motion-matching-plugin-porting-guide.md)（工程里的 GASP 移植，不是本插件的功能）
