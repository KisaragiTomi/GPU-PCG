# Tiny Glade 复刻：摘要

Tiny Glade 式交互房屋与地面的唯一一份文档。2026-11-12 起，已落地或已放弃的设计、对照、逆向与审查文档全部删除，各模块的口径以源码注释为准；这里只留架构、裁决编号（源码注释里的「D6」「裁决三」等指的就是下表）、用户裁决和没做完的事。

删掉的原文（`Plan_House.md`、`Plan_Wall.md`、`Progress_ModuleComparison.md`、`House_Window.md`、`RE_*`、`Review_*` 等 26 份）可从 git 取回：`git show 46b57a0:Docs/TinyGlade/<文件名>`；工作区当时的版本另备份在工程 `Saved/DeletedDocs_20261112/`。

## 架构

- **公共基类 `ACSTinyGlade`**（`CSTinyGlade.h`）：地面、房屋、墙、塑形物、楼梯都是「CPU 权威数据 → `FCSGpuMeshCPUData` 快照 → `UCSMesh`」的同构 actor。基类收敛网格槽（渲染组件 + transient `UCSMesh`、在途只留最新一份、形状 / 摆位两级哈希）、声明式重求值入口 `ReevaluateSite()` 和实例族清单。gpumesh 全线无碰撞，拾取一律解析（地面镜像高度场、参数化 OBB）。
- **地面 `ACSGroundActor`**：规则网格 + CPU 权威镜像（高度、顶点色，UPROPERTY 存盘）；GPU 只是镜像的投影，查询不回读。一个 actor 一张网格，不分块。
- **通知**：v1 不用 CSSceneDirty3D，全部直推 —— 地面经 `OnGroundChanged`（带世界脏盒，消费者目前无视它）广播，房子 / 窗由根组件 `TransformUpdated` 标脏；一律本帧标脏、下一帧在房子自己的 Tick 里重建（编辑器后台时 actor 不 Tick）。
- **房屋 = 声明式重求值**：门洞、柱、接触段等目标状态由「自身参数 + 地面镜像 + 邻居 + 特征标记」只读推导，变了才重建；整栋一次 `EditMeshAsync`，交互热路径零阻塞（`UCSMesh::GetBlockingFlushCount` 断言）。
- **墙统一**：房子与样条墙共用 `CSWall` 核心与 `ACSWallBase`（2026-09-22）。

## 裁决编号

| 编号 | 内容 | 状态 |
| --- | --- | --- |
| D1 | 地面 `ACSGroundActor` | 已落地 |
| D2 | 顶点色笔刷（3D 球，脚本落笔要自己贴地） | 已落地 |
| D3 | 通知：全量直推，不用 CSSceneDirty3D | 已落地 |
| D4 | 房屋：落座（footprint 全域取 max、升降对称）、屋面四坡 + 瓦、露台、底面 `bBottomFace` | 已落地 |
| D5 | 拉尺寸：实体抓手 actor + 标准 gizmo，不做自定义 EdMode / HitProxy | 已落地 |
| D6 | 门洞：道路驱动，拱宽 = 路在墙上截出的弦长，过宽切成拱廊；离地越高门越窄直至消失 | 已落地 |
| D7 | 接缝：两房 footprint 相交才生；共享接触记录、一条缝只砌一次、柱逐接触出不跨接触合并 | 已落地（横缝只判定不出产物） |
| D8 | 特征标记（窗）：自动 attach、无宿主自毁；窗贴墙脚变门；不做转角窗 | 已落地 |
| D9 | 承重柱 + 地形塑形物（mask + SDF + 圆滑，台顶 = actor 高度） | 已落地 |
| D10 | `UCSHouseSubsystem` | 2026-09-16 删除（名单 = `TActorRange`，找宿主 / 放窗在 `UCSHouseLibrary`） |
| D11 | 样条块排布 `SolveBlockLayout` | 已落地，石阶与门框复用 |
| D12 | 摆件：锚点层 | 已落地；复杂度场那一半有意不做（裁决五） |
| D13 | 藤蔓：房面 target + 地面 source，GPU 管子 + 生长动画 | 第一档落地 |
| D14 | 渲染与光照：VSM 关、观感一轮、代理不许有真洞 | 已落地 |

其它编号：裁决一 删旧石阶路、门框改用块排布；裁决二 两房交汇只产生接缝砖，其余完全独立；裁决三 避免一切真几何洞，一律在材质 / 渲染层挖；裁决五 D12 保留自有场；裁决六 `M_TG_Texture` 改 DefaultLit；裁决七 塑形物二次抬升留 2% 溢出（09-29 起台顶 = actor 高度，已推翻）；C1 窗户谓词降成一维 S 区间。

## 用户裁决（别再推翻）

- 拉尺寸的高度控件仍是四条框，不按 TG 改成竖箭头；推墙 / 楼梯用 TG 箭头（09-22）。
- 承托梁（照 `construct_rect_bottom_layer` 加的）TG 里没有这个结构，已退回，别再加（09-17）。
- 屋顶瓦不要随机起伏、不要檐口起翘，只留瓦端抬高与水平抖动（09-15）；瓦按 TG 真值：45 × 64 × 10 cm、排距 / 列距 45（09-29）。
- 脊长可调，脊长 = 房长时四坡变双坡 + 三角形山墙（阶梯 / 悬挑两种）（10-02）。
- 折线 footprint 不做凹形，使用时取凸包、不回写；锥子数 = 凸包边数（09-14）。
- 房屋更新由房子自己 Tick 兑现，不要 subsystem（09-11 / 09-16）。
- 附属物用资产自带材质（覆盖属性为空 = 资产材质）（09-15）。
- 窗不出框砖，门照旧出（09-06）；永久放弃转角窗（09-05）。
- 岩壳用程序化胞腔、M = 16；竖向厚度 / 基准偏移 / 起伏用世界厘米，不随胞腔缩（09-30）。
- 草和花不投影（花走 CSM 的经典副本）；VSM 关掉。
- 地被、石阶散布全在 GPU 上；摆件与藤蔓只在编辑提交时重生成，拖拽期间完全不动。

## 没做 / 待定

- 地面不分块：单 actor 单网格；道路语义固定在顶点色 R，多种地表会争通道。分块的做法（原 `TiledMeshDirty_Plan.md` 1.3，2026-11-18 并入这里）：镜像仍是一整张，网格按格切进一个 `UCSTiledMeshSet`，`OnGroundChanged` 带的脏盒按格标脏、只重写碰到的格；用户 11-12 定激活带冗余，脏盒先外扩一圈（笔刷半径 + 法线 / 平滑要看的邻域）再按格标脏，格边顶点的法线从整张镜像取邻格高度算，两边算出同一个值、不出光照接缝。镜像的序列化（257² 的增量基准）保持一整张不动。改动最大，放最后。
- 冻结（`ACSGpuMeshActor` 的 `bBakeNanite`，Tiny Glade 默认关；11-13 房体、柱、样条墙已接上，测试 `TiledMesh.TinyGladeFreeze`）：没在编辑器里看过冻结后的房子画面（房体靠 UV1 裁剪场挖洞，Masked，Nanite 下更贵）；藤蔓管、楼梯、样条块不参与冻结；冻结后第一次改动要同步给 GPU 网格重新分配显存（几毫秒），没改成异步。
- D7 横缝只判定、不出产物；角柱截面与叠块随机度按目视调。
- D12 复杂度场；D13 花、三季、上屋顶、wall_jump。
- 玩家楼梯：挂墙托架、穿墙洞、分叉图。
- 岩壳稀疏化 P2 增量、P3 分页；`L_TerrainOpsDemo` 的 `RockShellChipAmount` 35 cm 覆盖值要不要清掉待定；关卡仍挂 `MI_rocky_terrain`，运行时假倒角组合没看过。
- `House_Pillar` 两个旧排距覆盖值待 Reset；鸟窝发白未查完。
- 运行时（PIE）交互外壳；侵入过深时整对不生还是合并成一栋。

## 本目录的非文档文件

`img/`（TG 实拍参考与出图对照）、`*.svg`（流程图，已无正文引用，留作参考）、`evidence/`（反汇编与着色器摘录）、`geo/`（TG 原始几何，不入库）、`TinyGlade.hip` / `Tree.hip` 与 `build_tree.py` / `measure_cards.py`（Houdini 原型）、`RockShell_Pattern.preview.png`（`Scripts/VerifyRockShellGlb.py` 的输出）。

## 回归

C++ 测试 `PCGPlugins.ComputeShaderGenerator.House*` / `Ground*` / `Wall*` 与 `PCGPlugins.TinyGladeHouse.*`；演示关卡无头回归 `Scripts/TinyGladeDemoRegression.py`（必须真 RHI）。已知长期失败：`TinyGladeHouse.Vine.StrandMatchesRecords`、`Vine.TubePath`（用户说不必关注）。
