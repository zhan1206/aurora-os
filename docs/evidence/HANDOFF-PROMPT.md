# 交接提示词：AuroraOS「M3/M4 + 系统调用延迟」收尾

> **用法**：把本文件从「任务」一节起到结尾整段复制给接手 agent。
> 仓库根目录：`D:\自制操作系统`（WSL 下 `/mnt/d/自制操作系统`）。

---

## 你的任务（一句话）

在 `wip-m-series` 分支上把「10 万次 `socketpair+close` 压力测试」修到稳定通过，
然后合并到 `main`、更新文档、跑完全部回归。**在此之前不要合并、不要发布。**

---

## 1. 项目与环境

- **AuroraOS**：100% 自研 x86_64 操作系统内核（Multiboot2 + UEFI），C + GNU as，无 Linux 依赖。
- **构建**：WSL Ubuntu 24.04，交叉工具链 `x86_64-elf-gcc`，QEMU 跑 KVM。
- **构建命令（必须严格照此）**：

  ```bash
  cd /mnt/d/自制操作系统
  make clean && make -j1 && make iso
  ```

  ⚠️ **不要用 `make -j8`**：同一份源码并行构建产出的 `kernel.elf` 会在启动早期 panic，
  串行构建正常。六个 `scripts/verify_m*.sh` 已经被改成 `-j1`，别改回去。

- **运行（验收用，串口写文件，无背压）**：

  ```bash
  timeout 300 qemu-system-x86_64 -m 256M -cdrom os.iso -nographic -no-reboot \
      -accel kvm -cpu max -serial file:build/run.log -display none
  grep -a "All Tests Passed" build/run.log
  ```

  ⚠️ 不要用 `-serial stdio` 或 pty/TCP 交互通道做验收：framebuffer 控制台的输出量
  会把它们堵死（`scripts/interactive_shell_test.py` 里已记录这一点）。

---

## 2. 仓库现状（接手时的事实）

| 项 | 值 |
|---|---|
| 当前分支 | `wip-m-series`（HEAD `3197e3d`） |
| `main` | `bd15638`，**代码与 `1d851cd` 完全一致（0 差异）**，可构建可启动 |
| `main` 的验收 | `make clean && make -j1 && make iso` + 400s 启动 → **300/300 全过**（`build/MAIN2.log`） |
| 分支提交数 | 9 个（`git log --oneline 1d851cd..wip-m-series`） |

分支里已有的成果（都实测过，不是声称）：

| 数据 | 值 | 日志 |
|---|---|---|
| `getpid` | 32,045,016 → **186 cycles**（10 ms → 70 ns，×172,000） | `build/bz.log` |
| `pipe()+close()×2` | 96,165,914 → **3,832 cycles** | 同上 |
| `socketpair` dgram / stream | 96,153,442 → **2,623** / 96,311,570 → **20,283** | 同上 |
| M3 用户态 10 万次 | `100000/100000 socketpair+close cycles` | `build/m3f.log` |
| M4 双线程 futex | `20000 round-trips, 0 timeout fallbacks, turn=40000` | `build/m4f.log` |
| 300 项自检（单次） | 全过 | `build/h3s.log` |

**已有能力**：`sys_clone()` 最小 `CLONE_VM|CLONE_THREAD`（共享 cr3、clone 传入新栈、不复制 VMA）、
用户态 pthread 形态封装、`schedule()` 不再把 CPU 让给 idle（单核）、panic 串口忙等有界、
`#PF` 原始现场输出。

---

## 3. 唯一阻塞问题

**现象**：在默认参数（`stress` 缺省 = 100000）下，同一镜像连续启动 **0/3 ~ 1/3** 能跑完 300 项；
崩点在自检的不同位置，串口最后是一串 `N <16位十六进制>`（页表/重定位 dump），没有 panic 文本。

**已经收敛到的结论（重要，别重做）**：

```
stress=16      （cmdline stress=1 会被钳到最小 16）-> 3/3 稳定，300 项全过
stress=10000                                        -> 300 项全过
stress=100000                                       -> 0/3 ~ 1/3
stress_mode=1  （单对象 create+close，10 万次）      -> 298 PASS 后挂
```

1. **唯一诱因是 M3 的 10 万次 `socketpair+close` 压力循环**（约 30 万次系统调用）。
   `stress=16` 稳定、`stress=100000` 不稳定，除此之外没别的触发器。
2. **不是 `unix_link_pair`、也不是双 close**：`stress_mode=1`（只创建+关闭**一个** socket）
   同样在 10 万次后挂。
3. 因此嫌疑面已缩小到**两个函数**：`unix_socket_create()` 与 `unix_close()`（`kernel/net/unix.c`）。
   单次创建会 `kmalloc(UNIX_BUF_SIZE)`（**64 KiB = order-4**）+ `memset` 清零；
   `unix_close()` → `unix_sock_put()` → `unix_socket_flush_queues()` 里 `kfree(sk->buf)` 是**有**的
   （`kernel/net/unix.c:834`），所以不是简单漏 free。
   **首要怀疑：order-4（64 KiB）块的高频分配/释放把 buddy 分配器逼出了边界**
   （合并/分裂、`page_ref` 计数、或 `slab_get_stats` 的统计路径）。
4. 调度修复**不是**触发器：它只是把这条循环从"50 分钟"提速到"几秒"，让一个既有缺陷第一次跑到底。

**已排除（不要重复排查）**：
- `exec_elf()` 的 1.5 KiB 栈数组（已回退；内核栈只有 32 KiB）；
- `task_struct` 中间插字段（已改到末尾，`arch/x86_64/*.S` 有硬编码偏移）；
- `make -j8`（改 `-j1` 后仍出现）；
- `get_cpu_count()` 早调用（改用 `idle_tasks[1] == NULL` 判断单核）；
- `strcmp` 的 8 字节快路径（已删，改成逐字节；有 `memcmp==0` 而 `strcmp==1` 的实证）；
- GCC 内建替换内核字符串函数（已加 `-fno-builtin`）；
- selftest 里 `strcmp(用户页, 字面量)` 的常量折叠（已改成显式逐字节循环）；
- `test_swap()` 顺序（已前移到压力测试之前）。

---

## 4. 下一步怎么查（建议顺序）

1. **把 64 KiB 降成 4 KiB 验证**：临时把 `UNIX_BUF_SIZE` 改为 `PAGE_SIZE`，跑 `stress=100000`。
   - 若稳定 → 确认是 order-4 高频分配问题，去审计 `kernel/mem.c` 的 buddy 分裂/合并与
     `free_pages()` 的 `PAGE_FLAG_MERGED` 处理；
   - 若仍挂 → 转 2。
2. **拆分配与释放**：在 `stress_mode=1` 的基础上加"只创建不关闭"（限制在 2000 轮内，
   避免 OOM）与"只关闭预先批量创建的对象"，看是 `kmalloc` 侧还是 `kfree` 侧失衡。
3. **复用现成诊断**（都在分支里，直接用）：
   - `#PF` 现场：`kernel/pagetable.c` 的 `pf_raw_report()` 会用**字符常量 + 局部变量**
     直接写 COM1，输出 `[PF] CR2=… IP=… ERR=…`（不受 console/.rodata 损坏影响，前 40 条）；
     `IP` 减去串口里的 `slide=0x…` 就是链接地址，可直接 `addr2line -f -e build/kernel.elf`。
   - 进度：`kernel/net/unix.c` 每 5000 轮打印 `m3: N/100000`，崩溃时能知道停在第几轮。
   - 内存：`slab_get_stats(size_t *total_alloc, size_t *total_free)`（`kernel/mem.c:1545`）。
4. 找到修复后，**必须重跑第 5 节的达标验证**。

---

## 5. 达标标准（硬性，逐条可验证）

在 `wip-m-series` 上：

```bash
cd /mnt/d/自制操作系统
git checkout wip-m-series
make clean && make -j1 && make iso

# 连续 5 次，要求 5/5
for i in 1 2 3 4 5; do
  rm -f build/acc$i.log
  timeout 300 qemu-system-x86_64 -m 256M -cdrom os.iso -nographic -no-reboot \
      -accel kvm -cpu max -serial file:build/acc$i.log -display none
  grep -a "All Tests Passed (300 executed, 300 recorded, 0 failed)" build/acc$i.log
done
```

| # | 条件 | 判定 |
|---|---|---|
| 1 | 上述循环 **5/5** 都能 grep 到 `All Tests Passed (300 executed, 300 recorded, 0 failed)` | 必须 |
| 2 | 每次日志里都有 `[PASS] M3: 100000 AF_UNIX socketpair create/close cycles` | 必须 |
| 3 | 每次都有 `[PASS] M4: futex-threads` 相关行（`MSTRESS: futex-threads OK … 0 timeout fallbacks`） | 必须 |
| 4 | 日志中不出现 `[FAIL]`、`PANIC`、`Selftest FAILED` | 必须 |
| 5 | `getpid` 仍是百 cycles 量级（不是 10 ms）：可用 `make iso MTEST=bench` 复核 `MSTRESS: bench getpid` | 必须 |
| 6 | 同一份 `os.iso` 连跑 5 次结果一致（不是"重新构建才好"） | 必须 |

**额外的诚实要求**：如果最终只能做到 `stress=20000` 稳定而 100000 仍不稳定，
**不要**把 100000 写进文档、不要改小默认值来"变绿"。如实报告并把结论写进
`docs/evidence/WIP-M-SERIES-REPORT.md`。

---

## 6. 达标之后要做什么

1. **合并**：`git checkout main && git merge --no-ff wip-m-series`（保留提交历史）。
2. **更新 `docs/evidence/M-SERIES.md`**：
   - M3 段落写明"用户态 10 万次已达成"，附真实日志行与吞吐数据；
   - M4 段落保持现有的"范围声明"（fd/信号是复制非共享、无 TLS/cancel/join）；
   - 把"系统调用延迟 10 ms"从"未修复"改为"已修复"，引用 `PERF-syscall-latency.md`。
3. **更新 `CHANGELOG.md`**：删掉「未合并」那条，改为 `v4.9.0` 特性条目，
   列出调度修复（附 cycles 数据）、M4 线程、M3 达成、panic/#PF 可观测性、`-fno-builtin`。
4. **更新 `docs/RELEASE-1.0-BACKLOG.md`**：L8（完整 pthread 语义）保留为未完成项，不要动。
5. **关闭/归档** `docs/evidence/WIP-M-SERIES-REPORT.md`：在顶部加一行
   `> 已关闭（日期）：问题已修复并合并，见 commit <sha>`。
6. **跑一遍全部回归**（每个脚本都会自己 `make iso` 并断言）：

   ```bash
   bash scripts/verify_m1_m5.sh && bash scripts/verify_m6_fat32.sh && \
   bash scripts/verify_m7_block.sh && bash scripts/verify_m8_fb24.sh && \
   bash scripts/verify_m9_rt_4g.sh && bash scripts/verify_m10_ci.sh
   ```

   注意：`verify_m8_fb24.sh` 需要 `-vga std` 与 24bpp 的 GRUB 配置，`verify_m9` 需要
   `-m 4G` 以上，`verify_m10` 会连跑多次——它们本来就慢，别为了快而改参数。
7. **提交**：按仓库风格写英文 commit message，正文说明"根因 + 修复 + 验证命令 + 数据"，
   不要只写"fix bug"。
8. **最后一步**：在 `docs/evidence/WIP-M-SERIES-REPORT.md` 末尾记录
   "5/5 验证通过的命令与日期"，便于以后审计。

---

## 7. 必须遵守的坑（都是踩过的，违反会浪费数小时）

1. **`make` 一律 `-j1`**：并行构建产出的内核启动即 panic。
2. **`task_struct` 新字段只能加在结构体末尾**：`arch/x86_64/*.S` 里有硬编码偏移，
   中间插入会让启动在 logo 之后 panic（现象：串口只剩页表 dump）。
3. **内核栈只有 32 KiB**：`exec_elf()` 之类的大函数里不要再放 1 KiB 以上的局部数组。
4. **panic 路径不能依赖 console 与 `.rodata`**：内存一坏它就哑了。新加的诊断请用
   `pf_raw_report()` 那种"字符常量 + 局部变量 + 直接 outb"的写法。
5. **`-ffreestanding` 不阻止 GCC 内建替换** `strcmp/memcpy`：已加 `-fno-builtin`，别再删。
6. **切换编译选项会触发全量重编**（`build/cflags.sha` 机制）：切 `MTEST=` 前后各留 2–3 分钟。
7. **`KCMDLINE` 非空会覆盖内核默认参数**：必须写全量
   `KCMDLINE="auroraos console=tty0 root=/dev/ram0 quiet stress=10000"`，否则丢 `quiet`
   会让日志级别回到 DEBUG，输出量把启动拖到超时。
8. **`stress` 参数有下限**：`selftest_stress_count()` 里 `if (v < 16) v = 16;`，
   所以 `stress=1` 实际跑 16 轮，别把它当成"完全跳过"。
9. **`MTEST=<mode>` 是编译期宏**，不经过 cmdline；`make MTEST=bench` 会把模式编进
   `/mstress` 并由 `fs.c` 在 `/hello` 之后拉起（结果走 `-serial file:`）。
10. **`schedule()` 里 `check_resched()` 会先把任务从 RUNNING 改成 READY**：
    任何"当前任务可继续运行"的判断都必须同时接受 `TASK_READY`。
11. **重键要降频**：每次系统调用都 `rq_tree_erase + rq_tree_insert` 会让 30 万次树操作压垮测试，
    现在是每 16 次一次（`kernel/sched.c` 的 `rekey_tick`）。
12. **不要在 `main` 上直接改**：所有工作留在 `wip-m-series`，验收通过再合并。

---

## 8. 参考文档（按此顺序读）

1. `docs/evidence/WIP-M-SERIES-REPORT.md` —— 全部交接细节：成果数据、崩溃链、二分结果、已排除项。
2. `docs/evidence/PERF-syscall-latency.md` —— 10 ms 延迟的根因、修复、四个陷阱、前后数据。
3. `docs/evidence/M-SERIES.md` —— M1–M10 的验收表与证据（M3/M4 段落已更新）。
4. `docs/RELEASE-1.0-BACKLOG.md` —— L8（完整 pthread 语义）是后续项，不在本次范围。
5. `CHANGELOG.md` —— 「未合并」条目，合并后要改掉。

---

## 9. 边界（不要做的事）

- 不要为了"变绿"改小默认 `stress` 值、删测试、或把断言改成 `continue`。
- 不要在未达标时合并到 `main`。
- 不要引入新的第三方依赖（保持 100% 自研、无外部库）。
- 不要碰 M8 的 16bpp（GRUB 只给 24/32bpp；自研 real-mode thunk 会撞上 KASLR 重定位 stub 的
  寻址模型）——它已单独记录，不在本次任务范围。
- 不要动 L8 相关设计（TLS/取消/join），也不要把 M4 描述成"完整 pthread"。
