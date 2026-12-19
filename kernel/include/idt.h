#ifndef IDT_H
#define IDT_H

#include <stdint.h>

void load_idt(void);
void irq_init(void);
int pf_handler_c(uint64_t error_code, uint64_t fault_rip, uint64_t fault_rsp,
                   uint64_t *saved_rax, uint64_t *saved_rip); /* FIXED (v4.5.0): P1-PF-RIP */

#endif
