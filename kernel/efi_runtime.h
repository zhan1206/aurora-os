/*
 * efi_runtime.h - kernel-side UEFI Runtime Services layer (v3 handoff)
 *
 * The self-written EFI loader (boot/efi_main.c) keeps Boot Services alive
 * until the last possible moment, calls SetVirtualAddressMap() right after
 * ExitBootServices() and publishes the runtime table plus every
 * EfiRuntimeServicesCode/Data range through struct uefi_boot_info (v3).
 * This layer is the kernel's only caller of that table.
 *
 * ABI notes:
 *   - UEFI runtime services use the Microsoft x64 calling convention, so
 *     every function pointer below is declared __attribute__((ms_abi)).
 *     The kernel itself is SysV; without this attribute the firmware would
 *     read its arguments from the wrong registers.
 *   - Only the fields the kernel actually calls are typed; the rest are
 *     void* placeholders that keep the table offsets correct.
 *   - The published addresses are inside the loader-built 0..4 GiB identity
 *     window (the kernel never replaces those page tables on the UEFI boot
 *     path), so no extra mapping is required for the calls.
 */
#ifndef EFI_RUNTIME_H
#define EFI_RUNTIME_H

#include <stdint.h>
#include "../boot/boot_info.h"

#ifndef EFIAPI
#define EFIAPI __attribute__((ms_abi))
#endif

/* EFI_STATUS is a 64-bit integer; errors have bit 63 set. */
typedef uint64_t efi_status_t;

#define EFI_SUCCESS           0x0000000000000000ULL
#define EFI_INVALID_PARAMETER 0x0000000000000002ULL
#define EFI_UNSUPPORTED       0x0000000000000003ULL
#define EFI_BUFFER_TOO_SMALL  0x0000000000000005ULL
#define EFI_NOT_FOUND         0x000000000000000EULL
#define EFI_ERROR(s)          (((int64_t)(s)) < 0)

/* Variable attribute bits (UEFI spec §8.2.6). */
#define EFI_VARIABLE_NON_VOLATILE        0x00000001u
#define EFI_VARIABLE_BOOTSERVICE_ACCESS  0x00000002u
#define EFI_VARIABLE_RUNTIME_ACCESS      0x00000004u
#define EFI_VARIABLE_HARDWARE_ERROR_RECORD 0x00000008u
#define EFI_VARIABLE_AUTHENTICATED_WRITE_ACCESS 0x00000010u
#define EFI_VARIABLE_TIME_BASED_AUTHENTICATED_WRITE_ACCESS 0x00000020u
#define EFI_VARIABLE_APPEND_WRITE        0x00000040u

/* ResetSystem() reset types. */
#define EFI_RESET_COLD      0u
#define EFI_RESET_WARM      1u
#define EFI_RESET_SHUTDOWN  2u
#define EFI_RESET_PLATFORM_SPECIFIC 3u

typedef struct {
    uint64_t signature;
    uint32_t revision;
    uint32_t header_size;
    uint32_t crc32;
    uint32_t reserved;
} __attribute__((packed)) efi_table_header_t;

/* UEFI spec §8.3: exactly 16 bytes. */
typedef struct {
    uint16_t year;
    uint8_t  month;
    uint8_t  day;
    uint8_t  hour;
    uint8_t  minute;
    uint8_t  second;
    uint8_t  pad1;
    uint32_t nanosecond;
    int16_t  timezone;
    uint8_t  daylight;
    uint8_t  pad2;
} __attribute__((packed)) efi_time_t;

typedef struct {
    uint32_t resolution;
    uint32_t accuracy;
    uint8_t  sets_to_zero;
} __attribute__((packed)) efi_time_capabilities_t;

typedef efi_status_t (EFIAPI *efi_get_time_t)(efi_time_t *time,
                                              efi_time_capabilities_t *caps);
typedef efi_status_t (EFIAPI *efi_get_variable_t)(uint16_t *name,
                                                  void *vendor_guid,
                                                  uint32_t *attributes,
                                                  uint64_t *data_size,
                                                  void *data);
typedef void (EFIAPI *efi_reset_system_t)(uint32_t reset_type,
                                          efi_status_t reset_status,
                                          uint64_t data_size, void *reset_data);

typedef struct {
    efi_table_header_t    hdr;
    efi_get_time_t        get_time;
    void                 *set_time;
    void                 *get_wakeup_time;
    void                 *set_wakeup_time;
    void                 *set_virtual_address_map;   /* not called from the kernel */
    void                 *convert_pointer;
    efi_get_variable_t    get_variable;
    void                 *get_next_variable_name;
    void                 *set_variable;
    void                 *get_next_high_monotonic_count;
    efi_reset_system_t    reset_system;
} efi_runtime_services_t;

/* ---- Kernel API ------------------------------------------------------ */

/*
 * Validate the loader's v3 runtime handoff, reserve/describe the runtime
 * ranges, log one status line and publish the table to the rest of the
 * kernel.  Safe to call on every boot path: on Multiboot (or on a v1/v2
 * loader) it records "unavailable" and every other call fails cleanly.
 */
void efi_runtime_init(struct uefi_boot_info *bi);

/* 1 when a usable runtime table was handed over by the loader. */
int efi_runtime_available(void);

/* 1 when the table is in virtual mode (SetVirtualAddressMap succeeded). */
int efi_runtime_virtual(void);

/* Read the firmware time.  Returns 0 on success, -1 otherwise. */
int efi_runtime_get_time(efi_time_t *out);

/*
 * Sanity-check a firmware time: the firmware clock is untrusted input (an
 * uninitialised RTC gives 0/0/0 0:0:0, a broken CMOS battery can give a year
 * far outside any useful range).  Returns 1 when the fields can be used as a
 * wall-clock base, 0 otherwise (leap second 60 is accepted).
 */
int efi_runtime_time_valid(const efi_time_t *t);

/*
 * GetVariable by ASCII name in the global (EFI_GLOBAL_VARIABLE) namespace.
 * *size is in/out: on entry the buffer size, on success the data size.
 * Returns 0 on success, -1 on any failure.
 */
int efi_runtime_get_variable(const char *ascii_name, void *buf,
                             uint64_t *size, uint32_t *attributes);

/* Convenience: read a single-byte variable (SecureBoot, SetupMode, ...). */
int efi_runtime_get_variable_u8(const char *ascii_name, uint8_t *out);

/*
 * Firmware reset/power-off.  SHUTDOWN maps to EFI_RESET_SHUTDOWN, COLD/WARM
 * to the matching reset type.  Only returns if the firmware rejects the call
 * (the kernel then falls back to its ACPI path).
 */
void efi_runtime_reset_system(uint32_t reset_type);

/* Log one line describing the handoff state (called from init). */
void efi_runtime_status_banner(void);

/*
 * ---- Status reporting (S9: /proc/efi) --------------------------------
 *
 * The v3 handoff records a small immutable state set at boot.  These
 * accessors publish WHAT was adopted (mode, region count, SetVirtualAddressMap
 * status, table address/revision) so user space can inspect the runtime
 * services through /proc/efi.  The ms_abi function pointers themselves stay
 * kernel-private: only this file ever calls into the firmware table.
 */
#define EFI_RUNTIME_MODE_OFF      0u  /* no runtime handoff on this boot path */
#define EFI_RUNTIME_MODE_PHYSICAL 1u  /* table adopted, identity-addressed    */
#define EFI_RUNTIME_MODE_VIRTUAL  2u  /* SetVirtualAddressMap() succeeded     */

struct efi_runtime_status {
    uint32_t mode;               /* EFI_RUNTIME_MODE_*                    */
    uint32_t region_count;       /* published EfiRuntimeServicesCode/Data  */
    uint64_t set_virtual_status; /* SetVirtualAddressMap() EFI_STATUS      */
    uint64_t table_address;      /* EFI_RUNTIME_SERVICES table address     */
    uint32_t table_revision;     /* EFI_TABLE_HEADER.Revision (maj<<16|min) */
};

/*
 * Snapshot the recorded handoff state into *out.  Always safe to call on
 * every boot path: with no runtime handoff the snapshot reports mode=off,
 * region_count=0 and zero table/set-virtual values.
 */
void efi_runtime_get_status(struct efi_runtime_status *out);

/*
 * Kernel self-test: table/capability checks plus a real GetTime() and a
 * real GetVariable("SecureBoot") call.  Records PASS/FAIL lines and returns
 * the number of failed checks (0 = all good, also when the runtime is
 * legitimately absent on the Multiboot path).
 */
int efi_runtime_selftest(void);

#endif /* EFI_RUNTIME_H */
