# v4.7.9 四项 UEFI 特性的独立验证（2026-11-06）

验证对象：提交 `ec93418`（v4.7.9）里的四项——运行时服务交接、GOP 像素格式、签名内核、
多 ESP 回退。方法：**不只看作者自带的脚本**，改用独立构造的场景 + 对抗性输入，全部在
QEMU 10 + OVMF（EDK2 2025）+ 自研 loader 上实测。

---

## 结论速览

| # | 特性 | 判定 | 关键证据 |
|---|---|---|---|
| 1 | UEFI Runtime Services | **真实现，可用** | `SetVirtualAddressMap` 返回 `0x0`、模式=virtual、4 个运行时区全部校验；`GetTime` 返回真实时间并被 RTC 采用；`GetVariable("PlatformLang")` 读到 3 字节 |
| 2 | GOP 像素格式（24bpp 等） | **内核侧真实现；24bpp 只有单元级证据** | 32 项 `fb:` 断言逐字节写入 RAM 缓冲；真实 GOP 1280x800 **32bpp** 截图分析 PASS（无行撕裂）。OVMF 不提供 24bpp 模式，作者文档已如实声明 |
| 3 | Secure Boot / 签名内核 | **真实现，RSA 数学确实在跑** | 只改签名不换摘要 → 拒绝且 `reason 0x4`（RSA 验签失败）；只改摘要 → `reason 0x3`；有效签名 → 240 项启动。主机侧 36 项 KAT 通过 |
| 4 | 多 ESP / 多路径 | **真实现** | 内核只放在**第二个**卷 → `loaded from alternate ESP` 并启动（240 项）；`\EFI\AURORA\`、`\aurora\` 回退路径均可启动；无内核时明确报错 |

四项都没有"假实现"特征：调用点、失败路径、日志与断言都能对上代码。

---

## 一、Runtime Services

### 作者实现的事实（读码）

- loader 在 `ExitBootServices()` **之后**、切 CR3 之前调用
  `RT->SetVirtualAddressMap(map_size, desc_size, desc_version, map)`，
  把所有描述符的 `VirtualStart` 置为 `PhysicalStart`（恒等映射）。
- 交接内容写进 `uefi_boot_info` v3：`rt_table` / `rt_mode` / `rt_regions[]` /
  `rt_set_virtual_status`。
- 内核 `kernel/efi_runtime.c`（575 行）用 **ms_abi 函数指针**调用，先校验表头签名、
  模式一致性、每个运行时区都在 1 GiB 恒等窗口内，再对外提供
  `efi_runtime_get_time / get_variable / reset_system`。
- 接线点：`kernel/rtc.c:117`（GetTime 作为 RTC 时基）、`kernel/acpi.c:708/817`
  （关机/重启优先 `ResetSystem`）、`kernel/selftest.c:3344`（自检）。

### 实测（自研 loader + OVMF，`-smp 4`）

```
RT: runtime services at 0x000000000f9ecb98, regions=0x0000000000000004 (all inside the 0-1GiB kernel identity window)
efi-rt: runtime services virtual at 0xf9ecb98 (4 regions, table rev 2.70, set-virtual status 0x0)
  [PASS] efi-rt: runtime table header valid
  [PASS] efi-rt: runtime handoff consistent
efi-rt: GetTime success: 2026-11-06 14:19:39 (timezone=2047, daylight=0)
  [PASS] efi-rt: GetTime plausible date/time
efi-rt: GetVariable("SecureBoot") not provisioned (Secure Boot absent); probing platform variables
efi-rt: GetVariable("PlatformLang") success: 3 bytes, attrs=0x7
  [PASS] efi-rt: GetVariable firmware read
rtc: time source = UEFI runtime services (2026-11-06 14:18:52, epoch 1793974732)
======== All Tests Passed (242 executed, 242 recorded, 0 failed) ========
```

`set-virtual status 0x0` 说明固件接受了虚拟映射；`GetTime` 与 `GetVariable` 的返回值
都经过内容校验（日期合理、变量长度 3）。BIOS 路径（无 runtime）走
`efi-rt: not applicable on this boot path`，计数 237/239，没有伪造覆盖。

### 未覆盖的一环

`ResetSystem` 已接到 `acpi_shutdown()`，但**默认镜像里没有可达路径**：内核 shell 的
42 条命令中没有 shutdown/reboot，userspace 也没有调用 `SYS_ACPI_SHUTDOWN`（319）。
所以"关机/重启真的走固件"只有代码路径，没有端到端实测。想补的话，加一条 shell 命令
或一个 10 行的用户态程序即可，本轮未改（属于作者的接口决策）。

---

## 二、GOP 像素格式

### 实现（读码）

`kernel/fb_format.c`（736 行）取代了原先写死 32bpp 的 `fb_fill_rect`：

- `bytes_per_pixel = (bpp + 7) / 8`，写入按 1/2/3/4 字节分支；
- 24bpp 用 BitMask 描述符，按 `red/green/blue` 的 shift/size 打包，支持 BGR 与 RGB 两种字节序；
- `console.c` 与 `drm.c` 都改为只通过 `struct fb_format` 写像素（单一事实来源）；
- 滚动/拷贝按行 `memmove`，与像素宽度无关。

### 实测

**单元级**（内核自检，32 项 `fb:` 断言全部 PASS）：直接写进 RAM 测试缓冲并逐字节比较，
例如 `fb: 24bpp BGR writes 3 bytes B,G,R` 检查 `buf + 3*16*3 + 2*3` 处的三个字节。

**端到端**（真实 GOP 帧缓冲 + QMP screendump + PPM 分析）：

```
console: framebuffer 1280x800 32bpp pitch=5120 fmt=1 (R8@16 G8@8 B8@0), 160x50 text cells
[PASS] pixels: console text is rendered (non-black=46153)
[PASS] layout: glyph strokes <= 12 px wide (no bpp row shearing) (runs=18576 wide=0)
[PASS] serial: announced mode matches the screendump (1280x800 vs 1280x800)
RESULT: PASS (GOP framebuffer console renders correctly)
```

**边界**：OVMF/QEMU 只提供 32bpp 的 GOP 模式，所以"真实 24bpp 硬件上跑过"这一条
**不成立**，作者的 `docs/FIX_REPORT-v4.7.9.md` §四与 README 都已写明。我的判断：
这是当前测试条件下能拿到的最强证据，属于如实声明，不算过度声称。

---

## 三、Secure Boot / 签名内核

### 作者实现（读码）

- `boot/sb_sha256.c` + `boot/sb_rsa.c` + `boot/sb_verify.c`：全自写 SHA-256 与
  RSA-2048 PKCS#1 v1.5 验签，签名文件 312 字节（magic/version/algo/key_id/sha256/sig）。
- 策略：`SecureBoot==1`（或 `make uefi SB_FORCE=1`）时，**没有有效签名就拒绝移交**；
  关闭时缺签名只告警，但"签名存在却不匹配"永远拒绝。

### 我的对抗测试（`testtools/sb_adversarial.sh`）

作者自带的 `verify_v479_signed.sh` 只证明了"改过的内核被拒"——那可能只是摘要比对，
证明不了 RSA 在算。所以我构造了三种输入：

| 用例 | 改动 | 观察 | 判定 |
|---|---|---|---|
| S1 | 有效内核 + 有效 `.sig` | `verified=yes`，240 项启动 | 通过 |
| S2 | **只翻签名**第 100 字节（摘要保持正确） | `verified=no`，`reason code=0x4`（RSA verify failed） | RSA 真的在算 |
| S3 | **只翻摘要**第 24 字节 | `verified=no`，`reason code=0x3`（file digest mismatch） | 摘要比对有效 |

主机侧 `tools/sb_selftest.c`：**36 项检查全通过**（SHA-256 KAT、RSA PKCS#1 v1.5
已知答案、签名文件解析器的 6 个负向用例），且其向量由独立的 Python 签名器生成，
不是 C 代码自证。

### 边界（作者已声明，我确认属实）

- 私钥明文提交在 `tools/keys/`，**没有任何安全性**，只是链路演示；
- loader 自身没有被平台密钥签名，真实开启 Secure Boot 的机器上仍需要先签 loader。
二者都写在 `docs/FIX_REPORT-v4.7.9.md` §四与 README 里，没有夸大。

---

## 四、多 ESP / 多路径

作者的 `verify_v479_loader.sh` 覆盖了 5 种情况（全部 PASS）。我另外构造了它没测的
**跨卷**场景（内核与 loader 不在同一个 FAT 卷）：

| 用例 | 布局 | 结果 |
|---|---|---|
| M1 | 卷 A 只有 `BOOTX64.EFI`；卷 B 只有 `\boot\kernel.elf` | `Kernel: loaded from alternate ESP: \boot\kernel.elf`，240 项启动 |
| M2 | 单卷，内核只在 `\EFI\AURORA\kernel.elf` | `loaded from own ESP: \EFI\AURORA\kernel.elf`，240 项 |
| M3 | 单卷，内核只在 `\aurora\kernel.elf` | `loaded from own ESP: \aurora\kernel.elf`，240 项 |

实现上确实是 `LocateHandleBuffer(ByProtocol, SFS_GUID)` 枚举所有卷、自身卷优先、
8 条候选路径（含 loader 所在目录），找不到时打印
`ERROR: kernel image not found on any SimpleFileSystem volume` 而不是挂死。

---

## 五、我在验证中发现并已修掉的问题

| # | 问题 | 处理 |
|---|---|---|
| 1 | `scripts/verify_fb_loader_va_probe.sh` **已成空测试**：它 sed 的唯一目标 `0xFFFFFF8000000000` 现在只存在于注释里，补丁改了注释、启动的是同一个 loader，所以永远 PASS | 重写为**常量一致性门禁**：loader `FB_VA_BASE` == 内核 `FB_FORMAT_KERNEL_VA_BASE` == `0xFFFF800000000000`、loader 确实写 `pml4[256]`、PML4 索引 == 256，再跑真实 GOP 渲染。实测 PASS |
| 2 | `docs/architecture.md` 累积了 **41 个 UTF-8 BOM**（每保存一次加一个），开头一片不可见字符 | 清除重复 BOM，只保留 1 个 |
| 3 | `collect_runtime_regions()` 在运行时区超过 32 个时**静默截断**，内核仍会接受不完整列表 | 改为失败关闭：超过上限即视为不可用，内核报 "runtime calls disabled" |
| 4 | 签名校验发生在**内核段已装载之后**（Step 5b 在 Step 4 之后） | 未改（会动文件读取顺序），仅记录：拒绝时不执行任何不可信代码，风险可接受，但"先验签再装载"更严谨 |

---

## 六、回归

| 场景 | 结果 |
|---|---|
| BIOS（SeaBIOS + GRUB）`-smp 1` | 237/237 |
| BIOS `-smp 4` | 239/239 |
| OVMF + GRUB（ISO）`-smp 4` | 239/239 |
| 自研 loader + OVMF `-smp 1` | 到登录界面（240/240） |
| 自研 loader + OVMF `-smp 4` | **242/242**（含 4 项 efi-rt 断言） |
| 默认 loader（未强制 SB） | `SECBOOT: enforcement=off, signature=absent` + 242/242 |
| `make iso` / `make uefi` | 0 警告 |

---

## 七、总体结论

四项特性都是**真实现**，不是贴着"已实现"标签的桩：

- 运行时服务有真实的 `SetVirtualAddressMap` 交接、ms_abi 调用层和实际消费者
  （RTC/关机/自检），失败时降级为"不可用"而不是假装成功；
- 像素层是通用格式化实现，24bpp/16bpp 有逐字节断言，32bpp 有真实截图证据；
- 签名内核的 RSA 验签经对抗输入证明真的在运算，策略是 fail-closed；
- 多 ESP 是真正的卷枚举，跨卷启动可用。

遗留的三点（`ResetSystem` 无用户可达路径、24bpp 无真实硬件、loader 自身未签名）都已
在项目文档里如实声明，不属于"声称与实际不符"。
