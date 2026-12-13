/*
 * main.c - Kernel entry point with styled boot sequence
 *
 * Uses theme.h design tokens for all visual elements.
 * Layout follows AuroraOS Visual Aesthetics Design Specification §6.1.
 */
#include "include/print.h"
#include "include/kstdio.h"
#include "vfs.h"  /* FIXED (v4.4.2): BUILD-04 — for vfs_mount */
#include "include/theme.h"
#include "include/version.h"
#include "include/net.h"
#include "netdev.h"  /* FIXED (v4.5.2): R-02 — netdev_get_first() for the
                      * virtio-net init status (no NIC => not "OK") */
#include "include/fat32.h"
#include "layout.h"
#include "mem.h"
#include "sched.h"
#include "include/pit.h"
#include "include/idt.h"
#include "include/gdt.h"
#include "include/log.h"
#include "console.h"
#include "shell.h"
#include "pagetable.h"
#include "syscall.h"
#include "fs.h"
#include "smp.h"
#include "acpi.h"
#include "block_dev.h"
#include "perf.h"
#include "sysctl.h"
#include "procfs.h"
#include "stack_protect.h"
#include "aslr.h"
#include "module.h"
#include "mb2_modules.h"   /* S6: Multiboot2 module -> squashfs0 block device */
#include "rtc.h"
#include "cmdline.h"
#include "include/panic.h"
#include "drm.h"
#include "include/gui.h"
#include "nvme.h"
#include "kgdb.h"
#include "pci.h"
#include "virtio.h"  /* FIXED (v4.5.0): P1-DEADLINKS */
#include "usb/xhci.h"
#include "usb/hid.h"
#include "fb_format.h"
#include "vbe.h"          /* M8: Bochs VBE DISPI 16bpp mode switch */
#include "efi_runtime.h"
#include "../boot/boot_info.h"

/* ================================================================
 * Global Theme State (defined in theme.h)
 * ================================================================ */
int g_theme_mode      = THEME_DARK;
int g_reduced_motion  = 0;
int g_anim_enabled    = 1;

/*
 * FIXED (v4.4.5): P3-03 — Driver error recovery: count failures,
 * log diagnostics.  Previously all drivers silently skipped on
 * failure without any diagnostic information.
 *
 * FIXED (v4.5.2): R-02 — the counters were permanently zero and every
 * driver printed OK regardless of reality: on QEMU's default machine
 * (no NVMe, no xHCI, no virtio-blk) the log claimed "NVMe OK",
 * "xHCI USB OK" and "virtio-blk OK", and "driver: init complete
 * (0 errors, 0 skipped)" never changed.  Driver init now reports the
 * driver's own outcome:
 *
 *   DRV_STATUS_READY  (1)  : subsystem initialized and usable -> [  OK  ]
 *   DRV_STATUS_ABSENT (0)  : no matching hardware             -> [ WARN ] (never OK)
 *   DRV_STATUS_FAILED (-1) : hardware matched, init failed    -> [ FAIL ]
 *
 * Each driver records its outcome in <driver>_get_status() (defined in the
 * driver translation unit: nvme.c, virtio_blk.c, usb/xhci.c).  Those
 * prototypes are declared locally here because the driver headers are
 * outside this fix's write scope; the status ABI is the three values above.
 */
#define DRV_STATUS_FAILED  (-1)
#define DRV_STATUS_ABSENT    0
#define DRV_STATUS_READY     1

extern int nvme_get_status(void);
extern int virtio_blk_get_status(void);
extern int xhci_get_status(void);

static int g_driver_init_ok     = 0;   /* DRV_STATUS_READY  */
static int g_driver_init_absent = 0;   /* DRV_STATUS_ABSENT */
static int g_driver_init_failed = 0;   /* DRV_STATUS_FAILED */

/* Report one driver's REAL outcome: serial log + console status + counters. */
#define DRIVER_REPORT(name, status, ok_msg, absent_msg, fail_msg) do { \
    int _drv_st = (status); \
    if (_drv_st == DRV_STATUS_READY) { \
        log_printf(LOG_LEVEL_INFO, "driver: %s ready\n", (name)); \
        console_status_ok(ok_msg); \
        g_driver_init_ok++; \
    } else if (_drv_st == DRV_STATUS_ABSENT) { \
        log_printf(LOG_LEVEL_INFO, \
                   "driver: %s absent (no matching hardware)\n", (name)); \
        console_status_warn(absent_msg); \
        g_driver_init_absent++; \
    } else { \
        log_printf(LOG_LEVEL_ERR, "driver: %s FAILED\n", (name)); \
        console_status_error(fail_msg); \
        g_driver_init_failed++; \
    } \
} while (0)

/* Run a driver's init entry point, then report its own status query. */
#define DRIVER_INIT(name, init_fn, status_fn, ok_msg, absent_msg, fail_msg) do { \
    log_printf(LOG_LEVEL_INFO, "driver: initializing %s...\n", (name)); \
    (init_fn)(); \
    DRIVER_REPORT(name, (status_fn)(), ok_msg, absent_msg, fail_msg); \
} while (0)

/*
 * FIXED (v4.5.2): R-02 — status shims.
 *
 * hid_init() and virtio_net_init() live in translation units owned by
 * parallel work, so their outcome is inferred from the kernel state they
 * produce (an enumerated USB device / a registered netdev) rather than from
 * a new driver API.  PCI and ACPI are inferred from their own exported
 * queries.  None of these may report READY without evidence.
 */
static int g_pci_device_count = 0;

static int pci_probe_status(void) {
    int n = 0;
    for (struct pci_device *d = pci_get_device_list(); d; d = d->next) n++;
    g_pci_device_count = n;
    /* Every PCI machine has at least a host bridge; zero enumerated devices
     * means the enumeration itself failed. */
    return n > 0 ? DRV_STATUS_READY : DRV_STATUS_FAILED;
}

static int hid_probe_status(void) {
    /* No USB device enumerated => nothing for the HID layer to drive. */
    return usb_device_list() ? DRV_STATUS_READY : DRV_STATUS_ABSENT;
}

static int virtio_net_probe_status(void) {
    /* No netdev registered => the NIC probe found nothing. */
    return netdev_get_first() ? DRV_STATUS_READY : DRV_STATUS_ABSENT;
}

static int acpi_probe_status(void) {
    if (!acpi_get_rsdp()) return DRV_STATUS_ABSENT;   /* no RSDP on this firmware */
    if (!acpi_get_madt() || !acpi_find_table("FACP")) return DRV_STATUS_FAILED;
    return DRV_STATUS_READY;
}

#define AURORA_COPY     "(c) 2026 AuroraOS Contributors — MIT License"

/* ================================================================
 * Boot banner — Aurora (northern lights) themed ASCII logo
 * ================================================================ */
static const char *logo[] = {
    "   .  *  ~  .  *  ~  .  *  ~  .  *  ~  .  *  ~  .",
    "  *                                               *",
    " ~         A   U   R   O   R   A   O  S          ~",
    "  *                                               *",
    "   ~  *  .  ~  *  .  ~  *  .  ~  *  .  ~  *  .  ~",
    NULL
};

static const char *logo_title[] = {
    "",
    "    A Self-Built x86_64 Operating System",
    NULL
};

static void boot_print_logo(void) {
    /* Top decorative line */
    console_write_ansi(BOOT_LOGO_SHADOW);
    console_draw_hr(SEP_DOT);
    console_write_ansi(SGR_RESET);
    console_vpad(1);

    /* Logo */
    for (int i = 0; logo[i]; ++i) {
        console_write_ansi(BOOT_LOGO_COLOR);
        console_write_centered(logo[i]);
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    }

    /* Subtitle */
    for (int i = 0; logo_title[i]; ++i) {
        console_write_ansi(CLR_MUTED);
        console_write_centered(logo_title[i]);
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    }

    console_vpad(1);

    /* Version / Build info in a compact box */
    console_write_ansi(BOOT_VERSION_COLOR);
    console_write_centered(AURORAOS_VERSION);
    console_write_ansi(SGR_RESET);
    console_putc('\n');

    console_write_ansi(BOOT_BUILD_COLOR);
    console_write_centered(AURORAOS_FULL_VERSION);
    console_write_ansi(SGR_RESET);
    console_putc('\n');

    console_write_ansi(CLR_MUTED);
    console_write_centered(AURORA_COPY);
    console_write_ansi(SGR_RESET);
    console_putc('\n');

    console_vpad(1);
    /* Bottom decorative line */
    console_write_ansi(BOOT_LOGO_SHADOW);
    console_draw_hr(SEP_DOT);
    console_write_ansi(SGR_RESET);
    console_putc('\n');
}

/* ================================================================
 * Demo GUI windows (opt-in)
 *
 * FIXED (v4.6.0): RPT-§15.5 — the demo windows and the two demo tasks
 * used to be unconditional steps of the production boot path.  They are
 * an interactive demonstration, not a boot requirement, so they now run
 * only when the kernel command line contains the `demo` flag
 * (e.g. GRUB: `linux /boot/auroraos.elf demo`).  The shell task itself
 * remains part of the normal boot: it is the system console.
 * ================================================================ */
static void bootstrap_demo_windows(void) {
    struct drm_window *shell_win = drm_window_create(50, 50, 400, 300, "Shell");
    struct drm_window *welcome_win = drm_window_create(200, 150, 350, 200, "Welcome");

    if (welcome_win) {
        void *fb = drm_window_get_fb(welcome_win);
        if (fb) {
            drm_fill_rect(fb, welcome_win->width * 4, 0, 0,
                          welcome_win->width, welcome_win->height, 0x003E2E2E);
            drm_fill_rect(fb, welcome_win->width * 4, 20, 30,
                          welcome_win->width - 40, 40, 0x002E3E5E);
            drm_fill_rect(fb, welcome_win->width * 4, 20, 90,
                          welcome_win->width - 40, 80, 0x003E2E4E);
        }
        drm_window_mark_dirty(welcome_win);
    }

    if (shell_win) {
        void *fb = drm_window_get_fb(shell_win);
        if (fb) {
            drm_fill_rect(fb, shell_win->width * 4, 0, 0,
                          shell_win->width, shell_win->height, 0x002E2E3E);
            drm_fill_rect(fb, shell_win->width * 4, 10, 10,
                          shell_win->width - 20, 20, 0x003E3E5E);
            drm_fill_rect(fb, shell_win->width * 4, 10, 40,
                          shell_win->width - 20, shell_win->height - 50, 0x002E3E3E);
        }
        drm_window_mark_dirty(shell_win);
    }

    if (welcome_win) drm_window_raise(welcome_win);
}

/* ================================================================
 * Bootstrap task — runs post-init code in a proper task context
 *
 * FIXED (v4.3.9): BOOT-06 — Previously kernel_main() called yield()
 * (which calls schedule()) directly from the idle task context.
 * The idle task should not call schedule() because it IS the idle
 * task.  Now the post-init work runs in a dedicated bootstrap task,
 * and kernel_main() enters a pure idle loop after creating it.
 * ================================================================ */
static void bootstrap_task(void) {
    /* === Phase 4: Self-test & Launch === */
    kernel_selftest();

    /* FIXED (v4.6.0): RPT-§15.5 — demonstration UI is opt-in (`demo`
     * kernel cmdline flag), not a side effect of every boot. */
    if (cmdline_has_flag("demo")) {
        bootstrap_demo_windows();
        drm_compositor_render();
        drm_compositor_swap();
        log_printf(LOG_LEVEL_INFO, "demo: GUI windows created (cmdline flag `demo`)\n");
    }

    /* The interactive shell is the system console: always started. */
    create_task(shell_main);

    /* Bootstrap task done — exit so the idle task takes over */
    do_exit_current(0);
}

/* ================================================================
 * kernel_main — Boot sequence with visual status reporting
 *
 * @magic:    Multiboot magic (0x2BADB002 for MB1, 0x36d76289 for MB2)
 * @mb_info:  Multiboot info structure pointer (physical address)
 * @kaslr:    L1 — slide the boot stub applied to the kernel image, in bytes
 *            (0 when the stub had no usable window).  The UEFI loader passes
 *            the same value through uefi_kernel_entry().
 * ================================================================ */
void kernel_main(uint32_t magic, void *mb_info, uint64_t kaslr, uint64_t relocs) {
    /* L1: record the KASLR slide before anything derives an address from a
     * link-time symbol.  mem_init() in particular reserves the kernel's
     * physical footprint, which moved with the image. */
    kaslr_set_slide(kaslr);
    /* The UEFI loader applies .rela.dyn itself and reports the count here;
     * the Multiboot stub leaves its own counters in .bootstub (relocs = 0). */
    if (relocs) kaslr_set_relocations(relocs, 0);

    /* FIXED (v4.5.0): P3-MAGIC — validate the boot magic.  Previously any
     * non-UEFI value was silently treated as Multiboot (audit finding).
     * Accept MB1 (0x2BADB002), MB2 (0x36d76289) and the UEFI handoff. */
    if (magic != UEFI_BOOT_MAGIC && magic != 0x2BADB002 && magic != 0x36d76289) {
        serial_init();
        printk("kernel_main: bad boot magic — halting\n");
        for (;;) asm volatile ("hlt");
    }

    /* Detect UEFI boot vs Multiboot boot */
    int is_uefi = (magic == UEFI_BOOT_MAGIC);
    struct uefi_boot_info *uefi_bi = (void *)0;
    if (is_uefi) {
        uefi_bi = (struct uefi_boot_info *)mb_info;
    }

    /* Early serial init — must be first for panic messages */
    serial_init();
    log_set_level(LOG_LEVEL_DEBUG);  /* Enable debug logging during boot */

    /* Stack protector must be initialized before any C code with stack arrays */
    stack_protect_init();

    /* Initialize kernel command line.
     * FIXED (v4.6.0): RPT-§15.5 — seed a default, then replace it with the
     * REAL bootloader command line.  The old code always installed the
     * following literal string, so every GRUB/UEFI `linux ... foo=bar`
     * option was silently ignored (a documented-but-dead feature). */
    cmdline_init("auroraos console=tty0 root=/dev/ram0 quiet");
    if (!is_uefi) {
        cmdline_parse_multiboot(magic, mb_info);
    }
    /*
     * S6: capture the Multiboot2 module list now, before phys_mem_init() can
     * hand the loader's module memory to the page allocator.  The squashfs
     * image is copied into a static kernel buffer here; it is published as
     * the "squashfs0" block device later, right before fs_init().
     */
    mb2_modules_capture(magic, mb_info);
    log_printf(LOG_LEVEL_INFO, "kernel cmdline: %s\n", cmdline_get());

    /* FIXED (v4.5.1): P0-LOG-LEVEL — DEBUG is fine for early boot (no
     * scheduler yet), but keeping it on past scheduler start floods the
     * 115200-baud serial with per-tick rbtree/switch traces (~160 KB/s
     * vs ~11.5 KB/s line rate).  The whole output timeline then lags by
     * minutes and user-task prints appear "lost".  Drop to INFO unless
     * the kernel cmdline explicitly asks for more: loglevel=0..3
     * (0=ERR 1=WARN 2=INFO 3=DEBUG). */
    {
        const char *ll = cmdline_get_option("loglevel");
        int level = LOG_LEVEL_INFO;
        if (ll) {
            int n = 0;
            for (const char *p = ll; *p >= '0' && *p <= '9'; p++)
                n = n * 10 + (*p - '0');
            if (n >= LOG_LEVEL_ERR && n <= LOG_LEVEL_DEBUG)
                level = n;
        }
        log_set_level(level);
    }

    /* === Phase 1: Boot Splash Screen === */
    struct fb_format fb_fmt;
    /*
     * M8: two framebuffer sources.
     *   - UEFI: the loader publishes the GOP mode (32bpp on OVMF).
     *   - BIOS/GRUB: the Multiboot2 framebuffer tag.  GRUB only emits it
     *     when a video mode is requested (`set gfxpayload=...x24`), and
     *     QEMU's VBE then hands over a REAL 24/16bpp linear framebuffer —
     *     the only way to exercise those pixel paths on real scanout, since
     *     OVMF's GOP is 32bpp only.
     */
    struct mb2_fb_info mb2fb;
    int mb2_fb_ok = 0;
    if (!is_uefi) {
        mb2_fb_ok = mb2_framebuffer_capture(magic, mb_info, &mb2fb);
    }

    void    *fb_addr   = NULL;
    uint32_t fb_w = 0, fb_h = 0, fb_pitch = 0;
    uint32_t fb_bpp = 0, fb_pf = 0;
    uint32_t fb_rs = 0, fb_rp = 0, fb_gs = 0, fb_gp = 0, fb_bs = 0, fb_bp = 0;

    if (is_uefi && uefi_bi->fb_valid) {
        fb_addr  = (void *)(uintptr_t)uefi_bi->fb_addr;
        fb_w     = uefi_bi->fb_width;
        fb_h     = uefi_bi->fb_height;
        fb_pitch = uefi_bi->fb_pitch;
        fb_bpp   = uefi_bi->fb_bpp;
        fb_pf    = uefi_bi->fb_pixel_format;
        fb_rs = uefi_bi->fb_red_mask_size;   fb_rp = uefi_bi->fb_red_mask_pos;
        fb_gs = uefi_bi->fb_green_mask_size; fb_gp = uefi_bi->fb_green_mask_pos;
        fb_bs = uefi_bi->fb_blue_mask_size;  fb_bp = uefi_bi->fb_blue_mask_pos;
    } else if (mb2_fb_ok) {
        /* The physical VBE framebuffer (QEMU: 0xFD000000) is not in the
         * 1 GiB identity map; reach it through the M9 kernel window. */
        fb_addr = kernel_window_ptr(mb2fb.addr);
        if (!fb_addr) {
            log_printf(LOG_LEVEL_WARN,
                       "fb: Multiboot2 framebuffer 0x%llx is above the 4 GiB "
                       "window; falling back to the text console\n",
                       (unsigned long long)mb2fb.addr);
            mb2_fb_ok = 0;
        } else {
            fb_w = mb2fb.width;   fb_h = mb2fb.height;
            fb_pitch = mb2fb.pitch; fb_bpp = mb2fb.bpp;
            /*
             * M8 FIX (1.0): MB2's framebuffer tag type 1 means "RGB with
             * explicit channel masks" — it is NOT the GOP pixel-format enum.
             * Passing 1 here made fb_format_init() replace the real masks
             * with the fixed 8:8:8 "BGR reserved" layout.  That is harmless
             * at 24bpp (the VBE layout happens to be identical) but impossible
             * at 16bpp: 8-bit channels at bit 16/8/0 do not fit in 16 bits, so
             * fb_format_valid() rejected the descriptor and console_init_fb()
             * silently fell back to the VGA text console (black scanout in the
             * 16bpp DISPI mode).  The masks the firmware published are real,
             * so describe them as such.
             */
            fb_pf = FB_PIXEL_BITMASK;
            fb_rs = mb2fb.red_size;   fb_rp = mb2fb.red_pos;
            fb_gs = mb2fb.green_size; fb_gp = mb2fb.green_pos;
            fb_bs = mb2fb.blue_size;  fb_bp = mb2fb.blue_pos;
        }
    }

    int have_fb = (fb_addr != NULL);

    /*
     * M8 (1.0): opt-in real 16bpp scanout.
     *
     * GRUB's VBE mode request refuses 16bpp on QEMU (`set
     * gfxpayload=...x16` comes back 24bpp), so the kernel's RGB565 pixel path
     * had no real scanout to prove itself on — the acceptance report listed
     * that as M8 "partial".  The pixel format belongs to the display
     * controller, and QEMU's stdvga exposes the Bochs VBE DISPI registers:
     * with `vbe16` on the kernel command line the kernel programs a real
     * 1024x768 RGB565 mode itself and renders into it.  The DISPI LFB window
     * is the same PCI BAR GRUB already reported, so the existing mapping in
     * the 4 GiB kernel window stays valid.
     *
     * Opt-in on purpose: the default boot keeps whatever mode GRUB set, so
     * the GUI/screenshot acceptance tests (fixed pixel coordinates) do not
     * depend on this switch.
     */
    if (!is_uefi && mb2_fb_ok && have_fb && cmdline_has_flag("vbe16")) {
        uint32_t vbe_pitch = 0;
        if (vbe_bochs_set_mode(1024, 768, 16, &vbe_pitch) == 0) {
            fb_w = 1024;
            fb_h = 768;
            fb_bpp = 16;
            fb_pitch = vbe_pitch;
            fb_rs = 5; fb_rp = 11;    /* RGB565 */
            fb_gs = 6; fb_gp = 5;
            fb_bs = 5; fb_bp = 0;
            log_printf(LOG_LEVEL_INFO,
                       "vbe: DISPI mode 1024x768x16 programmed (pitch=%u, RGB565 "
                       "R5@11 G6@5 B5@0)\n", vbe_pitch);
        } else {
            log_printf(LOG_LEVEL_WARN,
                       "vbe: 16bpp DISPI switch unavailable; keeping GRUB's "
                       "%ux%u %ubpp mode\n", fb_w, fb_h, fb_bpp);
        }
    }

    if (have_fb) {
        log_printf(LOG_LEVEL_INFO,
                   "fb: console on %ux%u %ubpp (pitch=%u, %s)\n",
                   fb_w, fb_h, fb_bpp, fb_pitch,
                   is_uefi ? "UEFI GOP" : "Multiboot2/VBE");
        fb_format_init(&fb_fmt, (uint64_t)(uintptr_t)fb_addr, fb_w, fb_h, fb_pitch, fb_bpp, fb_pf,
                       fb_rs, fb_rp, fb_gs, fb_gp, fb_bs, fb_bp);
        console_init_fb((uint64_t)(uintptr_t)fb_addr, fb_w, fb_h, fb_pitch, fb_bpp, fb_pf,
                        fb_rs, fb_rp, fb_gs, fb_gp, fb_bs, fb_bp);
    } else {
        console_init();
    }
    console_clear();
    console_hide_cursor();

    /* Initialize DRM/KMS with UEFI GOP framebuffer if available */
    if (have_fb) {
        drm_init_gop(&fb_fmt);
    } else {
        drm_init();
    }

    /* GUI (v4.2.6) — Initialize compositor and input subsystem */
    drm_compositor_init();
    gui_syscall_init();      /* L3: windowing syscalls for user programs */
    drm_input_init();

    /* Center logo vertically: 5 logo + 2 subtitle + 1 top-pad + 1 top-sep + 3 version + 1 bot-pad + 1 bot-sep = 15 */
    console_vcenter(15);
    boot_print_logo();

    /* Mirror logo to serial for remote verification */
    printk("\n");
    for (int i = 0; logo[i]; ++i) {
        printk(logo[i]);
        printk("\n");
    }
    printk(AURORAOS_VERSION);
    printk("\n");
    printk(AURORAOS_FULL_VERSION);
    printk("\n\n");

    console_show_cursor();

    /* === Phase 2: Hardware Initialization (with progress) === */
    console_write_ansi(BOOT_STAGE_LABEL);
    console_write_centered("Initializing system...");
    console_write_ansi(SGR_RESET);
    console_vpad(1);

    /*
     * FIXED (v4.6.0): RPT-§15.5 — boot_total was 25 while this function
     * issues 30 BOOT_STEP() calls, so the progress bar displayed 120%.
     * Keep the total equal to the number of steps and clamp the computed
     * percentage defensively (a step added later must never overflow it).
     */
    int boot_step = 0, boot_total = 30;
    #define BOOT_STEP() do { \
        boot_step++; \
        int _pct = boot_step * 100 / boot_total; \
        if (_pct > 100) _pct = 100; \
        console_write_ansi(BOOT_PROGRESS_FILL); \
        console_draw_progress_bar_styled(_pct, 40, \
            BOOT_PROGRESS_FILL, BOOT_PROGRESS_BG, CLR_MUTED, BOOT_PROGRESS_FILL); \
        console_write_ansi(SGR_RESET); \
        console_putc('\n'); \
    } while(0)

    console_status_ok("Serial port (COM1 115200 8N1)");
    BOOT_STEP();

    /* Physical memory — auto-detects Multiboot1 or Multiboot2 */
    uint64_t mem_mb = 64;
    if (is_uefi) {
        phys_mem_init_uefi(uefi_bi);
    } else {
        phys_mem_init(mb_info);
    }
    {
        uint64_t total, free, used;
        mem_get_stats(&total, &free, &used);
        mem_mb = total / (1024 * 1024);
    }
    console_write_ansi(BOOT_OK_FG);
    console_write(STATUS_OK_STR);
    console_write_ansi(SGR_RESET);
    console_write(" Physical memory: ");
    {
        char buf[16];
        uitoa(mem_mb, buf, sizeof(buf));
        console_write(buf);
        console_write(" MiB\n");
    }
    BOOT_STEP();

    slab_init();
    console_status_ok("Slab allocator (8 size classes)");
    BOOT_STEP();

    /* System V swap: reserved backing store for page-out/page-in. */
    {
        extern int swap_init(void);
        if (swap_init() == 0)
            console_status_ok("Swap (64 slots, 256 KiB backing store)");
        else
            console_status_ok("Swap disabled (no backing store)");
    }
    BOOT_STEP();

    aslr_init();
    console_write_ansi(BOOT_OK_FG);
    console_write(STATUS_OK_STR);
    console_write_ansi(SGR_RESET);
    console_putc(' ');
    console_write("ASLR initialized (");
    console_write(aslr_prng_name());
    console_write(")");
    console_putc('\n');
    BOOT_STEP();

    /*
     * L1: KASLR is applied by the boot stub (entry.S for the Multiboot path,
     * uefi_kernel_entry + the loader for the UEFI path), not by kaslr_init().
     * The banner therefore reports the *actual* slide from the boot
     * argument, including the relocation statistics, and only degrades to a
     * warning when the stub genuinely could not relocate.
     */
    kaslr_init();
    if (kaslr_get_slide()) {
        console_status_ok("KASLR: PIE kernel relocated to a randomized base");
    } else {
        console_status_warn("KASLR: not applied (no usable relocation window)");
    }
    BOOT_STEP();

    page_table_init();
    console_status_ok("Page tables (4-level, NX enabled)");
    BOOT_STEP();

    /*
     * FIXED (v4.7.9): adopt the UEFI Runtime Services handoff.
     *
     * The self-written loader keeps the runtime table alive across
     * ExitBootServices(), calls SetVirtualAddressMap() with an identity
     * virtual map and publishes the table plus every EfiRuntimeServices
     * code/data range in uefi_boot_info v3.  The loader only hands the table
     * over when every runtime range is inside the 0..1 GiB kernel identity
     * subtree that all exec() address spaces carry, so the calls are safe
     * from task context too (shutdown/reset can run while a user PML4 is
     * active).  GetTime, GetVariable and ResetSystem are wired from here on.
     * Guarded by the version check: a v1/v2 loader never wrote this tail.
     */
    if (is_uefi && uefi_bi && uefi_bi->version >= 3) {
        efi_runtime_init(uefi_bi);
    }

    /*
     * FIXED (v4.7.9): log the loader's image-authentication verdict.  The
     * loader refuses to hand off when enforcement is active and the kernel
     * signature does not verify, so reaching this line with sb_policy=1
     * means sb_verified=1; anything else is reported instead of assumed.
     */
    if (is_uefi && uefi_bi && uefi_bi->version >= 3 && uefi_bi->sb_policy) {
        log_printf(uefi_bi->sb_verified ? LOG_LEVEL_INFO : LOG_LEVEL_ERR,
                   "uefi: Secure Boot policy active, kernel image signature %s\n",
                   uefi_bi->sb_verified ? "verified" : "NOT verified");
    }
    /* L5: always report the firmware's Secure Boot state, not just when the
     * loader enforced a policy.  This is the only line that distinguishes
     * "firmware verified the loader" from "Secure Boot is off", which is
     * exactly what the Secure Boot acceptance script greps for. */
    if (is_uefi && uefi_bi && uefi_bi->version >= 3) {
        log_printf(LOG_LEVEL_INFO,
                   "uefi: secureboot=%u policy=%u kernel_sig=%u reason=%u\n",
                   uefi_bi->secure_boot, uefi_bi->sb_policy,
                   uefi_bi->sb_verified, uefi_bi->sb_fail_reason);
    }

    /*
     * FIXED (v4.5.1): P0-GDT-USER — The boot GDT from entry.S has only
     * null/kernel-code/kernel-data entries.  User mode (iretq to ring
     * 3), IST-based double-fault handling and the TSS all require the
     * full GDT from arch/x86_64/gdt.S.  load_gdt() was never called,
     * so the first user task (#GP at enter_user's iretq, error code
     * 0x18 = selector index 3 beyond the 3-entry boot GDT) crashed
     * the kernel.
     */
    load_gdt();
    console_status_ok("GDT (user segments + TSS + IST)");
    BOOT_STEP();

    /*
     * Initialize ACPI subsystem after memory and page tables are ready.
     * ACPI discovers RSDP, parses RSDT/XSDT, caches MADT and FADT.
     * This must be called before smp_init() which uses MADT data.
     *
     * FIXED (v4.5.2): R-02 — this used to print "[  OK  ] ACPI (MADT + FADT
     * parsed)" unconditionally, so on UEFI the line "acpi: no RSDP found
     * (ACPI unavailable)" was immediately followed by an OK for the same
     * subsystem.  The status now comes from what acpi_init() actually
     * cached: no RSDP => absent (WARN), RSDP but no MADT/FADT => FAILED.
     */
    log_printf(LOG_LEVEL_INFO, "driver: initializing ACPI...\n");
    acpi_init();
    /*
     * FIXED (v4.7.8): the self-written EFI loader now publishes the RSDP it
     * found in the EFI configuration table (relocating it below 1 GiB when
     * the firmware keeps it higher).  acpi_init() only scans the legacy
     * BIOS areas and therefore finds nothing under UEFI, so adopt the
     * loader's table here — otherwise MADT is missing and a -smp 4 boot
     * runs on a single CPU.
     */
    if (is_uefi && uefi_bi) {
        /*
         * FIXED (v4.7.8): state which loader protocol we are talking.
         * boot_info grew in v4.7.8 (mmap[] 256 -> 512 entries plus the ACPI
         * handoff), so a stale BOOTX64.EFI paired with a new kernel would
         * misread the structure.  Say so instead of silently misparsing.
         */
        if (uefi_bi->version != UEFI_BOOT_INFO_VERSION) {
            log_printf(LOG_LEVEL_WARN,
                       "uefi: boot_info version %u, kernel expects %u "
                       "(rebuild BOOTX64.EFI and kernel.elf together)\n",
                       (unsigned)uefi_bi->version,
                       (unsigned)UEFI_BOOT_INFO_VERSION);
        } else {
            log_printf(LOG_LEVEL_INFO, "uefi: boot_info v%u (%u mmap entries)\n",
                       (unsigned)uefi_bi->version,
                       (unsigned)uefi_bi->mmap_num_entries);
        }
    }
    if (is_uefi && uefi_bi && uefi_bi->acpi_rsdp && !acpi_get_rsdp()) {
        struct acpi_madt *m = acpi_adopt_rsdp(
            (struct rsdp_descriptor *)(uintptr_t)uefi_bi->acpi_rsdp);
        log_printf(LOG_LEVEL_INFO,
                   "acpi: adopted the loader RSDP (payload=%s, madt=%s)\n",
                   uefi_bi->acpi_rsdp_copied ? "relocated" : "in place",
                   m ? "found" : "missing");
    }
    if (is_uefi && uefi_bi && uefi_bi->mmap_truncated) {
        log_printf(LOG_LEVEL_WARN,
                   "phys_mem: UEFI memory map was truncated by the loader; "
                   "some reserved regions may be treated as free\n");
    }
    /*
     * NOTE (R-02, v4.5.2): the ABSENT text must not claim the firmware has no
     * RSDP — under the GRUB/OVMF path the RSDP is reachable through the
     * Multiboot2 ACPI tag (smp_init logs "smp: found RSDP via Multiboot2
     * tag" while acpi_init()'s own legacy BIOS-area scan finds nothing).
     * State only what this subsystem verified: its scan found no RSDP, so
     * MADT/FADT were not parsed and ACPI-dependent features (S5 shutdown,
     * FADT reset) are unavailable.
     */
    DRIVER_REPORT("ACPI", acpi_probe_status(),
                  "ACPI (MADT + FADT parsed)",
                  "ACPI unavailable (acpi_init found no RSDP)",
                  "ACPI incomplete (RSDP found, MADT/FADT missing)");
    BOOT_STEP();

    printk_console_ready();

    /* === Phase 3: Kernel Subsystems ===
     *
     * FIXED (v4.3.9): BOOT-09 — IDT must be initialized before any STI.
     * The boot sequence is:
     *   1. scheduler_init() — no STI
     *   2. syscall_init()   — no STI
     *   3. irq_init()       — sets up IDT gates, load_idt(), PIC remap,
     *                         then STI at the end.  This is the FIRST
     *                         STI in the kernel boot sequence.
     *   4. smp_init()       — after IDT is ready
     *   5. pit_init()       — after IDT is ready
     *
     * All STI instructions in sched.c (sti;hlt paths) are only reached
     * after irq_init() has enabled interrupts.  No STI exists in the
     * boot entry (entry.S) or early init code. */
    printk("scheduler_init...\n");
    scheduler_init();
    printk("scheduler_init done\n");
    console_status_ok("Scheduler (vruntime RB + idle task + PID bitmap)");
    BOOT_STEP();

    printk("syscall_init...\n");
    syscall_init();
    printk("syscall_init done\n");
    console_status_ok("SYSCALL/SYSRET MSRs configured");
    BOOT_STEP();

    printk("irq_init...\n");
    irq_init();
    printk("irq_init done\n");
    console_status_ok("IDT + PIC remap + keyboard driver");
    BOOT_STEP();

    /*
     * Initialize SMP after IRQ system is ready.
     * This parses ACPI MADT, detects CPUs, and starts APs.
     * Falls back to single-CPU mode if no ACPI/MADT found.
     */
    printk("smp_init...\n");
    /* FIXED (v4.5.0): P2-UEFI-SMP — under UEFI boot, mb_info is actually
     * the uefi_boot_info pointer.  smp_init() parses it as a Multiboot2
     * structure and would read the UEFI magic (0xC0DEB007) as total_size,
     * walking ~3GB of garbage (audit finding).  Pass NULL on the UEFI
     * path so the RSDP comes from acpi_get_rsdp() only. */
    smp_init(is_uefi ? NULL : mb_info);
    printk("smp_init done\n");
    console_status_ok("SMP (detected CPUs)");
    BOOT_STEP();

    /*
     * P0-2 (1.0): terminal input used to depend on the idle task running.
     * Route IRQ4 and enable the 16550 receive interrupt now that the I/O
     * APIC exists (smp_init() programs it) and the IDT gate is installed
     * (irq_init()).  console_poll_serial() stays as the pre-IRQ fallback.
     */
    console_serial_irq_init();
    console_status_ok("Console RX interrupt (COM1/IRQ4)");
    BOOT_STEP();

    /*
     * rodata_protect must be called AFTER irq_init() so that the IDT
     * is set up to handle any page faults that may occur during page
     * table modification (e.g., TLB shootdown, split_huge_page).
     * Without the IDT, a page fault during split_huge_page would
     * cause a triple fault and silent hang.
     */
    printk("rodata_protect...\n");
    rodata_protect();
    printk("rodata_protect done\n");
    console_status_ok("Read-only data segment");
    BOOT_STEP();

    /* FIXED (v4.5.0): P2-GUARD-PAGE — actually unmap the linker-reserved
     * guard page (audit finding: it was mapped, making the BSS-001 guard
     * page claim ineffective).  Must run after irq_init for the same
     * reason as rodata_protect (huge-page splits can fault). */
    printk("guard_page_unmap...\n");
    guard_page_unmap();
    printk("guard_page_unmap done\n");
    console_status_ok("Stack guard page unmapped");
    BOOT_STEP();

    /* KGDB (v4.2.6) - Initialize kernel debugger after IDT is set up.
     * FIXED (v4.5.2): R-10 — the status line used to hardcode "KGDB v4.2.6"
     * while the banner reports AURORAOS_VERSION, so one boot log carried two
     * different version claims.  The version now comes only from
     * include/version.h; the historical tag stays in the comment above. */
    kgdb_init();
    console_status_ok("KGDB (breakpoints, single-step, backtrace)");
    BOOT_STEP();

    pit_init(100);
    console_status_ok("PIT timer (100 Hz)");
    BOOT_STEP();

    rtc_init();
    console_status_ok("CMOS RTC driver");
    BOOT_STEP();

    perf_init();
    console_status_ok("Performance counters");
    BOOT_STEP();

    sysctl_init();
    console_status_ok("Sysctl interface");
    BOOT_STEP();

    /* PCI enumeration - must be called before any PCI driver */
    {
        log_printf(LOG_LEVEL_INFO, "driver: initializing PCI...\n");
        pci_init();
        int pci_st = pci_probe_status();
        log_printf(LOG_LEVEL_INFO, "PCI: %d device(s) enumerated\n",
                   g_pci_device_count);
        DRIVER_REPORT("PCI", pci_st,
                      "PCI bus enumeration",
                      "PCI: no devices enumerated",
                      "PCI bus enumeration FAILED");
    }
    BOOT_STEP();

    /* FIXED (v4.5.2): R-02 — status from the driver, not assumed. */
    DRIVER_INIT("NVMe", nvme_init, nvme_get_status,
                "NVMe driver (PCI enumeration)",
                "NVMe: no controller present",
                "NVMe driver FAILED (controller found, init failed)");
    BOOT_STEP();

    /* FIXED (v4.5.0): P1-DEADLINKS — virtio-blk had no caller; probe it
     * right after PCI enumeration so its block devices exist before the
     * filesystem layer mounts. */
    DRIVER_INIT("virtio-blk", virtio_blk_init, virtio_blk_get_status,
                "virtio-blk driver (PCI probe)",
                "virtio-blk: no block device present",
                "virtio-blk driver FAILED (device matched, init failed)");
    BOOT_STEP();

    /* USB (v4.2.6) - xHCI controller and HID driver */
    DRIVER_INIT("xHCI USB", xhci_init, xhci_get_status,
                "xHCI USB controller",
                "xHCI: no USB 3.0 controller present",
                "xHCI driver FAILED (controller found, init failed)");
    BOOT_STEP();

    /* FIXED (v4.5.2): R-02 — HID is only "OK" when a USB device exists. */
    DRIVER_INIT("HID", hid_init, hid_probe_status,
                "USB HID driver (keyboard/mouse)",
                "USB HID: no USB device present",
                "USB HID driver FAILED");
    BOOT_STEP();

    /* === Phase 3.5: File System === */
    /*
     * S6: publish the delivered squashfs image as a read-only block device
     * before the filesystem layer runs; fs.c mounts it at /squashfs when
     * block_dev_find("squashfs0") succeeds.  A boot without the module (e.g.
     * the UEFI loader path) simply does not register the device.
     */
    (void)mb2_squashfs_register();
    ramdisk_init(0);  /* FIXED (v4.7.0): 0 = default 1 MiB RAM disk (RAMDISK_MAX_BYTES); the comment said 16 MiB */
    fs_init();
    console_status_ok("VFS + RamFS mounted");
    BOOT_STEP();

    /*
     * L2: attach USB mass-storage devices now that the VFS exists (the
     * driver publishes /dev/sdN through the block layer and mounts a FAT32
     * volume at /mnt/usb).  Devices enumerated by xhci_init() earlier in
     * the boot are picked up here; hotplug goes through the same probe.
     */
    {
        extern int usb_storage_count(void);
        extern void usb_storage_probe_all(void);
        usb_storage_probe_all();
        int n = usb_storage_count();
        if (n > 0) {
            console_status_ok("USB mass storage (BOT/SCSI) attached");
        } else {
            console_status_warn("USB mass storage: no medium present");
        }
        BOOT_STEP();
    }

    module_init();
    console_status_ok("Module loader (kernel symbol table)");
    BOOT_STEP();

    /* === Phase 3.6: Network Stack === */
    /* FIXED (v4.5.1): P2-NET-ORDER — probe virtio-net BEFORE net_init so
     * eth0 is already in the netdev list when net_init walks it into the
     * net_ifs table.  Previously the NIC was probed after the stack came
     * up, so the stack ran with loopback only and DHCP had no NIC. */
    DRIVER_INIT("virtio-net", virtio_net_init, virtio_net_probe_status,
                "virtio-net driver (PCI probe)",
                "virtio-net: no virtio NIC present",
                "virtio-net driver FAILED");
    BOOT_STEP();

    net_init();
    console_status_ok("TCP/IP network stack (ARP/IPv4/ICMP/UDP/TCP)");

    /*
     * FIXED (v4.5.2): P2-DHCP-BOOTWAIT — give the async DHCP client a
     * bounded window to acquire an address before the network self-tests
     * run, so they exercise a real route instead of failing early.
     * net_poll() drives the state machine synchronously; interrupts are
     * already enabled and the 100 Hz PIT advances perf.uptime_ticks, so
     * the deadline is real.  schedule() is intentionally NOT called (the
     * bootstrap task does not exist yet) and the loop always terminates.
     */
    {
        uint64_t deadline = perf.uptime_ticks + 300;  /* <= ~3 s at 100 Hz */
        /*
         * FIXED (v4.7.2): the deadline was tick-based only.  The 2026-10-30
         * audit caught boots that stopped right after "dhcp: no DHCP server
         * ... giving up" and never printed the next progress step, with the
         * vCPU alive (a HMP pause/resume unblocked it).  If the LAPIC timer
         * stops delivering ticks in that window, uptime_ticks freezes and
         * this loop can never reach its deadline — a permanent boot hang.
         * A TSC-independent iteration cap guarantees progress; the warning
         * makes the lost-timer condition visible instead of silent.
         */
        uint64_t spins = 0;
        const uint64_t spin_cap = 400000000ULL;   /* ~seconds even on TCG */
        while (dhcp_is_active() && !dhcp_is_bound() &&
               perf.uptime_ticks < deadline) {
            net_poll();
            asm volatile ("pause" ::: "memory");
            if (++spins > spin_cap) {
                console_status_warn("DHCP wait hit the spin cap "
                                    "(timer stalled?) — continuing");
                break;
            }
        }
        if (dhcp_is_bound()) {
            console_status_ok("DHCP lease acquired");
        } else {
            /* Watchdog breadcrumb: narrows any future stall to this point. */
            console_status_warn("DHCP not bound; continuing boot (uptime ticks frozen?)");
        }
    }
    BOOT_STEP();

    /* === Phase 3.7: FAT32 Filesystem === */
    {
        /*
         * M6: try the RAM disk first (legacy demo image), then the first
         * virtio disk.  The old code only looked at ramdisk0, so on every
         * real boot the FAT32 branch was dead ("skipped (not a FAT32
         * image)" even when vda carried a FAT32 volume).  A non-FAT32 vda
         * (the ext2 root, for instance) fails the BPB check harmlessly.
         */
        struct block_device *fat32_bdev = block_dev_find("ramdisk0");
        struct super_block *fat32_sb = fat32_bdev ? fat32_mount(fat32_bdev) : NULL;
        if (!fat32_sb) {
            struct block_device *vda = block_dev_find("vda");
            if (vda) {
                fat32_bdev = vda;
                fat32_sb = fat32_mount(vda);
            }
        }
        if (fat32_bdev) {
            if (fat32_sb) {
                /*
                 * FIXED (v4.1.8): Check vfs_mount() return value.
                 * If mount fails, free the superblock to prevent
                 * memory leak. (C-6: mount error path memory leak)
                 */
                if (vfs_mount("/fat32", fat32_sb) < 0) {
                    log_printf(LOG_LEVEL_WARN, "FAT32 mount at /fat32 failed\n");
                    kfree(fat32_sb);
                    /* FIXED (v4.11.0): AUDIT-P2-7 — a failed mount is not a
                     * green "OK" status line. */
                    console_status_error("FAT32 mount failed");
                } else {
                    console_status_ok("FAT32 filesystem mounted at /fat32");
                }
            } else {
                /* FIXED (v4.11.0): AUDIT-P2-7 — skipped is a warning, not OK. */
                console_status_warn("FAT32 mount skipped (not a FAT32 image)");
            }
        } else {
            /* FIXED (v4.11.0): AUDIT-P2-7 — skipped is a warning, not OK. */
            console_status_warn("FAT32 mount skipped (no block device)");
        }
    }
    BOOT_STEP();

    /*
     * FIXED (v4.4.5): P3-03 — Driver init summary: report how many
     * drivers were initialized, skipped, or failed with errors.
     * FIXED (v4.5.2): R-02 — the old line printed two counters that were
     * never incremented ("0 errors, 0 skipped") while the log above it
     * claimed OK for absent hardware.  These three counters are now
     * incremented by DRIVER_REPORT() from real per-driver outcomes.
     */
    log_printf(LOG_LEVEL_INFO,
               "driver: init complete (%d ready, %d absent, %d failed)\n",
               g_driver_init_ok, g_driver_init_absent, g_driver_init_failed);

    #undef BOOT_STEP

    /* Boot complete indicator */
    console_vpad(1);
    console_write_ansi(BOOT_OK_FG);
    console_write_centered("[ System Ready ]");
    console_write_ansi(SGR_RESET);
    console_vpad(2);

    /* ================================================================
     * FIXED (v4.6.0): RPT-§15.3/§15.5 — the boot sequence completed, so
     * clear the persistent panic counter: the "halt after 3 consecutive
     * panics" loop breaker only counts panics that happen before a boot
     * managed to reach this point.
     * ================================================================ */
    {
        int previous = panic_get_boot_count();
        panic_reset_boot_count();
        if (previous > 0) {
            log_printf(LOG_LEVEL_INFO,
                       "panic: persistent counter cleared (previous boot had %d panic(s))\n",
                       previous);
        }
    }

    /* Separator */
    console_draw_hr(SEP_LINE);
    console_putc('\n');

    /* FIXED (v4.3.9): BOOT-06 — Create a bootstrap task instead of
     * calling schedule() directly from the idle task context.
     * The bootstrap task runs selftest, creates GUI windows, and
     * launches demo tasks.  kernel_main() enters the idle loop. */
    create_task(bootstrap_task);

    /* FIXED (v4.5.2): P2-ECHO-SERVER — start the in-guest echo service
     * (port 7 TCP+UDP) as a background task.  run.sh hostfwds host
     * tcp::5555/udp::5556 to guest port 7 so a host can reach it and
     * exercise the passive-open path (listen/accept/recvfrom).  Started
     * after bootstrap so it doesn't race boot-time lock nesting. */
    create_task(echo_server_task);

    /*
     * Idle loop: this task doubles as the device poller.
     *
     * P0-2 (1.0): the pollers run BEFORE schedule(), not after it.
     *
     * With the old order (schedule() first, pollers second) a CPU that was
     * handed to the idle task while another task was runnable went straight
     * back to that task from schedule() and never reached the pollers: the
     * "idle" round was wasted.  On a busy single-CPU machine the pollers
     * therefore ran only when nothing at all was runnable, and a task that
     * kept the CPU busy (the echo server's net_poll() loop) froze terminal
     * input, network receive and USB HID input for good — that was the S10
     * `-smp 1` failure.
     *
     * With the pollers first, every handover to the idle task services the
     * devices at least once, and schedule() at the end of the round either
     * hlt's (nothing runnable) or re-picks the task that yielded the CPU.
     * schedule() itself enforces the handover for a task that would
     * otherwise short-circuit back to itself (SCHED_SHORTCUT_BUDGET).
     *
     * The timer interrupt fires about every 10 ms; schedule_tick() sets
     * need_resched and the syscall return path (syscall_trap) calls
     * check_resched() — see syscall.c syscall_trap() for the preemption
     * checkpoint.
     */
    while (1) {
        /* FIXED (v4.5.0): P1-DEADLINKS — hid_poll() had no caller, so
         * USB HID input was never collected.  Poll the (non-blocking,
         * cheap) xHCI event ring whenever the CPU is otherwise idle —
         * which is exactly when a user is typing. */
        hid_poll();
        /* L2: USB hotplug is processed from the idle loop; the event ring is
         * drained here and latched port changes are handled without any
         * command lock held. */
        xhci_poll();
        /* S1 (1.0 backlog): drain mouse input (PS/2 IRQ12 latches + USB HID
         * events) into the compositor and repaint on visible GUI changes. */
        drm_input_poll();
        /* FIXED (v4.5.2): P2-DHCP-POLL — net_poll() had no periodic
         * caller in the boot path, so the async DHCP state machine never
         * advanced past DISCOVER_SENT and the NIC never got an IP.  Drive
         * it from the idle loop (non-blocking; processes RX and steps
         * dhcp_poll()) so the OFFER/ACK completes on a real network. */
        net_poll();
        /* FIXED (v4.5.1): P0-USHELL — feed serial terminal input into
         * the console line editor (QEMU -nographic / a COM1 terminal).
         * The COM1 RX interrupt feeds the same editor, so this is the
         * fallback for the window before IRQ4 is routed. */
        console_poll_serial();
        /* S2 (v4.8.0): service the GDB RSP debug UART (COM2) when the
         * `kgdb` boot option armed the stub; a no-op otherwise.  This is
         * what makes a late `target remote` / Ctrl-C break-in work while
         * the kernel idles. */
        kgdb_poll();
        /* P0-2: the pollers have run — refresh this CPU's shortcut budget
         * so a busy task may short-circuit again. */
        sched_note_poll_run(current_cpu_id());
        schedule();
        asm volatile ("sti; hlt" ::: "memory");
    }
}
