# GogetaFS 共享数据块 GC 设计

## 1. 目标与边界

本次修改面向 `main-dev` 分支，使 Gogeta 管理的数据块在引用计数大于 1 时也能完成 GC 搬迁。搬迁前后保持以下关系：

- 每个逻辑 owner 的 LFP 条目由 `(old PBN, FP)` 更新为 `(new PBN, FP)`。
- `rht` 中的 `FP -> canonical PBN` 更新为 new PBN。
- `revmap` 和 `map_blocknr_to_pentry` 从 old PBN 迁移到 new PBN。
- 引用计数不因物理搬迁发生变化。
- new PBN 只产生一次 `SIT +1`，old PBN 在所有 owner 更新完成后产生一次 `SIT -1`。
- 普通 F2FS 数据块继续使用原生 GC 路径。

测试代码仅写入 `/home/sean/GogetaFS-DevTests`。GogetaFS 仓库只包含文件系统实现、必要的 invariant 检查和受编译选项控制的调试信息。

## 2. 当前限制

`gogeta_gc_prepare_move()` 和 `gogeta_gc_commit_move()` 当前要求 `refcount == 1`。这一条件保护了现有单 owner 搬迁流程，因为 `move_gogeta_data_page()` 最后只更新 summary 指向的一个 node entry。

共享数据块具有多个 LFP 条目，但 F2FS summary 只记录物理块首次写入时的一个 `nid/ofs_in_node`。该 owner 后续被覆盖或删除后，summary 可能已经陈旧。当前 `gc_data_segment()` 在识别 Gogeta 数据块之前调用 `is_alive()`，因此共享块可能在进入 Gogeta GC 路径之前被跳过。

只删除引用计数检查会产生以下状态：

```text
rht/revmap: FP -> new PBN
summary owner: LFP -> new PBN
other owners: LFP -> old PBN
SIT: old PBN invalid
```

其他 owner 随后读取 old PBN，形成悬垂物理地址。

## 3. 方案选择

采用运行时 owner 索引，记录 canonical PBN 的全部逻辑 owner。GC 通过 owner 索引定位当前有效 owner，并更新所有 LFP 条目。

未采用的方案包括：

- 每次迁移共享块时扫描全部 node page。该方案不增加常驻索引，但 GC 成本随文件系统元数据规模增长。
- 将 node entry 中的 PBN 改为提示信息，并在每次读取时通过 FP 查询 rht。该方案会改变读取、截断、恢复、extent cache 和 F2FS 块有效性检查的语义，修改范围较大。

调试构建可以使用全 node 扫描核对 owner 索引，但扫描结果不参与正常 GC 决策。

## 4. Owner 索引

### 4.1 Owner 标识

每个 owner 至少记录：

```text
ino
nid
ofs_in_node
logical block index
```

`nid/ofs_in_node` 定位持久化 LFP 条目，`ino/logical block index` 定位 inode 和 extent cache。GC 使用四个字段共同校验 owner，不能只相信内存索引。

### 4.2 rht entry 扩展

`struct gogeta_rht_entry` 增加：

- 第一个 owner 的内嵌存储。
- 额外 owner 的 `hlist_head`。
- owner 数量。
- owner 集合锁。
- 迁移状态标记。

refcount 为 1 时不额外分配 owner 对象。第二个及后续 owner 从独立 slab cache 分配并加入 hlist。owner 删除到只剩一个时，将剩余 owner 收回内嵌存储并释放额外对象。

运行时 invariant 为：

```text
owner_count == refcount
node(owner).blocknr == rht_entry.blocknr
node(owner).fp == rht_entry.fp
```

### 4.3 生命周期

owner 索引不是新增的磁盘结构。挂载时扫描 LFP 条目，与 rht、revmap 和 refcount 一起重建。

普通映射变化在同一个 Gogeta 映射操作中完成：

```text
新增引用: node entry 更新 + owner 添加 + refcount 增加
删除引用: node entry 更新 + owner 删除 + refcount 减少
覆盖引用: 从旧 entry 删除 owner，再向新 entry 添加 owner
```

owner 的维护入口放在 LFP 实际发生改变的位置。`__set_data_blkaddr()` 能读取旧 `(PBN, FP)` 和新 `(PBN, FP)`，但上层路径仍需声明操作类型，防止预分配、恢复替换和普通 F2FS 元数据被错误计入。

## 5. 并发控制

`struct gogeta_meta` 增加映射更新 rwsem：

- 普通 Gogeta 写入、覆盖、截断和释放在整个 LFP/refcount/owner 状态转换期间持有读锁。
- Gogeta GC 迁移持有写锁。

普通操作之间仍可并行；同一 rht entry 的 owner 链表由 entry 内部锁保护。GC 获得写锁后，owner 集合在本次迁移期间不再增加或删除。

GC 不要求同时持有所有 owner inode 的 `i_gc_rwsem`。它锁定并校验各 node page；旧物理块在全部更新结束前保持 SIT 有效，因此并发读取在迁移过程中读取 old PBN 或 new PBN 都能得到相同数据。

普通映射修改必须在取得 dnode/node page 之前进入 Gogeta 映射读锁。当前先取得 dnode、随后才进入写入函数的调用点需要向上移动加锁边界。GC 先取得 Gogeta 映射写锁，再读取或锁定 owner node page。

锁顺序固定为：

```text
已有 inode/data-page 锁
-> Gogeta 映射 rwsem
-> node page 锁
-> rht entry owner 锁
-> revmap/xatable 锁
-> SIT 锁
```

实现阶段需要审计所有获取 Gogeta 映射锁的路径，不允许反向获取 inode 锁。

## 6. GC 发现路径

`gc_data_segment()` 对每个 SIT-valid 数据块先检查 `gogeta_block_owned()`：

```text
SIT-valid PBN
├── Gogeta-owned
│   ├── 从 owner 索引选择候选 owner
│   ├── 读取 node page
│   └── 校验 PBN、FP、nid 和 ofs_in_node
└── 非 Gogeta-owned
    └── 继续使用 summary + is_alive()
```

如果 owner 索引中的候选已经陈旧，GC 将其从索引中剔除并尝试下一个 owner。没有可验证 owner、owner_count 与 refcount 不一致或 metadata lookup 不一致时，本轮返回 `-EAGAIN`，不修改 SIT。

summary 仍写入 new PBN，对应迁移时选中的一个有效 owner。后续 GC 不依赖该 summary owner 长期存活。

## 7. 共享块搬迁流程

1. 获得 Gogeta 映射写锁。
2. 通过 old PBN 查询 revmap、rht entry 和 owner 集合。
3. 校验 `refcount > 0`、`owner_count == refcount`、rht canonical PBN 等于 old PBN。
4. 选择一个有效 owner，读取数据页并等待 old PBN 的 writeback。
5. 分配并写入 new PBN。`fio.gogeta_skip_old_blkaddr_release` 设为 true，使该步骤只执行 new PBN 的 `SIT +1`。
6. 逐个锁定 owner 的 node page，确认条目仍为 `(old PBN, FP)`，然后改为 `(new PBN, FP)` 并标记 node page dirty。
7. 更新或失效每个相关 inode 的 extent cache，防止读路径继续命中 old PBN。
8. 将 revmap 和 `map_blocknr_to_pentry` 从 old PBN 迁移到 new PBN，再更新 rht entry 的 canonical PBN。
9. 对 old PBN 调用一次 `f2fs_invalidate_blocks_raw()`，执行 `SIT -1`。
10. 释放映射写锁。

refcount 和 owner_count 在上述流程中保持不变。

## 8. 失败处理

new PBN 写入前失败时，旧映射保持不变。

new PBN 写入后、owner 更新前失败时，回收 new PBN，old PBN 保持有效。

owner 更新过程中发现校验错误时：

1. 将已经改到 new PBN 的 node entry 回滚为 old PBN。
2. 恢复相关 extent cache。
3. 保持 rht、revmap 和 xatable 指向 old PBN。
4. 回收 new PBN。
5. 返回 `-EAGAIN` 或元数据损坏错误。

rht/revmap/xatable 提交失败时执行同样的 node 回滚。只有所有内存索引和 LFP 都提交成功后才允许 old PBN 的 `SIT -1`。

## 9. 崩溃恢复

共享迁移可能涉及多个 inode，不能把一次普通 node 更新视为跨 inode 事务。崩溃后可能同时发现同一 FP 对应 old PBN 和 new PBN。

rebuild 改为按 FP 汇总所有 LFP 条目：

1. 第一遍收集 `(FP, PBN, owner)`，不因同一 FP 出现多个 PBN 而跳过 owner，也不立即确定 refcount。
2. 对每个 FP 选择一个 SIT-valid canonical PBN；多个候选均有效时选择其中一个，并校验候选数据与 FP。
3. refcount 按该 FP 的全部 owner 数量计算。
4. 将非 canonical owner 的 LFP 修复为 canonical PBN。
5. 非 canonical PBN 不再具有 owner 后，再从 SIT 中释放。
6. 建立 rht、revmap、xatable 和 owner 索引。

这一流程替换当前“遇到同 FP 的非 canonical PBN 后直接跳过”的处理。无法找到有效数据副本或候选内容不一致时，挂载返回元数据损坏错误。

## 10. Debugfs 与统计

`check_invariants` 增加：

- owner_count 与 refcount 是否相等。
- 每个 owner 的 node entry 是否包含对应 PBN 和 FP。
- 一个 FP 是否只有一个运行时 canonical PBN。
- canonical PBN 是否 SIT-valid。
- old PBN 在迁移完成后是否仍有 owner。

`stats` 增加：

```text
gc_singleton_moves
gc_shared_moves
gc_shared_owners_moved
gc_shared_retries
gc_shared_rollbacks
gc_stale_summary_fallbacks
rebuild_multi_pbn_repairs
```

调试输出继续受 `GOGETA_DEBUG_TRACE` 控制。

## 11. 测试设计

测试代码位于 `/home/sean/GogetaFS-DevTests`。

### 11.1 确定性 GC 测试

- 强化 `cases/gc/002_dense_gc_shared.sh`：要求 `gc_shared_moves > 0`，迁移后逐个校验所有 owner 内容。
- 新增跨 inode 共享块迁移：多个文件引用同一 PBN，GC 后 PBN 一致变化，refcount 不变。
- 新增陈旧 summary owner：删除最初写入者，保留其他 owner，再触发 GC。
- 新增单文件多个 LBN 共享同一 PBN的迁移。
- 新增迁移后覆盖、truncate、punch-hole 和 unlink，验证 refcount 逐次减少，最后一次释放执行 SIT 失效。

### 11.2 并发与压力测试

- GC 与相同共享块的覆盖并发。
- GC 与 owner 创建、删除并发。
- 多 inode 共享块和唯一块混合写入。
- 多轮填充、删除、GC 和 invariant 检查。

测试采用固定随机种子，记录 workload 阶段和触发 GC 前后的 debugfs stats。

### 11.3 重挂载与恢复测试

- 共享 GC 完成后正常卸载和重新挂载。
- 在 owner 更新、索引提交和 old SIT 释放附近加入受编译选项控制的故障点。
- failure 分支重挂载后检查 multi-PBN 修复计数、文件内容和 owner/refcount invariant。

### 11.4 Replay + GC

扩展现有 `cases/replay_gc/` 测例，在 trace 前置阶段写入可识别的跨文件共享块。trace 运行和空间压力触发 GC 后，检查这些共享块是否实际发生迁移，并执行重挂载和内容校验。

测试失败的判断来源包括：测试数据不一致、debugfs invariant 非零、预期共享迁移计数为零、内核 WARNING/Oops、重新挂载失败和文件系统转为只读。

## 12. 实施阶段

实现划分为四个可独立提交的阶段：

1. owner 索引、普通 IO 维护和 rebuild，不改变 GC 的 `refcount == 1` 行为。
2. GC owner 发现、共享搬迁、extent cache 更新和失败回滚。
3. multi-PBN rebuild 修复和故障恢复测试。
4. DevTests 的确定性、并发、重挂载和 replay+GC 测例。

每个阶段先提交 GogetaFS 功能修改，再在 GogetaFS-DevTests 中提交对应测试修改。
