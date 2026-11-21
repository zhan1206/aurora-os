/*
 * vbe.c - Bochs/QEMU VBE DISPI mode setting (M8: real 16bpp scanout)
 *
 * The 1.0 acceptance report recorded 16bpp as "not achieved end to end":
 * GRUB's `set gfxpayload=...x16` always falls back to 24bpp on QEMU's VBE,
 * so the kernel's 16bpp pixel path only ever ran against synthetic
 * descriptors in the self-test (fb_format_selftest).
 *
 * A linear framebuffer's pixel format is decided by the display controller's
 * mode register, not by the loader: QEMU's stdvga implements the Bochs VBE
 * DISPI register interface (I/O ports 0x1CE/0x1CF), which lets the kernel
 * re-program the active mode itself.  This driver does exactly that, so the
 * kernel can put the machine on a true RGB565 scanout and render into it.
 *
 * Scope: BIOS/VBE boots only (the UEFI path has no VBE; its GOP mode is fixed
 * by the firmware and is 32bpp on OVMF).  Callers must already have a linear
 * framebuffer from the Multiboot2 tag; the DISPI LFB window is the same PCI
 * BAR, so the existing mapping stays valid and only the geometry changes.
 */
#include "vbe.h"
#include "include/portio.h"

#define VBE_DISPI_INDEX_ID          0
#define VBE_DISPI_INDEX_XRES        1
#define VBE_DISPI_INDEX_YRES        2
#define VBE_DISPI_INDEX_BPP         3
#define VBE_DISPI_INDEX_ENABLE      4
#define VBE_DISPI_INDEX_VIRT_WIDTH  6
#define VBE_DISPI_INDEX_VIRT_HEIGHT 7
#define VBE_DISPI_INDEX_X_OFFSET    8
#define VBE_DISPI_INDEX_Y_OFFSET    9

#define VBE_DISPI_ENABLED     0x01
#define VBE_DISPI_LFB_ENABLED 0x40

/* Bochs VBE interface id: 0xB0C0..0xB0C5 (old) / >= 0xB0C0 with the low
 * nibble used as a feature mask. */
#define VBE_DISPI_ID_MASK  0xFFF0
#define VBE_DISPI_ID_BASE  0xB0C0

static void dispi_write(uint16_t index, uint16_t value) {
    outw(0x01CE, index);
    outw(0x01CF, value);
}

static uint16_t dispi_read(uint16_t index) {
    outw(0x01CE, index);
    return inw(0x01CF);
}

/* 1 when the display controller exposes the Bochs VBE register interface. */
int vbe_bochs_present(void) {
    return ((dispi_read(VBE_DISPI_INDEX_ID) & VBE_DISPI_ID_MASK) ==
            VBE_DISPI_ID_BASE);
}

/*
 * Program @w x @h at @bpp.  Returns 0 when the controller reports the new
 * geometry back; *pitch_out (when non-NULL) receives the line stride in
 * bytes.  Anything the controller refuses is reported as failure and the
 * caller keeps the mode GRUB selected.
 */
int vbe_bochs_set_mode(uint16_t w, uint16_t h, uint16_t bpp,
                       uint32_t *pitch_out) {
    if (w == 0 || h == 0) return -1;
    if (bpp != 8 && bpp != 15 && bpp != 16 && bpp != 24 && bpp != 32) return -1;
    if (!vbe_bochs_present()) return -1;

    /* Disable the display while the mode registers change; without this the
     * controller may scan out a half-programmed mode. */
    dispi_write(VBE_DISPI_INDEX_ENABLE, 0);
    dispi_write(VBE_DISPI_INDEX_XRES, w);
    dispi_write(VBE_DISPI_INDEX_YRES, h);
    dispi_write(VBE_DISPI_INDEX_BPP, bpp);
    dispi_write(VBE_DISPI_INDEX_VIRT_WIDTH, w);
    dispi_write(VBE_DISPI_INDEX_VIRT_HEIGHT, h);
    dispi_write(VBE_DISPI_INDEX_X_OFFSET, 0);
    dispi_write(VBE_DISPI_INDEX_Y_OFFSET, 0);
    dispi_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED);

    /* Read back: a controller that silently kept the old mode must not be
     * trusted with a framebuffer descriptor built from the request. */
    if (dispi_read(VBE_DISPI_INDEX_XRES) != w ||
        dispi_read(VBE_DISPI_INDEX_YRES) != h ||
        dispi_read(VBE_DISPI_INDEX_BPP) != bpp) {
        return -1;
    }

    if (pitch_out) {
        *pitch_out = (uint32_t)w * (uint32_t)((bpp + 7) / 8);
    }
    return 0;
}
