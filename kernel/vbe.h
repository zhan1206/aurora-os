/*
 * vbe.h - Bochs/QEMU VBE DISPI mode setting (M8 16bpp scanout)
 */
#ifndef VBE_H
#define VBE_H

#include <stdint.h>

/* 1 when the display controller exposes the Bochs VBE register interface. */
int vbe_bochs_present(void);

/*
 * Program a linear framebuffer mode through the Bochs DISPI registers.
 * Returns 0 on success (verified by read-back) and fills *pitch_out with the
 * line stride in bytes; -1 when the controller is absent or refused the mode.
 */
int vbe_bochs_set_mode(uint16_t w, uint16_t h, uint16_t bpp,
                       uint32_t *pitch_out);

#endif /* VBE_H */
