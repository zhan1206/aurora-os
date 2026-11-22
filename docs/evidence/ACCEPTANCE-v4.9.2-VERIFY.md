# v4.9.2 / v4.9.3 复核（2026-11-22，第三方）

**被验对象**：用户提供的 `ACCEPTANCE-1.0-FINAL-v4.9.2.md`（S10 / P2-1 / M8 16bpp / L6 / L7 五处
遗留项的修复声明），以及其后的 v4.9.3 工作树（HEAD `ab02cb9` = v4.9.2，工作区未提交的
v4.9.3 改动 50+ 文件，`version.h` = 4.9.3）。

**验证对象的选择**：直接验**当前工作树**。理由：v4.9.2 的三处修复都包含在其中，且它才是
下一个要发出去的代码；同时把 v4.9.2 声明逐条对着它复跑。

---

## 1. 逐项复跑结果

| 项 | v4.9.2 声明 | 我的复跑 | 证据 |
|---|---|---|---|
| **S10（-smp 1）** | 通过 | **通过** | 25 项全 PASS，`help/pwd/mkdir/ls/cp/cat/mv/rm/rmdir/ps/bg/kill/df/free/uname/exit` 全部真实往返 |
| **P2-1 回环** | 通过 | **通过** | `exec /mstress epoll 1 127.0.0.1 7` → `echoed=3/3, epoll_wait calls=3, timeouts=0`（上一轮同一命令是 `-111`） |
| **M8 16bpp** | 通过 | **通过** | 1024×768 RGB565；我另存 PPM 转 PNG 人工确认：文字清晰无偏色无撕裂；截图里还能读到 6 条 `[PASS] P2-1: …` 与 `All Tests Passed (307)` |
| **L6 网络压测** | 通过 | **通过** | 四段：吞吐 0.170 MiB/s、RTT p95 170.7 ms、4 连接 29.4 rt/s、UDP 400/400 |
| **L7 断电注入** | 通过 | **通过（需先修脚本，见 §2.2）** | ext2 断电 + fsck `RESULT=fixed`、FAT32 断电 + fsck `ok`、注入孤儿+交叉链接被检出并修复 |
| 自检计数 | 306/308/307/309 | **307 / 309 / 308 / 310** | 与 v4.9.3 `FIX-REPORT` 的 307/309/308/310 一致（比 v4.9.2 多 1 项 sigreturn 断言） |

**回归项（本轮实际跑了）**：S1（22 checks, 308）、S2（KGDB 含迟到 attach, 307/307）、
S3（ping6 4/4, 307/308）、S4（mod load + LIVE）、S5（root=ext2）、S6（squashfs 双读）、
M1–M5（MSTRESS ALL OK）、M7、M9（-m 4G）、M10（**5/5 连绿**）、L2（USB 10/10）、
L5（SB 三态）、L6、L7。

**本轮未复跑**：S7、S8（doc-check 在 v4.9.3 改文档后未重跑）、S9、M6、M8-24bpp、L8。
这些在上一轮（v4.9.1）验过，v4.9.3 的改动与它们的交集较小，但**不等于没风险**。

---

## 2. 本轮发现的两个真实缺陷（均已修复）

### 2.1 P0：v4.9.3 把 NVMe 改坏了（`M7` 回归）

**现象**：`verify_m7_block.sh` 中 virtio-blk 两段通过，NVMe 两段失败：

```
blkverify nvme0
blkverify: no such block device
```

**定位**（串口日志）：

```
nvme: namespace 1: 65536 blocks, block_size=512
nvme: create I/O CQ failed (status=0x8211)
nvme: 1 controller(s) found, none initialized (driver failure)
```

**根因**：v4.9.3 的 `NVME-CREATE-CQ` 修正把 `cdw11` 拆成 `PC`(bit0) 与 `IV`(bits31:16)，
在 MSI-X 存在时写入 `IV=1`，但**没有置 IEN(bit1)**。NVMe 2.0 §5.3.1 明确：
"IEN 清 0 时 IV 必须清 0"。控制器因此拒绝创建 I/O CQ，命名空间挂在半初始化状态，
块设备不注册。旧代码把 vector 放在低位，恰好变成 `PC=1、IV=0`，所以"以前能用"——
典型的"改对了字段、改错了组合"。

**修复**（`kernel/nvme.c`）：该驱动轮询 phase 位，中断本来就不开，因此 `cdw11 = PC`
（`IV=0`），并注明规范依据。修复后：

```
nvme: namespace 1: 65536 blocks, block_size=512
nvme: 1 controller(s) initialized
```

`verify_m7_block.sh` 四段全 PASS（virtio-blk 写读回 + 重启持久、NVMe 写读回 + 重启持久）。

### 2.2 P1：L7 在干净检出上根本跑不起来

`verify_l7_powerloss.sh` 需要 `build/os-ext2.iso` 与 `build/os-fat.iso`，但仓库里
**没有任何 make 目标或脚本生成它们**，脚本头部也没写前置命令。干净树上第一条就退出：

```
RESULT: FAIL (missing build/os-ext2.iso: see the header of this script)
```

而验收记录把 L7 列为 PASS——说明这两个镜像是**手工造好放在 build/ 里**的，不可复现。

**修复**：脚本检测缺失时自己 `make iso KCMDLINE="root=ext2|root=fat32"` 并落盘到
`build/`。删掉两个 ISO 后从零复跑，三段全 PASS。

---

## 3. 一处观察（未改，供 1.0 决定）

**登录横幅与 `date` 的时区不一致**：16bpp 截图里登录页时间是 `04:16`（宿主 12:16，
即 UTC），而 `date` 按 S7 的验证输出 `CST (UTC+08:00)`。同一台机器两个时间显示两种时区，
用户会困惑。属于表面问题，不影响功能。

---

## 4. 判定

- **v4.9.2 的五项声明全部属实**：S10 单核输入、guest 回环、16bpp 真实扫描、L6、L7
  ——我都在当前代码上复跑通过，且 P2-1 与 16bpp 有超出脚本自带判据的独立证据
  （同一命令前后对比、人工看图）。
- **v4.9.3 工作树在修掉 NVMe 回归后可用**：自检 307/309/308/310，M10 5/5 连绿，
  网络/存储/USB/显示/运行时服务回归全绿。
- **仍需注意**：v4.9.3 是一次大改动（50+ 文件），我只覆盖了风险最高的部分；
  S7/S8/S9/M6/M8-24bpp/L8 本轮未复跑。

---

## 5. 我改的文件

| 文件 | 改动 |
|---|---|
| `kernel/nvme.c` | 创建 I/O CQ 时不再在 IEN=0 下写 IV（NVMe 2.0 §5.3.1） |
| `scripts/verify_l7_powerloss.sh` | 缺失 `build/os-{ext2,fat}.iso` 时自动构建 |

（工作区里其余 50+ 个文件是 v4.9.3 的未提交改动，不属于本次复核，我未触碰。）
