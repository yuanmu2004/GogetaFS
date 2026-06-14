# GogetaFS DevTests 测试流程

本文档记录当前 DevTests 的可复刻测试流程。每次测试应优先按本文档执行；如果流程失败，先记录失败点、日志位置和修正后的流程，再继续测试。

## 基础要求

1. 长输出必须重定向到文件。
   编译内核模块、启动虚拟机、QEMU/FEMU 串口输出、完整测试日志都不应直接刷到终端。只有失败、超时或需要定位问题时，才检查对应日志文件。

2. SSH 不通时先异步等待。
   QEMU TCG 启动、cloud-init、sshd 初始化都可能较慢。不要把第一次 SSH 失败直接判定为 guest 失败，应使用 `host/wait_ssh.sh` 或等价循环等待。

3. 当前测试目标是 DevTests。
   `GogetaFS-Tests` 当前只作为已有镜像/配置来源，不在本流程中运行性能测试，也不为它创建单独流程文档。

4. 当前设备模式使用普通模拟 NVMe。
   暂不使用 FEMU no-ssd。DevTests 的本地启动器应使用 QEMU/FEMU 的普通 NVMe 设备，例如 `-device nvme,drive=nvme0,...`。

5. 当前挂载模式使用 LFS。
   guest 中 mkfs 后挂载 GogetaFS/F2FS 时，应传入 `GOGETA_GUEST_MOUNT_OPTS=mode=lfs`。

## 环境位置

主开发仓库：

```bash
/home/sean/codexproj/GogetaFS
```

DevTests 仓库：

```bash
/home/sean/GogetaFS-DevTests
```

本地 FEMU/QEMU 仓库：

```bash
/home/sean/femu
```

## 测试前检查

进入 DevTests：

```bash
cd /home/sean/GogetaFS-DevTests
```

检查配置：

```bash
sed -n '1,80p' config.env
```

关键配置应包含：

```bash
GOGETA_FEMU_SCRIPT=/home/sean/GogetaFS-DevTests/host/run_femu_local.sh
GOGETA_NVME_IMAGE=/tmp/gogeta-devtest-nvme.raw
GOGETA_NVME_SIZE=4G
GOGETA_SEED_IMAGE=/tmp/gogeta-devtest-seed.img
GOGETA_SERIAL_LOG=/home/sean/GogetaFS-DevTests/results/femu.serial.log
GOGETA_SSH_HOST=127.0.0.1
GOGETA_SSH_PORT=10022
GOGETA_SSH_USER=ubuntu
GOGETA_SSH_IDENTITY=/tmp/gogeta-devtest-ssh
GOGETA_GUEST_PARTITION=/dev/nvme0n1
GOGETA_GUEST_MNT=/mnt/gogeta
GOGETA_GUEST_MOUNT_OPTS=mode=lfs
```

检查本地启动器是否走普通模拟 NVMe：

```bash
rg -n -- "-device nvme|-device femu|nossd|GOGETA_GUEST_MOUNT_OPTS" host/run_femu_local.sh config.env guest host lib cases
```

预期：

- 存在 `-device nvme,drive=nvme0,...`
- 不应以 no-ssd 作为当前默认路径
- guest mkfs/mount/remount 路径都应能传递 `GOGETA_GUEST_MOUNT_OPTS=mode=lfs`

## 本地静态检查

这些检查不需要启动 guest，用于确认测试框架没有重新引入已禁止的 oracle 或明显破坏 GC/refcount/SIT 约束。

```bash
cd /home/sean/GogetaFS-DevTests
bash tests/no_stock_fsck.sh
bash tests/gc_refcount_sit_static.sh
bash tests/gc_confirmed_static.sh
```

预期：

- 三条命令退出码均为 0
- 不应依赖 stock `fsck` 作为正确性 oracle

## 启动 VM 并等待 SSH

不要直接读取串口输出。host 侧启动输出由脚本写入：

```bash
/home/sean/GogetaFS-DevTests/results/femu.log
```

串口输出由本地启动器写入：

```bash
/home/sean/GogetaFS-DevTests/results/femu.serial.log
```

启动并等待 SSH：

```bash
cd /home/sean/GogetaFS-DevTests
bash host/femu_up.sh
```

脚本行为：

- 如果已有可用 guest，`ssh_guest true` 成功后直接复用
- 否则后台启动本地 FEMU/QEMU
- QEMU/FEMU host 侧长输出写入 `results/femu.log`
- guest 串口输出写入 `results/femu.serial.log`
- `host/wait_ssh.sh` 循环等待 guest SSH

只有 `host/wait_ssh.sh` 超时后，才检查串口日志：

```bash
tail -n 120 results/femu.serial.log
```

## 运行基础单元测试

完整运行 `unit_ext`：

```bash
cd /home/sean/GogetaFS-DevTests
bash host/run_suite.sh unit_ext > results/unit_ext.host.log 2>&1
```

失败时先查看 host 侧日志：

```bash
tail -n 120 results/unit_ext.host.log
```

如果失败点是 SSH 启动或 guest 启动，再查看：

```bash
tail -n 120 results/femu.log
```

运行结束后，最新 run 目录位于：

```bash
ls -td results/*-unit_ext | head -n 1
```

应重点查看：

```bash
run_dir="$(ls -td results/*-unit_ext | head -n 1)"
sed -n '1,160p' "$run_dir/summary.txt"
sed -n '1,120p' "$run_dir/mount.txt"
tail -n 120 "$run_dir/dmesg.txt"
```

预期：

- case 与 invariant 没有 FAIL
- `mount.txt` 中 `/mnt/gogeta` 对应挂载包含 `mode=lfs`
- `dmesg.txt` 中没有 GogetaFS/F2FS 的 refcount/SIT/revmap 相关错误

## 运行 GC 相关测试

基础高密度 GC：

```bash
cd /home/sean/GogetaFS-DevTests
bash host/run_suite.sh gc > results/gc.host.log 2>&1
```

运行结束后应确认 host 日志中出现：

```bash
rg -n "confirmed GC happened|before:|after:" results/gc.host.log
```

只有出现 `confirmed GC happened` 且 `after` 中的 `gc_calls`、`moved_blocks`、segments 或 blocks 相比 `before` 增长，才能称为“确认触发 GC”的测例。

Replay + GC：

```bash
cd /home/sean/GogetaFS-DevTests
bash host/run_suite.sh replay_gc > results/replay_gc.host.log 2>&1
```

运行结束后同样要确认 replay 阶段和 GC 计数：

```bash
rg -n "replay\\+gc trace slice|multi replay\\+gc slice|confirmed GC happened|before:|after:" results/replay_gc.host.log
```

失败排查顺序：

1. 先看对应 `results/*.host.log`
2. 再看最新 run 目录的 `summary.txt`
3. 再看 `dmesg.txt`、`mount.txt`、debugfs 采集结果
4. 只有启动/SSH 相关失败才看 `results/femu.log`

## 常见失败记录

### QEMU 启动后 SSH 超时且进程消失

现象：

```text
Run directory: ...-unit_ext
Timed out waiting for guest SSH.
```

同时 `results/femu.log` 显示 guest 已经完成 cloud-init，并到达 login prompt 或正在启动 OpenSSH，但 `results/femu.pid` 对应进程已不存在。

判断：

- 这不是 GogetaFS case 失败，因为测试尚未进入 guest 内编译/加载/挂载阶段
- 优先怀疑 QEMU 后台启动方式，而不是 refcount/SIT 逻辑
- 如果启动器使用 `-nographic`，串口会绑定到 stdio；后台/nohup 场景下 stdio EOF 可能导致 QEMU 提前退出

推荐修正：

1. 本地启动器使用 `-display none`
2. 串口显式写入文件，例如 `-serial file:/home/sean/GogetaFS-DevTests/results/femu.serial.log`
3. monitor 不绑定 stdio，例如 `-monitor none`
4. host 脚本的 stdout/stderr 仍可重定向到 `results/femu.log`

2026-06-14 已按上述方式修正 DevTests 本地启动器。

### SSH 认证失败

现象：

- guest 已启动
- 端口转发存在
- `BatchMode=yes` 下 `wait_ssh.sh` 仍持续失败

判断：

- 如果 seed 中写入的是旧 authorized key，而 host 上没有对应私钥，自动 SSH 会失败
- DevTests 当前使用测试专用 key：`GOGETA_SSH_IDENTITY=/tmp/gogeta-devtest-ssh`
- 本地启动器会用该 key 重新生成 cloud-init seed：`GOGETA_SEED_IMAGE=/tmp/gogeta-devtest-seed.img`

### suite 只运行第一个 case

现象：

- `cases/unit_ext` 中存在多个 case
- `summary.txt` 里只出现第一个 case
- runner 退出码可能仍为 0

判断：

- 如果 `run_suite.sh` 用 `while read ... < <(find ...)` 枚举 case，而循环内部调用的 `ssh` 没有禁止读取 stdin，`ssh` 会消耗 case 列表输入流
- 这会制造测试假阳性：第一个 case 通过，但后续 case 根本没有运行

处理：

- `ssh_guest` 必须使用 `ssh -n`
- 修正后重跑完整 suite，并确认 `summary.txt` 中出现全部预期 case

### SSH 等待超时

处理顺序：

1. 不要立即判定 guest 启动失败
2. 确认 `host/wait_ssh.sh` 已完整等待
3. 检查 `results/femu.log` 是否已经出现 login prompt 或 sshd 启动信息
4. 如果 guest 已启动但 SSH 仍失败，检查端口、认证方式、cloud-init seed 和 `GOGETA_SSH_OPTS`

### 端口转发失败

现象：

```text
qemu-system-x86_64: -net user,hostfwd=tcp::10022-:22: Could not set up host forwarding rule
```

处理：

1. 确认没有可复用 guest：`ssh -p 10022 ... ubuntu@127.0.0.1 true`
2. 检查占用：`ss -ltnp | rg ':10022'`
3. 如果端口不可用，在本机 `config.env` 中临时改用另一个端口，例如 `GOGETA_SSH_PORT=10023`
4. 不需要修改 `config.example.env`，除非决定长期更换默认端口

### no-ssd 内存 pin 失败

当前流程不使用 no-ssd。如果误用了 no-ssd，可能看到类似：

```text
Failed to pin the memory backend to the host DRAM
```

处理方式：

1. 回到普通模拟 NVMe 启动器
2. 确认 `host/run_femu_local.sh` 使用 `-device nvme`
3. 暂不把 no-ssd 作为本流程的默认测试路径

### 长输出刷屏

如果发现编译、QEMU 或测试输出直接刷屏，应更新对应命令，把输出重定向到 `results/*.log`，并在本文档中同步修正。

## 本轮状态

截至 2026-06-14 本轮测试，已确认：

- DevTests 当前测试目标是 `mode=lfs`
- 当前设备路径应使用普通模拟 NVMe
- 本地静态检查是进入 guest 测试前的第一层验证
- 初次 `unit_ext` 在进入 guest case 前失败：host 日志为 SSH 等待超时；串口日志显示 guest 已完成 cloud-init；QEMU pid 已不存在
- 已修正 DevTests 本地启动器：使用普通模拟 NVMe、`-display none`、串口写入 `results/femu.serial.log`、测试专用 SSH key/cloud-init seed
- 已修正 DevTests `ssh_guest`：使用 `ssh -n`，避免 SSH 消耗 `run_suite.sh` 的 case 列表输入流
- 静态检查通过：
  - `bash tests/no_stock_fsck.sh`
  - `bash tests/gc_refcount_sit_static.sh`
  - `bash tests/gc_confirmed_static.sh`
- guest 内 `unit_ext` 通过，结果目录：`/home/sean/GogetaFS-DevTests/results/20260614-192536-unit_ext`
  - 5 个 case 全部 PASS
  - 每个 case 后的 `check_dmesg.sh`、`check_mount_rw.sh`、`check_gogeta_debugfs.sh` 全部 PASS
  - mount 结果包含 `mode=lfs`
  - dmesg 中出现两条 `F2FS-fs (nvme0n1): refcount is 0`，来源为 GogetaFS `check_hint()` 的 `f2fs_warn()`，未触发 invariant 失败
- guest 内 `unit` 通过，结果目录：`/home/sean/GogetaFS-DevTests/results/20260614-193103-unit`
  - 4 个 case 全部 PASS
  - 每个 case 后的三个默认 invariant 全部 PASS
  - mount 结果包含 `mode=lfs`
  - dmesg 未匹配到 refcount/SIT/revmap/BUG/ERROR 相关异常
- guest 内 `gc` 通过，结果目录：`/home/sean/GogetaFS-DevTests/results/20260614-204750-gc`
  - `001_dense_gc_singleton.sh` PASS，并确认 GC 发生：`gc_calls 0 -> 2`，`moved_blocks 0 -> 266`
  - `002_dense_gc_shared.sh` PASS，并确认 GC 发生：`gc_calls 0 -> 2`，`moved_blocks 0 -> 99`
  - 每个 case 后的三个默认 invariant 全部 PASS
  - mount 结果包含 `mode=lfs`
  - dmesg 未匹配到 refcount/SIT/revmap/BUG/ERROR 相关异常
- guest 内 `replay_gc` 通过，结果目录：`/home/sean/GogetaFS-DevTests/results/20260614-210709-replay_gc`
  - 已补齐 `tools/replay`
  - `001_replay_then_gc.sh` PASS，使用 `homes-5000.hitsztrace` 5000 行切片，并确认 GC 发生：`gc_calls 0 -> 25`，`moved_blocks 0 -> 3000`
  - `002_multi_trace_replay_gc.sh` PASS，依次使用 `homes-1000.hitsztrace`、`webmail-1000.blkparse`、`cheetah-1000.blkparse`
  - multi-trace 中三段 replay 后均确认 GC 发生：
    - homes: `gc_calls 0 -> 1`，`moved_blocks 0 -> 24`
    - webmail: `gc_calls 3 -> 20`，`moved_blocks 213 -> 2766`
    - cheetah: `gc_calls 22 -> 39`，`moved_blocks 3264 -> 7525`
  - 每个 case 后的三个默认 invariant 全部 PASS
  - mount 结果包含 `mode=lfs`
  - dmesg 未匹配到 refcount/SIT/revmap/BUG/ERROR 相关异常
- guest 内扩大到 20000 行切片后，完整 `replay_gc` 可复现失败，结果目录：
  - `/home/sean/GogetaFS-DevTests/results/20260614-221036-replay_gc`
  - `/home/sean/GogetaFS-DevTests/results/20260614-222555-replay_gc`
  - host 日志分别为：
    - `/home/sean/GogetaFS-DevTests/results/replay_gc_20k.host.log`
    - `/home/sean/GogetaFS-DevTests/results/replay_gc_20k_rerun.host.log`
  - `001_replay_then_gc.sh` 的 `homes-20000.hitsztrace` 均 PASS，并确认 GC 发生
  - 失败点均在 `002_multi_trace_replay_gc.sh` 中，先完成 `homes-20000.hitsztrace` 后，在 `webmail-20000.blkparse` replay 写入阶段失败
  - 用户态错误为 `pwrite: Structure needs cleaning`
  - dmesg 中稳定出现 `F2FS-fs (nvme0n1): Inconsistent error blkaddr:528387, sit bitmap:0`
  - 失败后 `check_gogeta_debugfs.sh` 仍 PASS，例如 `rht_entries=25429`、`revmap_entries=25429`、`checked_sit_valid=50858`、`errors=0`
  - 这说明当前 Gogeta debugfs invariant 没有覆盖该类 F2FS SIT bitmap 不一致，后续分析不能只依赖 Gogeta invariant
- 隔离验证：
  - 只跑 `webmail-20000.blkparse` 的 `replay_gc` 通过，结果目录：`/home/sean/GogetaFS-DevTests/results/20260614-221621-replay_gc`
  - 只跑 `002_multi_trace_replay_gc.sh`，且列表为 `homes-20000.hitsztrace` 后接 `webmail-20000.blkparse`，通过，结果目录：`/home/sean/GogetaFS-DevTests/results/20260614-222116-replay_gc`
  - 因此失败更像依赖完整 suite 中前置 `001_replay_then_gc.sh` 的 GC/清理/重挂载后的磁盘布局或 SIT 状态，而不是 `webmail-20000` 单独即可触发
- 2026-06-15 为 debug replay 增加源码和失败上下文日志后，复跑 20000 行完整 `replay_gc`：
  - host 编译出的 `tools/replay` 在 Ubuntu 20.04 guest 中因 glibc 版本不匹配无法运行，错误为 `GLIBC_2.38`/`GLIBC_2.34` not found
  - 已修正 DevTests 测试流：`host/run_suite.sh` 在 `sync_repo.sh` 后执行 `make -B -C "$GOGETA_GUEST_TESTS/tools" replay`，保证 replay 二进制在 guest 内强制重建
  - 有效复跑结果目录：`/home/sean/GogetaFS-DevTests/results/20260615-004804-replay_gc`
  - host 日志：`/home/sean/GogetaFS-DevTests/results/replay_gc_20k_debug_forced.host.log`
  - `001_replay_then_gc.sh` PASS，并确认 GC 发生：`gc_calls 0 -> 27`，`moved_blocks 0 -> 3719`
  - `002_multi_trace_replay_gc.sh` 在第二段 `webmail-20000.blkparse` 失败，replay 失败点为原始 trace 第 758 行：`lba=56`，`offset=28672`，`bytes=4096`，`md5_prefix=f7e83a4d4fe0a40a`
  - 内核定位日志显示最终 `pwrite64` 报错时，`f2fs_map_blocks()` 中的失效映射为：`ino=4`，`lblk=7`，`blkaddr=528387`，`segno=1013`，`off=3`，`nid=4`，`ofs_in_node=7`，`owned=0`
  - dmesg 还出现一次 writeback 路径的 `blkaddr=20931, sit bitmap:0`
  - 失败后 Gogeta debugfs invariant 仍 PASS：`rht_entries=27143`，`revmap_entries=27143`，`checked_sit_valid=54286`，`errors=0`
  - 本轮 dmesg 中没有 `gc_move_*` 或 `gc_commit_*` 日志，说明这个失效映射在最终报错时不属于当前 Gogeta revmap/rht 管理块，下一步应追踪 inode/node 映射何时保留了已被 SIT 清除的 blocknr

guest 内完整 `unit_ext`、`gc`、`replay_gc` 的最新结果应以每轮测试生成的 `results/*` 目录为准。
