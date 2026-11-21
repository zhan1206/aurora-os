# M1–M10 独立验收（2026-11-21，第三方复核）

> 验收人：外部复核（非 M 系列实现者）。**方法不是重跑作者的脚本就签字**：
> 先读实现机制，再用自建探针把边界推过作者的参数，最后核对文档表述与实测是否一致。
> 环境：WSL2 / Ubuntu 24.04，QEMU + `/dev/kvm`（嵌套虚拟化），16 vCPU，7 GiB。
> 基线提交：`462f572`（v4.9.0）。

---

## 1. 结论

| 项 | 判定 | 关键证据（我本人执行） |
|---|---|---|
| M1 epoll socket 就绪 | **达成**（附 1 条已知限制） | 内核自检 5 项全 PASS；`epoll_wait(100ms)` 实测耗时不小于 80 ms（真睡眠，非忙轮询，代码里是 `net_poll_waiter_add` + `sleep_until`）；我自建的 3 连接 epoll 客户端通过宿主 echo 对端完成 |
| M2 RFC 5961 RST | **达成** | 代码为三级判定（`SEQ==RCV.NXT` 接受 / 窗口内 → challenge ACK / 其余丢弃），自检 2 项覆盖窗口内外 |
| M3 AF_UNIX 锁序 | **达成** | 我跑了 **5000 轮**（验收脚本是 500）+ 50 轮 fork+race contended，全通过；另跑内核 100000 轮 |
| M4 futex 丢失唤醒 | **达成** | 我跑 `mstress futex 20000`：**0 次超时兜底**（丢唤醒会退化为 200 ms deadline），`turn=40000`、`peer_done=1` |
| M5 pipe 生命周期 | **达成** | 我跑 5000 轮创建/销毁；代码已从静态 retired 槽改为 `refs`（每个 inode + 每次在途调用各一份，全局锁保护） |
| M6 FAT32 200 MiB | **达成** | 写 200 MiB → 直接 kill（断电）→ 自写 `tools/fat32_check.py`（384 行、只 import argparse/sys，无 dosfstools）报无异常 → 内容逐字节一致 → 重启后 guest 内读回一致 |
| M7 virtio-blk / NVMe | **达成** | 两条路径各写+读回，并各自重启验证持久化 |
| M8 24bpp 真实渲染 | **部分**（按验收标准算达成） | 24bpp **真实扫描输出**达成：`mb2: framebuffer 800x600 24bpp pitch=2400`（2400 = 800×3，确为 24bpp），我打开 `docs/evidence/M8-24bpp-console.png` 人工确认文字清晰、无通道错位、无行撕裂；**16bpp 端到端未达成**（已披露 V49-3） |
| M9 运行时区 >1 GiB | **达成** | `-m 4G` 下运行时表落在 `0xffff8080bf9ecb98`（>4 GiB 物理经高位窗口映射），`GetTime`/`GetVariable`/`/proc/efi` 全可用，自检通过 |
| M10 超时与抖动 | **达成** | 我独立跑 `verify_m10_ci.sh 10 kvm`：**10/10 全绿**，每次 300 项断言 |

**判定**：M1–M7、M9、M10 达成；M8 按"找到能出 24bpp 的环境并截图验证"这一条验收标准**达成**，
但 16bpp 未达成，且作者已在 LIMITATIONS V49-3 如实披露——不算隐瞒，但不能在发布说明里
写"支持 16bpp"。

---

## 2. 我自建/加严的探针（作者脚本之外）

| 探针 | 目的 | 结果 |
|---|---|---|
| `mstress unix 5000` | 把 M3 的 500 轮加大 10 倍 | `unix OK (5000/5000)` + `unix-contended OK (50/50)` |
| `mstress pipe 5000` | 把 M5 的 500 轮加大 10 倍 | `pipe OK (5000/5000)` |
| `mstress futex 20000` | 丢唤醒在 2 万轮里是否出现 | `0 timeout fallbacks`，`turn=40000` |
| `/mstress epoll 1 127.0.0.1 7` | 复现 M1 的"guest 内回环"限制 | **失败 `-111`**（ECONNREFUSED） |
| 宿主经 `hostfwd=tcp::5555-:7` 连同一服务 | 区分"服务没起"还是"回环客户端坏了" | 宿主 `send/recv` 正常回显 `hello-aurora` → **服务在跑，坏的是 guest 内回环客户端路径**，与作者的 V49 披露一致 |
| `-smp 4` 直接启动 | 核对收尾文档"4 核会 panic"的说法 | **302/302 正常**，不 panic |
| 启动日志查 KASLR | 核对 README"KASLR 未实现" | `KASLR: applied — slide=0x2a00000 ... 468 relative relocations applied, 0 skipped` → **KASLR 已生效** |
| `make doc-check` | 文档数字与产物一致性 | PASS（0 FAIL / 10 WARN，WARN 全是历史行或不可机检项） |

---

## 3. 验收中发现的文档漂移（已修）

四处"代码已前进、文档还停在旧版"的表述，会让 1.0 的对外说法自相矛盾：

| 位置 | 原文 | 实测 | 处理 |
|---|---|---|---|
| `README.md:32` | 自检 "BIOS 单核 291 / 4 核 293 / UEFI 单核 292 / 4 核 294" | 300 / 302 / 301 / 303（与 README 的 DOC-NUMBERS 块一致） | 已改为实际值 |
| `README.md:32` | "x86_64 四级分页（…；**KASLR 未实现**）" | 启动日志 `KASLR: applied`、468 条重定位 | 已改为"KASLR：PIE 内核 + `.rela.dyn` 重定位" |
| `README.md:44` | "24bpp 等非 32bpp GOP 模式只有内核逐字节自检，**未在真实 24bpp 硬件上验证**" | M8 已用 GRUB/VBE 真实 24bpp 扫描输出 + 截图验证 | 已改为"24bpp 已验证（VBE 800×600 pitch=2400，截图…）；16bpp 仍未端到端" |
| `docs/evidence/M-SERIES-CLOSEOUT.md:70` | "捷径与跨核窃取的交互未验证，**4 核会 panic**" | `-smp 4` 实测 302/302 通过 | 已改为"多核走原路径、功能正常，只是每系统调用仍有约一个 tick 的开销" |

> 说明：`make doc-check` 对这四处只报 WARN（工具把它们归为"历史引用"），所以门禁是绿的——
> 这也说明 S8 的门禁规则需要覆盖"当前特性清单里的数字"，否则绿得不代表对。

---

## 4. 仍然存在的限制（不影响上述判定，但 1.0 说明里要写）

1. **guest 内 TCP 回环客户端不可用**（M1 限制）：`connect(127.0.0.1:7)` 返回 -111，
   宿主经端口转发连同一服务正常。任何"同机客户端-服务端"用法都会踩到。
2. **16bpp 端到端未验证**（V49-3）：GRUB 在 QEMU 各显示卡上请求 16bpp 均回落 24bpp。
3. **futex 绝对实时时钟语义未实现**：`FUTEX_CLOCK_REALTIME` 被掩掉，超时一律按单调 tick。
   当前 pthread 层只暴露相对超时，暂不受影响；一旦加条件变量 + `pthread_cond_timedwait`
   就会算错，届时要先补这个。
4. **多核系统调用延迟**（V49-1）：低延迟捷径只在单核启用，多核仍是每个系统调用约一个 tick。
5. **L8 线程层为部分完成**（V49-4）：无 `__thread`/%fs TLS、无 `CLONE_FILES` 真共享、
   无线程组信号、无异步取消——对外只能写"自研最小线程层"。

---

## 5. 我实际执行的命令（可复现）

```bash
cd /mnt/d/自制操作系统

# 作者脚本，逐条复跑
bash scripts/verify_m1_m5.sh kvm        # → RESULT: PASS（300 项断言 + mstress 全项）
bash scripts/verify_m6_fat32.sh kvm     # → RESULT: PASS（200 MiB + 断电 fsck + 重启读回）
bash scripts/verify_m7_block.sh kvm     # → RESULT: PASS（virtio-blk + NVMe 持久化）
bash scripts/verify_m8_fb24.sh          # → RESULT: PASS（800x600 24bpp 真实扫描 + 截图）
bash scripts/verify_m9_rt_4g.sh         # → RESULT: PASS（高位窗口 + GetTime/GetVariable）
bash scripts/verify_m10_ci.sh 10 kvm    # → RESULT: PASS（10/10，每次 300 项）
bash scripts/verify_l8_pthread.sh kvm   # → RESULT: PASS（4 线程 join/TLS/取消）

# 我自己的加严探针
python3 scripts/interactive_shell_test.py --accel kvm --boot-timeout 300 \
    --total-timeout 300 --cmd "exec /mstress unix 5000"  --log /tmp/a.log
python3 scripts/interactive_shell_test.py --accel kvm --boot-timeout 300 \
    --total-timeout 300 --cmd "exec /mstress pipe 5000"  --log /tmp/b.log
python3 scripts/interactive_shell_test.py --accel kvm --boot-timeout 300 \
    --total-timeout 300 --cmd "exec /mstress futex 20000" --log /tmp/c.log
python3 scripts/interactive_shell_test.py --accel kvm --boot-timeout 300 \
    --total-timeout 200 --cmd "exec /mstress epoll 1 127.0.0.1 7" --log /tmp/d.log

# 多核与 KASLR 核对
timeout 200 qemu-system-x86_64 -m 256M -smp 4 -cpu max -accel kvm -cdrom os.iso \
    -no-reboot -display none -serial file:/tmp/s4.log
timeout 90  qemu-system-x86_64 -m 256M -smp 1 -cpu max -accel kvm -cdrom os.iso \
    -no-reboot -display none -serial file:/tmp/k.log
grep -a "KASLR: applied" /tmp/k.log

# 文档门禁
make doc-check
```

---

## 6. 复核记录

| 日期 | 复核人 | 结论 |
|---|---|---|
| 2026-11-21 | 外部复核（独立于实现者） | M1–M7、M9、M10 达成；M8 24bpp 达成、16bpp 未达成（已披露）；四出文档漂移已现场修正 |
