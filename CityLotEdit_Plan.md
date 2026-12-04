# 楼块交互：拖动楼块与手动楼 data

2026-11-27 起草，同日实现了第一阶段和手放楼加入表。用户的要求：

- 「编辑有可能会弄一堆手动楼。因此它可能会有非常多个。」
- 「我希望cpu根据楼快生成可交互UI。然后我移动那些UI就可以移动楼块，当自动楼被移动了之后它会进入手动楼data里面。数据权威在gpu」

已实现的部分，规则写在各头文件开头，这里不再重复：

- 手动楼块表：`CSCityManualLot.h`（一条手动楼；拖起、拖走后原处怎么办也写在这里）、`CSCityManualLots.h`（GPU 上的表）、`CSCityFieldActor.h` 里 CityLotEdit 那一段（属性场的接口、回读、撤销）
- 路网读表：`CSCityLotsGpu.h` 的 `SetManual`；手动楼的车库：`CSCityManualLot.h` 的 `GarageId`、`GarageNetwork`，`CSRoadNetworkActor.h` 的 `ManualGarageStatus`
- 手动的楼 data：`CSCityManualFacades.h`
- 抓手：`CSCityLotHandles.h`（索引和每帧短表）、`CSCityLotHandleActor.h`、`CSCityLotEditActor.h`
- 手放楼加入表、一个关卡只认第一个 `BP_CityLotEdit`：`CSCityLotEditActor.h` 开头、`CSCityBuildingActor.h` 的 `JoinGpuTable`
- 按钮：`CSCityLotEditSetup.h`、`Scripts/CS2Road/MakeCityLotEdit.py`
- 抓手的参数面板（11-30，左上角浮窗里的 8 个参数）：`CSCityLotHandleActor.h` 开头、`CSCityManualLot.h` 的 `FCSCityManualLotLook`、`CSCityFieldActor.h` 的 `SetManualLook`
- 测试：`Source/CSRoadNet/Private/Tests/CSCityManualLotsTests.cpp`（含 `ManualLook`、`LotHandlePanel`）、`CSCityBuildingJoinTests.cpp`，`Source/PCGEditorProcess/Private/Tests/CSCityLotEditSetupTests.cpp`、`ViewEditOverlayCategoryTests.cpp`（`CityLotEditButtons`：按钮进左上角浮窗；`CityLotHandlePanel`：抓手的 8 个参数进浮窗）

## 1. 用户 11-27 的答复（原话）

- 原位置：「自动楼一直按底图生成不会变，它只会避让自动楼。移动了自动楼它会进入手动楼data。自动楼生成的时候发现这里有占位自然就避让了」「拖走自动楼后相当于自动楼 dirty 它将在下一帧更新，而这一帧将组件移动到手动楼data。下一帧自动楼由于dirty 更新后，发现这里已经有手动楼。所以当前处不生成任何东西完成闭环」「拖走了之后底稿没变，它就应该长出来」
- 手放楼 `ACSCityBuildingActor`：选「改成写进手动楼块表」。放法：「从面板拖进关卡的建筑，通过一个按钮加入gpu体系。同样在左上角UI中显示按钮。这时需要确保场景中只有一个manager actor。不能有多个。如果有多个所有的操作只对第一个有效。并且要有警报。同样  manager actor需要有一个按钮收集场景中所有的ACSCityBuildingActor」「暂时不考虑加入gpu buffer后怎么变回来」
- 抓手显示：「检查我的cssw 显示左上方UI的功能。按照那个做一个按钮。content中需要有一个蓝图子类调用这个功能。场景里放这个子类」
- 没有属性场 actor 的关卡：选「自动建一个」。
- 更早的：「让属性场actor拥有手动楼 组件」「UI每帧从GPU读取，当楼快产生变化就更新索引」「按摄像机距离与摄像机射线与地面的交点距离，两者作为出现距离」「道路与手动楼交汇后，让它们穿插，可以让问题暴露出来」「手柄当前只能平移」。
- 11-30 进表后怎么改参数：「我在想，我的项目中已经有在左上角出现UI窗口的逻辑。能不能将参数绑定到上面。」「或者说比较稳妥的方法是先产生一个actor然后将参数绑定上去？这样销毁什么的也会更稳。不过我还是希望能简化步骤」，听了「参数挂在抓手上」的方案后：「先暂时做8个最终要的参数。」

## 2. 待用户确认

1. 「任一够近就出现」是按「两者作为出现距离」理解的。现在的默认值：离相机 150 m、离视线落点 80 m、最多 256 个，都在 `BP_CityLotEdit` 上能改。
2. `BP_CityLotEdit` 现在只放进了 `L_NCBlocksHill`。其他关卡要不要放。

## 3. 没做的

### 3.1 手放楼进表之后

关卡里的手放楼照旧是 actor，按了按钮才进表，所以生成手放楼的测试和 Python 脚本都不用改。进表之后：

- 变不回 actor：用户「暂时不考虑加入gpu buffer后怎么变回来」。
- 抓手面板只有 8 个参数（套件、风格套件、高度、退让、体量形状、叠法、悬挑、转角）。车库（开关、车道、范围、位置）、宽、深、轮廓、朝向都还不能在面板里改。
- 车库跟着进表时的路网（`GarageNetwork`）。楼挪到别的路网那边，或那个路网删了，车库就没路网接了。
- 车库状态只记在路网的 `ManualGarageStatus` 里，编辑器里看不到。

### 3.2 其他

- 楼块索引没分网格：每帧扫全部楼块，Palmsland 约 7 万块。楼块到百万级再加网格。
- 热页换冷页时，冷页里那一栋用 `RemoveFacadeKey` 去掉，没用方案里说的 `FacadeHideCS`。两者都要重传那几族的 GPU-Scene；改动频繁了再换。
- 空中体量给手动楼的分格按一栋不超过 128 m 估的。更大的手动楼会丢格，跟溢出一样处理。
