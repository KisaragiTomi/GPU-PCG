# 结构性去重落点方案

[返回文档索引](index.md)

[代码冗余与空指针检查审查](Review_CodeRedundancy.md) 第七节第 3 步「结构性去重」的落点方案。2026-12-15 定下的 14 件当天按方案做完，各条状态标在审查文档里（第七批）。本文只留没做的：一部分在别的会话的 `CSMeshOps.cpp` 里，另有 `CSRoadNet` 的两份解包要先定。

路径默认在 `Source/ComputeShaderGenerator/` 下，行号以 2026-12-15 为准。

## 一、等 `CSMeshOps.cpp` 收尾再做

这个文件归别的会话，下面几处都没动。共享的落点已经就位，那边收尾后各改几行即可。

| 条目 | 位置 | 做法 |
| --- | --- | --- |
| G3-25 | `Private/CSMeshOps.cpp:519` | `UCSMeshOps::InvalidateSections` 纯转发 `Context.InvalidateSections()`，9 个调用点改直调后删掉 |
| G3-06 | `Private/CSMeshOps.cpp:669` | 第三份建索引 SRV，改调 `Private/MeshGeneratorInternal.h` 的 `CSMeshGenInternal::CreateIndexBufferSRV` |
| G3-07 | `Private/CSMeshOps.cpp:473` | `CSMeshOps_PackSnorm8888` 改用 `Private/CSPackedVertex.h` 的 `CSPackSnorm8888`。随之改 `Shaders/Private/CSPackedVertex.ush` 开头的注释：不再提 `CSMeshOps.cpp`；「逐位一致」改成取整差异的说法（乘 127 后恰好落在 .5 时，CPU 的 `FMath::RoundToInt` 往上进、HLSL 的 `round` 取偶，差 1，见 `CSPackedVertex.h` 头注释） |
| G3-35 | `Private/CSMeshOps.cpp:615`、943、1195 | 三处判空改 `check(Context.HasStandardStreams())`，1195 那处对 `Payload` 的判断保留；`CSMeshOps_HasVertexStreams`（466）查的正是这 8 条流，与 `FCSMeshEditContext::HasStandardStreams()` 重复，一并删掉 |

## 二、`CSRoadNet` 的两份解包

`Source/CSRoadNet/Private/CSCityFarBake.cpp:33-37` 的 `FarBake_Unpack`、`CSCityGround.cpp:1186` 的 `Unpack` 都是 snorm8888 解包。`CSPackedVertex.h` 是 `ComputeShaderGenerator` 的私有头，`CSRoadNet` 包含不到，要合就得把它挪到 `Public/`。`CSCityFarBake.cpp` 的注释已经同时指向 `.ush` 和这个头。

## 三、待决问题

1. **`CSPackedVertex.h` 要不要挪到 `Public/`，把 `CSRoadNet` 那两份解包也合进来？** 建议挪。理由：头里只有两个 inline 函数，公开后 `CSRoadNet` 两处各改成一行调用；不挪就维持现状，三份解包靠注释互相指着。
