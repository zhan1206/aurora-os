# v4.9.0 独立验收记录（2026-11-21）

> 验收人：接手 agent（不采信文档结论，全部命令独立重跑）
> 环境：WSL Ubuntu 24.04 / `x86_64-elf-gcc` / QEMU + KVM / Windows 宿主
> 仓库：`D:\自制操作系统`，`main` @ `f8071a0`

## 结论

**PASS。** v4.9.0 的声明与实现一致：11 项可验证检查全部通过，
3 项未完成能力（16bpp、L8 的编译期 TLS 与 `CLONE_FILES` 等）在
`LIMITATIONS.md` / `docs/evidence/L8-pthread.md` 中如实标注，无夸大。

## 验收方法与结果

### 1. 干净全量构建

```bash
make clean && make -j1 && make iso
```

- `build rc=0`，0 条 error，耗时 34 s，`os.iso` 13,897,728 字节。
- 说明：并行构建（`-j8`）产坏内核的竞态此前已记录，仓库统一用 `-j1`，本次确认仍生效。

### 2. 连续 5 次启动（核心指标）

```bash
for i in 1..5: qemu -m 256M -cdrom os.iso -nographic -accel kvm -cpu max \
                   -serial file:build/acc$i.log -display none
```

| run | verdict `300 executed, 300 recorded, 0 failed` | `M3: 100000` | FAIL | PANIC |
|---|---|---|---|---|
| 1 | ✓ | ✓ | 0 | 0 |
| 2 | ✓ | ✓ | 0 | 0 |
| 3 | ✓ | ✓ | 0 | 0 |
| 4 | ✓ | ✓ | 0 | 0 |
| 5 | ✓ | ✓ | 0 | 0 |

**5/5**，且每次都是**同一份** `os.iso`（不重新构建）。此前"0/3 ~ 1/3"的阻塞已消除。

### 3. 系统调用延迟

```bash
make -j1 MTEST=bench && make iso MTEST=bench
```

```
MSTRESS: bench getpid:                188 cycles/op
MSTRESS: bench pipe+close:          6,612 cycles/op
MSTRESS: bench socketpair dgram:    3,617 cycles/op
MSTRESS: bench socketpair stream:  18,957 cycles/op
```

`getpid` 188 cycles（CHANGELOG 记 186，同一量级）；修复前为 32,045,016 cycles，即 10 ms。
数量级结论成立。

### 4. L8 自研 pthread

```bash
bash scripts/verify_l8_pthread.sh kvm
```

10 项断言全绿，`RESULT: PASS`：4 线程 create/join、计数精确 8000、
TLS 4 线程不串线、**线程退出后 mmap/heap/pipe 完好**、取消在取消点生效、detach 可回收。

### 5. 六个回归脚本

| 脚本 | 结果 |
|---|---|
| `verify_m1_m5.sh` | **PASS**（内核 8 项 + 用户态 8 项，含 M1 3/3 TCP、epoll、unix 500、futex、pipe 500） |
| `verify_m6_fat32.sh` | PASS（200 MiB 写入字节精确 + 断电 fsck + 重启读回） |
| `verify_m7_block.sh` | PASS（virtio-blk + NVMe 读写与重启持久化） |
| `verify_m8_fb24.sh` | PASS（24bpp 真实扫描输出，截图存 `docs/evidence/M8-24bpp-console.png`） |
| `verify_m9_rt_4g.sh` | PASS（0–4 GiB 窗口，`GetTime`/`GetVariable`/`/proc/efi`） |
| `verify_m10_ci.sh 3 kvm` | PASS（3/3 连续绿，verdict 判定与超时语义均正确） |

### 6. 文档与实现一致性

```bash
python3 scripts/doc_check.py
```

`Summary: 21 OK, 0 FAIL, 10 WARN, 1 PENDING` → `RESULT: PASS`。
10 条 WARN 均为**历史行**（明写 `v4.7.11` / `v4.8.0` 的引用），不要求与当前产物一致。

### 6b. UEFI 构建与六个审计脚本（补验）

```bash
make uefi                                              # rc=0
bash scripts/audit_changelog.sh                        # PASS
bash scripts/check_nested_comments.sh                  # PASS
bash scripts/check_header_includes.sh                  # PASS
bash scripts/check_static_vs_header.sh                 # PASS
bash scripts/audit_self_developed.sh                   # PASS
bash scripts/check_eol.sh                              # PASS
```

七项全绿，与交接汇报中"BUILD OK / audit_self_developed PASS (6/6)"一致。

### 6c. 发布状态（风险项）

```
git log --oneline origin/main..main | wc -l   ->  102
git tag --list v4.9.0                         ->  v4.9.0（本地存在）
git ls-remote --tags origin | grep v4.9.0     ->  无（tag 未推送）
```

**全部成果只存在本地仓库**：102 个提交与 `v4.9.0` tag 均未推送。硬件故障会丢失全部内容，
建议在对外发布前先 `git push origin main && git push origin v4.9.0`（属对外操作，需操作者确认）。

### 7. 未完成项的记录核实

| 项 | 记录位置 | 核实 |
|---|---|---|
| 16bpp 端到端 | `LIMITATIONS.md:29`、`docs/evidence/M-SERIES.md:221` | ✓ 明确写"未达成"，并说明 GRUB 2.12 一律回落 24bpp |
| `__thread` / `%fs` TLS | `docs/evidence/L8-pthread.md:49` | ✓ 写明未完成 + 两条改造路径与代价 |
| `CLONE_FILES` 真共享 | `docs/evidence/L8-pthread.md:50` | ✓ 写明 fd 表是内嵌数组、需指针化重构 |
| 线程组信号 / 异步取消 | `L8-pthread.md` 首段 | ✓ 列为未完成 |

## 验收过程中发现的一个**流程**问题（非实现缺陷）

第一次跑 `verify_m1_m5.sh` 出现 7 项 `missing`，而同一份日志末尾又有
`MSTRESS: ALL OK`。追查后确认：当时 `os.iso` 还是上一步 bench 验收留下的
`MTEST=bench` 镜像，`mstress` 被编译成**固定 bench 模式**
（日志首行 `MSTRESS: start mode=bench`），因此忽略了脚本传入的 `all 500 ...`。

恢复默认构建（`make -j1` + `make iso`，无 `MTEST`）后重跑即全绿。
**教训**：用 `MTEST=` 做性能验收后，必须重新做一次默认构建再做功能回归；
两者共用 `os.iso`，混用会得到误导性的 FAIL。

## 仍存在的限制（不影响本次达标，但需在发布说明中保留）

1. **16bpp 端到端**：仅像素层 32 项断言覆盖，无真实 16bpp 扫描输出。
2. **L8 是"部分完成"**：`pthread_create/join/TLS(私有数据)/mutex/延迟取消` 可用，
   但无编译期 `__thread`、无 `CLONE_FILES` 真共享、无线程组信号、无异步取消。
3. **M1 的 in-guest loopback TCP**：仍是已记录的独立限制，验收走宿主 echo 服务。
4. **多核**：调度捷径只在单核启用（`idle_tasks[1] == NULL`），多核仍走原路径。

## 复现命令（供后续审计）

```bash
cd /mnt/d/自制操作系统
git checkout main && git log --oneline -1          # 期望 f8071a0
make clean && make -j1 && make iso
for i in 1 2 3 4 5; do
  timeout 250 qemu-system-x86_64 -m 256M -cdrom os.iso -nographic -no-reboot \
      -accel kvm -cpu max -serial file:build/acc$i.log -display none
  grep -a "All Tests Passed (300 executed, 300 recorded, 0 failed)" build/acc$i.log
done
bash scripts/verify_l8_pthread.sh kvm
bash scripts/verify_m1_m5.sh kvm
bash scripts/verify_m6_fat32.sh kvm && bash scripts/verify_m7_block.sh kvm
bash scripts/verify_m8_fb24.sh && bash scripts/verify_m9_rt_4g.sh
bash scripts/verify_m10_ci.sh 3 kvm
python3 scripts/doc_check.py
```
