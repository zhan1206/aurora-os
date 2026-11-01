# AuroraOS v4.7.8 — 自研 EFI loader 强化记录

**范围**：`boot/efi_main.c`（PE32+ EFI 应用，`make uefi`）+ `boot/boot_info.h` +  
`kernel/main.c` / `kernel/acpi.c` 的对接。全部代码自写，不引入任何外部库。

---

## 一、核心：ACPI / SMP 交接

### 问题

`acpi_init()` 只扫描 EBDA/BIOS 低内存；UEFI 下没有这些结构，所以自研 loader 启动的  
内核 **完全没有 ACPI**：

- 没有 MADT → `smp_init()` 走单核回退，`-smp 4` 只有 1 个核在干活；
- 没有 FADT → S5 关机与 FADT reset 不可用；
- 启动横幅却因为 `acpi_probe_status()` 只看 MADT 而自相矛盾。

GRUB 路径靠 multiboot2 的 ACPI tag 解决，自研 loader 没有这条通道。

### 实现

loader 在 Boot Services 还活着时（需要分配页）执行 `acpi_prepare()`：

1. `find_rsdp()`：遍历 `SystemTable->ConfigurationTable`，按 ACPI 2.0  
   `8868E871-E4F1-11D3-BC22-0080C73C8881` 与 ACPI 1.0  
   `EB9A9E24-E4F1-11D3-BC22-0080C73C8881` 两个 GUID 找 RSDP；
2. 校验 RSDP 签名与校验和，读 `revision`/`rsdt`/`xsdt`；
3. 选根表（优先 XSDT），在条目里找 `APIC`（MADT）与 `FACP`（FADT），  
   逐表校验长度与校验和；
4. 判定这些地址是否落在内核的 1 GiB 恒等窗口内（`table_below_limit()`）：
   - **都在窗口内** → 直接把原 RSDP 地址交给内核（OVMF 就是这种情况）；
   - **有任何一个在窗口外** → 走重定位：
     - `alloc_low()` 从 1 GiB 以下分配页（`AllocateMaxAddress` + `EfiLoaderData`）；
     - 复制 MADT（和 FADT，如果存在）；
     - 构造一份**精简 XSDT**：头 + 1~2 个条目（指向副本），重算校验和；
     - 构造一份 **v2 RSDP**：`revision=2`、`rsdt=0`、`xsdt=新 XSDT`，  
       分别重算 20 字节传统校验和与 36 字节扩展校验和；
5. 结果写进 `uefi_boot_info`：`acpi_rsdp` / `acpi_rsdp_copied` / `acpi_madt_ok`。

内核侧（`kernel/main.c`）在 `acpi_init()` 之后：

```c
if (is_uefi && uefi_bi && uefi_bi->acpi_rsdp && !acpi_get_rsdp())
    acpi_adopt_rsdp((struct rsdp_descriptor *)(uintptr_t)uefi_bi->acpi_rsdp);
```

`acpi_adopt_rsdp()` 原本只缓存 MADT，v4.7.8 起同时缓存 FADT——否则横幅写着  
"MADT + FADT parsed" 而 `g_fadt` 仍是 NULL。

### 实测

**原地路径**（OVMF 把表放在 0xfb7e014，低于 1 GiB）：

```
ACPI: RSDP at 0x000000000fb7e014 (used in place, MADT found)
acpi: adopted RSDP, MADT at 0xfb79000, LAPIC base=0xfee00000
acpi: adopted the loader RSDP (payload=in place, madt=found)
[  OK  ] ACPI (MADT + FADT parsed)
smp: MADT at 0xfb79000, LAPIC base=0xfee00000
smp: detected 4 CPU(s)
======== All Tests Passed (208 executed, 208 recorded, 0 failed) ========
```

**重定位路径**：OVMF 总是把表放低，所以加了一个调试开关  
`-DLOADER_FORCE_ACPI_RELOC=1` 强制走复制分支，实际验证了拷贝与校验和：

```
ACPI: RSDP at 0x000000000fb7e014 (relocated below 1GiB, MADT copied)
acpi: adopted RSDP, MADT at 0xe28d000, LAPIC base=0xfee00000
acpi: adopted the loader RSDP (payload=relocated, madt=found)
smp: detected 4 CPU(s)
======== All Tests Passed (208 executed, 208 recorded, 0 failed) ========
```

内核的 `acpi_table_range_ok()` 会对每张表做长度/范围/校验和检查，能通过说明  
重定位后的表结构是合法的，不是"能跑就行"。

---

## 二、其余四项

| 项                                      | 原状                                                               | 现在                                                                                                  |
| -------------------------------------- | ---------------------------------------------------------------- | --------------------------------------------------------------------------------------------------- |
| 内存图上限                                  | `mmap[256]`，超出静默丢弃 → 内核把已占用内存当空闲                                 | `mmap[512]`；仍超出时置 `mmap_truncated`，ConOut 与内核日志各报一次                                                 |
| boot_info 协议                           | 无版本概念，v1                                                         | 升到 v2（新增 ACPI 字段、扩大 mmap）；内核打印 `uefi: boot_info v2 (N mmap entries)`，版本不符时警告"loader 与 kernel 需一起重建" |
| `EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID` | 宏里仍是 `0x0964E5B2`（v4.7.0 修过局部常量，宏没同步）                            | 改为 `0x964E5B22`，新代码不会再把"打不开文件系统"引回来                                                                 |
| UEFI 下的 ACPI 日志                        | `acpi: no RSDP found (ACPI unavailable)` 与随后的 `[ OK ] ACPI` 直接矛盾 | 改为"legacy BIOS 区域没有 RSDP（其它引导通道可能提供）"，由 loader 交接日志接上                                               |

---

## 三、验证矩阵

| 场景                                      | 结果                                    |
| --------------------------------------- | ------------------------------------- |
| 自研 loader + OVMF，`-smp 1`               | 启动到登录界面（`EFI_BOOT_OK`）                |
| 自研 loader + OVMF，`-smp 4`，原地 ACPI       | **208/208**，`detected 4 CPU(s)`       |
| 自研 loader + OVMF，`-smp 4`，强制重定位         | **208/208**，校验和通过                     |
| OVMF + GRUB（ISO）                        | 208/208                               |
| BIOS（SeaBIOS + GRUB）`-smp 1` / `-smp 8` | PASS                                  |
| 构建                                      | `make uefi` 0 警告；`WERROR=1` 内核构建 0 警告 |

---

## 四、仍未做（如实列出）

| 项                                                  | 原因                                                                              |
| -------------------------------------------------- | ------------------------------------------------------------------------------- |
| UEFI Runtime Services 交接（`SetVirtualAddressMap` 等） | 内核没有 runtime 调用层，交了也没人用；属独立子系统                                                  |
| EFI 图形输出协议（GOP）在真机 24bpp 下的像素格式                    | loader 已传 mask/位置与 bpp，内核 `console_init_fb` 仍按 32bpp 写（见 v4.7.5 报告 §6.6），是内核侧问题 |
| Secure Boot / 签名加载                                 | 需要密钥管理与 `EFI_SECURITY_ARCH` 协议，超出本轮范围                                           |
| 多 ESP / 多路径回退                                      | 目前只打开加载自身的那一个卷                                                                  |
| 真机验证                                               | 仍只有 OVMF；LIMITATIONS 的"未在实体固件验证"保持不变                                            |

> 说明：ACPI 交接只搬 MADT 与 FADT。MADT 里引用的 LAPIC/IOAPIC 是 MMIO 物理地址，  
> 内核按地址直接访问，不需要再搬别的表；DSDT/SSDT 等 AML 表本内核不解析。
