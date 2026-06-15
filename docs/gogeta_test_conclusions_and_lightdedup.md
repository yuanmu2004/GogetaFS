# GogetaFS 测试结论与 LightDedup 对照分析

本文记录当前 GogetaFS 开发测试阶段的已验证结论，并对 `LightDedup`
分支进行静态对照分析。当前对照对象只包含 LightDedup，不讨论
SmartDedup 和 HFDedup。

## 1. 当前测试环境

本轮测试目标是验证 GogetaFS 在本地 FEMU/x86 环境中能编译、启动、挂载、
运行基础功能测试、压力测试、GC 测试和 trace replay 测试。

已验证配置如下：

- FEMU 在本机运行，guest 通过 SSH 执行测试。
- QEMU 串口输出重定向到日志文件，测试过程不直接读取串口。
- SSH 连接不上时异步等待，避免把 guest 启动慢误判为失败。
- 不使用 RISC-V 配置，全部实验在 x86 平台进行。
- 本轮完整测试使用模拟 NVMe，不使用 no-ssd 模式。
- `GOGETA_NVME_SIZE=128G`
- `GOGETA_FEMU_MEMORY=8G`
- `GOGETA_GUEST_MOUNT_OPTS=mode=lfs`
- guest 内确认 `nvme0n1` 大小为 `137438953472` bytes。
- guest 内存约 7.8 GiB。

## 2. 当前总体结论

当前 GogetaFS 在 128GB FEMU 设备上已经完成一轮完整测试。基础单元测试、
扩展单元测试、重新挂载元数据重建测试、压力测试、GC 测试、切片 replay
测试、replay+GC 测试和一个完整真实 trace replay 均通过。

本轮结果说明：

- 当前 refcount/revmap/SIT 在已覆盖的普通写入、共享覆盖、truncate、
  remount rebuild、密集写入、GC、replay 场景下没有被 debugfs invariant
  检查出错误。
- 当前实现可以在 128GB FEMU 设备上承载完整 trace replay。
- 当前 replay 工具在完整 trace 下内存占用较高，测试过程中 SSH 可能因
  guest 负载过高而短暂超时，但最终测试完成。
- 当前 rebuild 会打印大量 `skip non-canonical` 日志，这是可解释的现象，
  但日志等级偏高，后续建议改为 debug 开关控制。

## 3. 已修复问题

当前 GogetaFS 仓库中已经提交过以下与本轮测试直接相关的修复：

- `dfd474e Fix Gogeta rebuild compile errors`
  - 为 `gogeta.c` 补充 `node.h`。
  - 调整 `gogeta_init_entry()` 的声明/定义顺序。
  - 移除 rebuild 路径中的未使用局部变量。
  - 修复 `gogeta_init_entry` 隐式声明、`ofs_of_node`/`nid_of_node`/
    `struct node_info` 缺失等编译问题。

- `6fe11d2 Tolerate non-canonical Gogeta blocks during rebuild`
  - rebuild 时遇到相同 fp 但不同 PBA 的非 canonical 副本，不再直接返回
    `-EFSCORRUPTED`。
  - 当前策略是跳过这些非 canonical 副本，只重建 canonical fp->p 关系。

测试仓库 GogetaFS-DevTests 中也有对应修复：

- `a0e45e4 Unmount GogetaFS before reloading module`
  - 在重新加载模块前先卸载 GogetaFS。
  - 修复重复运行 suite 时出现的
    `insmod ... f2fs.ko: File exists`。

- `0ea8c01 Document verified 128G FEMU test flow`
  - 记录 128GB FEMU 测试流程。

## 4. 关键测试输出

以下是本轮测试中的关键输出摘要。

### 4.1 基础单元测试

`suite-unit-128g-rerun.log`：

```text
001_new_fp2p.sh PASS
002_incr_fp2p_same_content.sh PASS
003_decr_shared_survivor.sh PASS
004_decr_last_owner.sh PASS
OK gogetafs invariants
errors=0
```

说明：基础 refcount 增减路径通过。包括新 fp 建立、相同内容增加引用、
共享 survivor 的引用减少、最后 owner 释放等场景。

### 4.2 扩展单元测试

`suite-unit_ext-128g-rebuildfix.log`：

```text
001_shared_overwrite.sh PASS
002_multi_owner_decrement.sh PASS
003_partial_truncate_multiblock.sh PASS
004_midblock_overwrite.sh PASS
005_remount_persistence.sh PASS
OK gogetafs invariants
errors=0
```

说明：共享覆盖、多 owner decrement、部分 truncate、多块文件中间块覆盖、
重新挂载持久性均通过。

### 4.3 重新挂载元数据重建测试

`suite-remount_rebuild-128g-full.log`：

```text
001_runtime_metadata_rebuild.sh PASS
OK gogetafs invariants
END remount_rebuild rc=0
```

说明：模块重载/重新挂载后，当前 runtime metadata rebuild 可以恢复
测试所需的 rht/revmap 状态。

### 4.4 压力测试

`suite-stress-128g-full.log`：

```text
001_seeded_small_ops.sh PASS
OK gogetafs invariants
END stress rc=0
```

说明：带固定随机种子的混合小操作压力测试通过。

### 4.5 GC 测试

`suite-gc-128g-full.log`：

```text
001_dense_gc_singleton.sh PASS
002_dense_gc_shared.sh PASS
OK gogetafs invariants
errors=0
END gc rc=0
```

观测到的 GC 数据包括：

```text
gc_calls=2 moved_blocks=266 segments=2 blocks=266
```

说明：单 owner 和 shared 场景下都确认触发 GC，且 invariant 未报错。

### 4.6 切片 replay 测试

`suite-replay-128g-full.log`：

```text
Replay time: 7073.59 ms, Size: 390 MiB, Bandwidth: 55.13 MiB/s
001_realworld_slice_smoke.sh PASS
OK gogetafs invariants
errors=0
END replay rc=0
```

说明：100k homes trace 切片 replay 可以完成，replay 后 invariant 正常。

### 4.7 replay + GC 测试

`suite-replay_gc-128g-full.log`：

```text
001_replay_then_gc.sh PASS
Replay time: 367.45 ms, Size: 19 MiB, Bandwidth: 51.71 MiB/s
OK gogetafs invariants
```

多 trace 场景：

```text
Replay time: 70.73 ms, Size: 3 MiB, Bandwidth: 42.42 MiB/s
Replay time: 83.85 ms, Size: 3 MiB, Bandwidth: 35.78 MiB/s
Replay time: 53.58 ms, Size: 3 MiB, Bandwidth: 55.99 MiB/s
002_multi_trace_replay_gc.sh PASS
OK gogetafs invariants
errors=0
END replay_gc rc=0
```

replay+GC 场景中观测到：

```text
gc_calls=19 moved_blocks=1381 segments=19 blocks=1381
```

说明：replay 后触发 GC 的路径已经被覆盖，且 invariant 未发现
refcount/revmap/SIT 错误。

### 4.8 完整 trace replay

使用 trace：

```text
webmail+online.cs.fiu.edu-110108-113008.1-21.blkparse
```

trace 类型和规模：

```text
mode=fiu
records=14294158
```

replay 输出：

```text
Start parsing trace file...
Start building per thread param...
    worker 0: 14294158 traces
    assign traces to worker 0...
Start worker...
Done!
Replay time: 732921.69 ms, Size: 55836 MiB, Bandwidth: 76.18 MiB/s
```

最终 invariant：

```text
OK gogetafs invariants
rht_entries=216538
revmap_entries=216538
checked_sit_valid=433076
errors=0
```

测试过程观测：

- replay 进程 RSS 约 5.3 GiB。
- replay 进程 CPU 约 97% 到 99%。
- guest 内存配置 8 GiB。
- 高负载期间 SSH 偶发超时，但 replay 最终完成。
- 中途按 `/proc/<pid>/io` 粗略估算，部分阶段写入速度约 22 MiB/s。
- replay 工具最终报告带宽为 76.18 MiB/s。

## 5. 当前仍需注意的问题

### 5.1 rebuild 日志过多

当前 rebuild 对非 canonical Gogeta blocks 会打印大量类似日志：

```text
GogetaFS rebuild: skip non-canonical ...
```

这不是本轮测试中的正确性失败。它表示 rebuild 发现了相同 fp 对应多个 PBA
的历史副本，并选择保留 canonical fp->p，跳过非 canonical 副本。

但这类日志在完整 trace 后数量较多，建议后续改为 debug-only，避免污染
dmesg 和串口日志。

### 5.2 完整 trace replay 内存占用较高

当前 replay 工具会一次性解析并分配 trace 参数。完整 1429 万条记录时，
RSS 约 5.3 GiB。对于小内存 guest，这可能导致 SSH 卡顿、测试时间变长，
甚至触发 OOM 风险。

后续如果继续扩大 trace 覆盖，建议支持分块 replay 或流式 replay。

### 5.3 当前 invariant 证明的是“已覆盖路径”

本轮测试通过不能证明所有并发路径都没有问题。它证明的是：

- 当前设计在已有单元、压力、GC、replay 和完整 trace 场景下没有暴露
  refcount/revmap/SIT 不一致。
- debugfs invariant 作为测试 oracle 已经能捕获一类核心元数据错误。

仍需通过更高并发、更复杂崩溃恢复、更极端 GC 和长时间 soak 测试扩大覆盖面。

## 6. LightDedup 的元数据组织

以下分析来自对 `origin/lightdedup` 的静态代码阅读。没有在本轮实际运行
LightDedup。

LightDedup 和当前 GogetaFS 的核心差异是：LightDedup 并没有把 fp 持久化到
F2FS node entry 中。

在 LightDedup 中：

- `struct f2fs_entry` 只有 `__le32 blocknr`。
- `struct f2fs_extent` 仍然只有 `fofs`、`blk`、`len`。
- fp 信息主要存在于运行时 RHT，以及一个外部 fp store 文件。

LightDedup 的 fp store 相关结构：

```c
struct fp_entry {
	struct gogeta_fp fp;
	u64 blocknr;
	u64 refcount;
	u8 padding[8];
} __packed;
```

`sizeof(struct fp_entry) == 32`，fp 通过 hash 计算出 `f_ofs`，然后以 32B
slot 的方式写入 fp store。

LightDedup 的 `struct gogeta_meta` 包含：

- runtime RHT。
- runtime revmap。
- `map_blocknr_to_pentry`。
- `struct file *fp_store`。

`fp_store` 通过固定路径打开：

```text
/mnt/nvme0n1/smartmeta
```

这说明 LightDedup 的持久化思路和当前 GogetaFS 不同：

- 当前 GogetaFS 倾向于从 F2FS node entry 中的 fp 重建 runtime metadata。
- LightDedup 依赖额外的 fp store 文件保存 fp->p/refcount 信息。

因此，当前 GogetaFS 的 rebuild 经验不能直接套用到 LightDedup。

## 7. Gogeta 问题在 LightDedup 中的对照

本节的对照口径需要特别说明：LightDedup 不应直接和已经补齐
refcount decrement、GC 专用路径、runtime rebuild/debugfs invariant 的当前
GogetaFS main 进行“完成度”比较。更合理的比较对象，是 GogetaFS 更早期的
main 状态：当时同样还没有实现完整 refcount 增减、没有专门处理 GC，也没有
runtime metadata rebuild。

因此，下文提到 LightDedup 中缺少某些路径，并不是说这些问题只属于
LightDedup；它们更像是去重文件系统从“只做写入去重”演进到“完整生命周期
元数据一致性”时必然要补的工程阶段。LightDedup 的价值在于提供另一套不同的
元数据组织方式，而不是作为当前 GogetaFS 实现细节的直接镜像。

### 7.1 remount rebuild 问题

当前 GogetaFS 遇到的问题：

- runtime RHT/revmap 在重新挂载后丢失。
- 需要从持久化 node entry 中的 fp 和 blocknr 重建。
- rebuild 中需要处理相同 fp 对应多个 PBA 的非 canonical 历史副本。

LightDedup 中的情况：

- LightDedup 的 node entry 不保存 fp，因此不能按当前 GogetaFS 的方式从
  node entry 重建 fp->p。
- LightDedup 设计上更依赖 `/mnt/nvme0n1/smartmeta` 这个 fp store。
- 静态代码中没有看到等价的 `gogeta_rebuild_meta` 路径。

结论：

LightDedup 的 remount 问题不是“照搬 Gogeta rebuild”即可解决。它需要先
明确 fp store 的生命周期、挂载顺序、一致性和恢复策略。否则 remount 后
runtime RHT/revmap 与 fp store 是否一致无法直接验证。这个问题也对应
GogetaFS 早期 main 的状态：早期 main 没有 rebuild，因此重新挂载后 runtime
metadata 的恢复语义也没有被系统性定义。

### 7.2 非 canonical block 问题

当前 GogetaFS 遇到的问题：

- 同一个 fp 可能在历史写入、GC 或 collision/noncanonical 场景中对应多个
  PBA。
- rebuild 如果把这个现象视为 corruption，会误报。
- 当前策略是只保留 canonical fp->p，跳过非 canonical 副本。

LightDedup 中的情况：

- LightDedup 也存在相同 fp 产生非 canonical 数据块的可能。
- 但由于 node entry 不保存 fp，LightDedup 不会在 remount rebuild 中按
  node 扫描时发现这个问题。
- 这更像是“问题被隐藏”，而不是“问题不存在”。

结论：

LightDedup 需要用自己的 oracle 检查 fp store、runtime RHT、revmap 和
真实数据内容之间的一致性。不能因为没有 rebuild 报错，就认为非 canonical
问题已被解决。

### 7.3 hint 命中路径

当前 GogetaFS 曾经遇到过 hint 命中路径没有正确保留 fingerprint/目标块的
问题，后续已经修复。

LightDedup 中的 `check_hint()` 命中后主要行为是：

```c
fio->last_accessed = speculative_pentry;
return 1;
```

静态阅读没有看到它同步设置：

- `fio->new_blkaddr`
- `fio->duplicated`
- `dn->fp`

结论：

LightDedup 的 hint 命中路径看起来仍然存在风险。它可能只更新了
`last_accessed`，但没有真正把本次 IO 重定向到 dedup 目标 PBA。这个问题
和当前 GogetaFS 已修复的问题相似，但需要基于 LightDedup 的实际写入路径
单独验证。

### 7.4 refcount decrement 问题

当前 GogetaFS 的设计目标：

- 新内容写入时建立 fp->p，refcount 为 1。
- 相同内容 dedup 时增加 refcount。
- 覆盖、truncate、unlink 或最后 owner 消失时减少旧 block refcount。
- refcount 到 0 后释放对应关系，并与 SIT 状态保持一致。

LightDedup 中的情况：

- 静态代码中能看到 `new_fp2p()` 和 `incr_fp2p()`。
- 没有看到等价的 `gogeta_release_old_block()` 或系统性的 decrement 路径。
- F2FS 原生路径仍然会更新 SIT，把旧物理块 invalid 掉。
- 但 LightDedup 的 runtime/refcount/fp_store 未必同步 decrement。

结论：

LightDedup 和早期 GogetaFS main 一样，更接近“只完成增量建表/命中增加”的
阶段，还没有进入完整生命周期的 decrement 设计。它因此不会暴露当前
GogetaFS 后来遇到的某些“错误 decrement 导致 refcount/SIT 双重不一致”
问题，但这不是因为设计已经解决了 decrement，而是因为 decrement 语义尚未
完整落地。对应风险会表现为 refcount 可能泄漏、长期偏大，或 fp store 中
的引用关系逐渐偏离真实文件生命周期。

### 7.5 fp store 更新问题

LightDedup 的 `new_fp2p()` 会把 `fp_entry` 写到 fp store 对应 slot。

但静态阅读发现 `incr_fp2p()` 中 `kernel_read()` 被注释，随后对局部 buffer
中的 `refcount` 做加一并写回。这意味着它可能在未读取旧 slot 内容的情况下
更新 refcount。

结论：

如果该代码路径确实被使用，LightDedup 的 fp store refcount 更新存在明显
风险。它可能不是一个可靠的持久化 refcount oracle。

### 7.6 GC 问题

当前 GogetaFS 遇到的问题：

- GC 搬迁的语义应是“同一个逻辑内容从 old PBA 移到 new PBA”。
- 如果直接走普通用户写入路径，可能误触发 dedup/refcount 增减。
- 因此当前 GogetaFS 引入了专门的 Gogeta GC move 路径，目标是把 GC 搬迁
  和用户重写区分开。

LightDedup 中的情况：

- 静态代码中没有看到专门的 Gogeta GC move 路径。
- `move_data_page()` 基本沿用 F2FS 原生路径。
- 对 regular file，GC 写回可能继续进入普通 dedup 写路径。
- 另一些 direct block move 路径可能只更新 blocknr/SIT，不更新 Gogeta
  fp store/RHT/revmap。

结论：

LightDedup 的 GC 风险和当前 GogetaFS 不完全相同：

- 当前 GogetaFS 的风险主要是 GC 被误当成用户重写，导致 refcount/SIT
  增减时机错误。
- LightDedup 和早期 GogetaFS main 一样，还没有把 GC 搬迁纳入去重元数据
  生命周期管理。它较不容易表现为“错误释放”，但更容易表现为 fp store/
  refcount 膨胀、runtime revmap 陈旧、fp->p 指向旧 PBA 或和 node blocknr
  不一致。

### 7.7 debugfs invariant

当前 GogetaFS 已经有 debugfs invariant endpoint，用作测试 oracle。

LightDedup 中没有看到等价的 Gogeta invariant endpoint。

结论：

不能直接把当前 GogetaFS 的测试 oracle 搬到 LightDedup 上。LightDedup 需要
自己的检查接口，至少应该覆盖：

- fp store 中 `fp -> blocknr/refcount` 的 slot 内容。
- runtime RHT 中的 `fp -> blocknr/refcount`。
- runtime revmap 中的 `blocknr -> fp`。
- F2FS node 中的 `lbn -> blocknr`。
- 目标 blocknr 的真实数据 hash 是否等于 fp。

### 7.8 测试框架问题

当前 GogetaFS 测试中遇到的 guest 启动等待、串口日志重定向、SSH 高负载
超时、模块重复加载等问题，本质上属于测试框架问题，不属于某个分支特有的
文件系统语义问题。

这些经验可以复用到 LightDedup：

- 串口输出写日志。
- SSH 异步等待。
- 测试前确认模块加载状态。
- 重新加载模块前先卸载文件系统。
- 大 trace replay 时监控内存和 IO。

但元数据正确性 oracle 不能直接复用。

## 8. LightDedup 后续测试建议

如果后续要把 LightDedup 作为对比对象，建议先不要直接运行当前 GogetaFS 的
全部 invariant 测试，而是先建立 LightDedup 专用测试 oracle。

建议顺序如下：

1. 编译 LightDedup，确认它能在当前 x86/FEMU 环境中加载和挂载。
2. 明确 `/mnt/nvme0n1/smartmeta` 的创建、挂载和清理流程。
3. 写一个最小 fp store dump 工具，能读取 32B fp slot。
4. 写最小 dedup 测试：两个相同内容文件写入后，检查是否共享同一 PBA。
5. 写 hint 命中测试：构造 hint 命中场景，检查 `fio->new_blkaddr` 语义是否
   真的生效。
6. 写 overwrite/truncate/delete 测试：观察 fp store refcount 是否减少。
7. 写 remount 测试：重新挂载后检查 fp store、runtime RHT/revmap 和文件
   内容是否一致。
8. 写 GC 测试：触发 GC 后检查 node blocknr、fp store blocknr、runtime
   revmap 和真实数据 hash 是否仍然一致。

LightDedup 的核心风险不是“当前 GogetaFS 的 bug 在另一个分支重复出现”，也
不是“LightDedup 天然比当前 GogetaFS 更差”。更准确地说，它停留在与
GogetaFS 早期 main 类似的工程阶段，但采用了不同的元数据组织方式：

- 它没有在 node entry 中持久化 fp。
- 它依赖外部 fp store。
- 它尚未补齐清晰的 rebuild/invariant 路径。
- 它尚未补齐完整的 refcount decrement 和 GC 元数据同步。

因此，对 LightDedup 的比较应以“不同元数据设计下的一致性模型”为主，而不是
以当前 GogetaFS 的实现路径为模板。
