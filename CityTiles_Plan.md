# 城市各套 tile 整理：剩下没做的

2026-11-27 起草，11-30 实现了对齐。用户的要求：「应该先整理以下各个 tile。修改尺寸看看能不能对齐的。还有有没有可以合并的。写一份 md 放在插件根目录」。

已实现的部分，规则写在各头文件开头，这里不再重复：

- 共用网格：`CSCityGrid.h`。所有格子和 tile 从世界原点起、沿世界 x、y；32 m 格、64 m 页；路面 tile、楼 dirty tile、地面 data、台地 tile 的边长都取 32 m × 2^k，大的由整数个小的拼成。
- 路面 tile 按世界坐标归属：`CSRoadTiles.h`（`FTileFrame`），路网平移、转角度也对齐世界。
- 楼 dirty tile 按世界坐标归属，默认 256 m：`CSRoadNetworkActor.h` 的 `BuildingTileSize`、`CSCityLotsGpu.h`。
- 地面格 36 → 32 m，地面 data 取 32 m × 2^k，台地 tile 默认 256 m（512 格）、至少 64 格：`CSCityGround.h`、`CSCityFieldActor.h`。
- 退役旧花坛推车（地面附属物方案的 6b）和空地风格的迁移：`CSCityFieldActor.h` 开头、`CSCityGroundProps.h`、`CSCityGroundKit.h`。

## 1. 用户的裁决

- 11-27「我认为可以按64m对齐」：以 64 m 为基，地面格改 32 m。
- 11-27 选「顺便退役旧花坛推车」。11-30 迁移映射、`AutoType` 和其余几条都选了建议项：Planter → 类型 1 富人区，NightMarket → 类型 4 小吃街，Empty → 显式 0；`DA_NCGroundProps` 的 `AutoType` 取类型 1、密度 0.23；加载时自动迁移。
- 11-27「楼先设计为256」：楼 dirty tile 固定 256 m，不跟着路面 tile 变。
- 自动的楼 data：另一会话转达用户「暂时维持现状」，`CSCity.BuildingPageTiles` 仍是 2，256 m 的楼 dirty tile 下是 512 m 见方。
- 11-30：`BuildingTileSize`、`GroundTileSize` 先保留，只守 32 m × 2^k；Palmsland 存盘的路面 tile 仍是 256 m（没采纳 H8 建议的 64 m）。

## 2. 没做的

### 2.1 自动的楼 data 按米定

- 现在边长 = 楼 dirty tile 边长 × `CSCity.BuildingPageTiles`（默认 2）。用户说暂时维持现状。
- 要做时：改成直接给边长（米），每边几块楼 dirty tile 由它算出：`max(1, 边长 / 楼 dirty tile 边长)`，初值建议 512 m。改在 `CSRoadNetworkActor.cpp` 的 `CVarCSCityBuildingPageTiles`、`SyncBuildingPages`、`CSRoadNetworkActor_PageOf`，测试 `CSCityFacadePageTests.cpp`。
- 它是 2.2 的前提：楼 dirty tile 变小而自动的楼 data 还按块数定，组件数按面积往上涨。按 Palmsland 粗估（没测），64 m 楼 dirty tile 下组件最多约 3 万个，缓冲下限约 3.6 GiB。

### 2.2 楼 dirty tile、地面 data 并入路面 tile

- 对齐以后，`BuildingTileSize`、`GroundTileSize` 为 0 时就是路面 tile 那一套方块、那一套键；现在楼 dirty tile 默认 256 m，单独设着。
- 要去掉 `BuildingTileSize`：先做 2.1，再测 64 m 楼 dirty tile 下 Palmsland 整网重写的批数和总时间（每批最多 16 块；现在改 `TileSize`、kit 时楼宇约 40 批、合计约 11 s，见 `CityEditGpu_Plan.md`）。
- `GroundTileSize` 去不去，跟着这条一起定。

### 2.3 地面 data 只等碰得到它的楼 dirty tile

现在地面要等楼 dirty tile 全写完才写（`CSCityLotsGpu.h`）。格线对齐以后，可以改成一块地面 data 只等碰得到它的那几块楼 dirty tile。没排。

### 2.4 内部格子的常数（可选）

`LotsGridCellCm`（32 m）、`InteriorRegionCellCm`（64 m）、`RoadMapCellCm`（32 m）还是各写各的数，可以改用 `CSCity::GridCellCm`、`GridPageCm`。值不变，只是以后不会再单独改出别的尺寸。

### 2.5 迁移代码的去留

`CSCityFieldGapStyles.cpp` 的加载时迁移和 `CSCity.GapStyles` 命令还留着。插件里有属性场的 6 个关卡 11-30 都开过：`L_NCBlocksHill`、`L_NCGroundProps` 迁移后已存盘，另外 4 个没有空地风格。另一份 PCGPlugins 副本里的关卡没查过，查完再删。

## 3. 要测的

只在 N 卡上带保护跑。

- 地面格 32 m：
  - 每块地面 data 的 GPU 时间：256 m 的地面 data 是 64 格 × 每格 16 线程，原来 252 m 是 49 格 × 52 线程；
  - 地面 mesh 的三角形数；
  - 拍图核对：地面形状不变（三角形分法会变），旧花坛推车没了，新地面附属物出现在没画类型的地面上（`AutoType` 1 以后）。
- 2.1 做了以后：Palmsland 的组件数和显存应与现在相同，拿 `-Kit facade` 复测核对。
