/*
 * efi_runtime.c - kernel-side UEFI Runtime Services layer (v3 handoff)
 *
 * FIXED (v4.7.9): this file used to be the compile-only contract stub.  It is
 * now the real kernel half of the runtime-services handoff:
 *
 *   loader (boot/efi_main.c)
 *     -> ExitBootServices(), SetVirtualAddressMap() with an identity virtual
 *        map, publishes rt_table / rt_mode / rt_regions[] in boot_info v3
 *   kernel
 *     -> efi_runtime_init() validates the handoff and publishes the table,
 *        rtc.c uses GetTime() as its wall-clock base, acpi.c uses
 *        ResetSystem() for shutdown/reboot and the selftest exercises both
 *        GetTime() and GetVariable() for real.
 *
 * ABI notes:
 *   - Every runtime-services function uses the Microsoft x64 ABI; the
 *     function pointers in efi_runtime.h carry __attribute__((ms_abi)), so
 *     the arguments land in RCX/RDX/R8/R9 as the firmware expects.  Calling
 *     through a plain C pointer here would hand the firmware garbage.
 *   - The loader's bootstrap page tables identity-map 0..4 GiB and are never
 *     replaced on the UEFI boot path (clone_kernel_pml4() shares the U/S=0
 *     entries), so published runtime addresses below 4 GiB are directly
 *     callable from any task context.  Anything at or above that limit is
 *     outside the mapped window: it is rejected here and reported, never
 *     called.
 *   - RuntimeServicesCode/Data ranges are non-CONVENTIONAL in the UEFI
 *     memory map, so phys_mem_init_uefi() already marks them reserved; the
 *     firmware keeps ownership of its own code and data.
 */
#include "efi_runtime.h"
#include "include/log.h"
#include "include/selftest.h"
#include <string.h>

/* EFI_RUNTIME_SERVICES_SIGNATURE ("RUNTSERV", UEFI spec §4.2 / §8.3). */
#define EFI_RT_TABLE_SIGNATURE   0x56524553544E5552ULL
/* EFI_TABLE_HEADER.HeaderSize is the size of the ENTIRE table, not of the
 * header: UEFI 2.x reports 136 bytes for EFI_RUNTIME_SERVICES (24-byte
 * header + 14 function pointers).  Used as a sanity floor only. */
#define EFI_RT_HEADER_MIN_SIZE   24u
#define EFI_RT_TABLE_UEFI2_SIZE  136u

/*
 * The loader's bootstrap identity map covers physical 0..4 GiB
 * (boot/efi_main.c BOOT_IDENTITY_SIZE) and the kernel never replaces it on
 * this boot path, so runtime addresses must stay below this bound.
 */
#define EFI_RT_IDENTITY_LIMIT    0x100000000ULL

/* M9: when the firmware placed runtime code/data above the 1 GiB identity
 * map, the loader publishes addresses inside the kernel's 0..4 GiB high
 * window instead (kernel/pagetable.h).  Both forms are legal; a mixed
 * handoff is not, so every address is checked against exactly one of them. */
#define EFI_RT_WINDOW_BASE       0xFFFF808000000000ULL
#define EFI_RT_WINDOW_SIZE       0x100000000ULL

static int efi_rt_addr_ok(uint64_t va, uint64_t len) {
    if (va < 0x1000) return 0;
    if (va + len < va) return 0;
    if (va + len <= EFI_RT_IDENTITY_LIMIT) return 1;      /* legacy identity */
    if (va >= EFI_RT_WINDOW_BASE &&
        va + len <= EFI_RT_WINDOW_BASE + EFI_RT_WINDOW_SIZE) return 1;
    return 0;
}

/* Static UTF-16 name buffer for GetVariable.  UEFI variable names are short
 * (well under 64 characters in practice); over-long names are rejected. */
#define EFI_RT_NAME_CHARS        64u

/*
 * GetNextVariableName() is only needed by the selftest's namespace-probe
 * fallback; the table field is an untyped pointer in efi_runtime.h, so type
 * it here with the same ms_abi ABI as the other runtime calls.
 */
typedef efi_status_t (EFIAPI *efi_get_next_var_name_fn_t)(uint64_t *name_size,
                                                          uint16_t *name,
                                                          void *vendor_guid);

/* UEFI global variable namespace GUID:
 * 8BE4DF61-93CA-11D2-AA0D-00E098032B8C (EFI_GLOBAL_VARIABLE). */
static const uint8_t g_efi_global_variable_guid[16] = {
    0x61, 0xDF, 0xE4, 0x8B,     /* Data1 = 8BE4DF61, little endian */
    0xCA, 0x93,                 /* Data2 = 93CA */
    0xD2, 0x11,                 /* Data3 = 11D2 */
    0xAA, 0x0D, 0x00, 0xE0, 0x98, 0x03, 0x2B, 0x8C  /* Data4 */
};

static efi_runtime_services_t *g_rt;      /* non-NULL only when usable */
static uint32_t g_rt_mode;                /* 0 = none, 1 = physical, 2 = virtual */
static uint32_t g_rt_region_count;
static uint64_t g_rt_set_virtual_status;
static struct uefi_runtime_region g_rt_regions[UEFI_RT_MAX_REGIONS];
static int g_rt_hdr_ok;                   /* header signature/revision sane */
static int g_rt_regions_ok;               /* every published range validated */
static int g_rt_rejected;                 /* v3 handoff present but inconsistent */

/* ASCII -> UTF-16 buffer for the single-threaded boot-time GetVariable calls
 * (init/selftest/RTC probe run before any concurrent user of this layer). */
static uint16_t g_efi_name16[EFI_RT_NAME_CHARS];

/* Read one variable given an already-UTF-16 name and a raw vendor GUID.
 * Used by the selftest's namespace probe; the ASCII wrapper below handles the
 * common global-variable case. */
static efi_status_t rt_get_variable_utf16(const uint16_t *name,
                                          const void *vendor_guid,
                                          void *buf, uint64_t *size,
                                          uint32_t *attributes) {
    if (!g_rt || !g_rt->get_variable) return EFI_UNSUPPORTED;
    efi_get_variable_t fn = (efi_get_variable_t)(uintptr_t)g_rt->get_variable;
    return fn((uint16_t *)(uintptr_t)name, (void *)(uintptr_t)vendor_guid,
              attributes, size, buf);
}

/* GetNextVariableName() through the same table. */
static efi_status_t rt_get_next_variable_name(uint64_t *name_size,
                                              uint16_t *name,
                                              void *vendor_guid) {
    if (!g_rt || !g_rt->get_next_variable_name) return EFI_UNSUPPORTED;
    efi_get_next_var_name_fn_t fn =
        (efi_get_next_var_name_fn_t)(uintptr_t)g_rt->get_next_variable_name;
    return fn(name_size, name, vendor_guid);
}

/* ---- validation helpers ---------------------------------------------- */

int efi_runtime_time_valid(const efi_time_t *t) {
    if (!t) return 0;
    if (t->year < 2000 || t->year > 2999) return 0;
    if (t->month < 1 || t->month > 12) return 0;
    if (t->day < 1 || t->day > 31) return 0;
    if (t->hour > 23 || t->minute > 59) return 0;
    /* 60 = leap second; anything above is a broken clock. */
    if (t->second > 60) return 0;
    if (t->nanosecond >= 1000000000u) return 0;
    return 1;
}

/* ASCII -> NUL-terminated UTF-16LE.  Returns 0 on success, -1 on a name that
 * does not fit (or is not plain ASCII, which UEFI variable names must be). */
static int ascii_to_utf16(const char *src, uint16_t *dst, uint32_t cap) {
    uint32_t i = 0;
    if (!src || !dst || cap < 2) return -1;
    while (src[i]) {
        if (i + 1 >= cap) return -1;
        unsigned char c = (unsigned char)src[i];
        if (c >= 0x80) return -1;
        dst[i] = (uint16_t)c;
        i++;
    }
    dst[i] = 0;
    return 0;
}

void efi_runtime_status_banner(void) {
    if (g_rt) {
        uint32_t rev = g_rt->hdr.revision;
        log_printf(LOG_LEVEL_INFO,
                   "efi-rt: runtime services %s at 0x%llx (%u regions, "
                   "table rev %u.%u, set-virtual status 0x%llx)\n",
                   g_rt_mode == 2 ? "virtual" : "physical",
                   (unsigned long long)(uintptr_t)g_rt,
                   (unsigned)g_rt_region_count,
                   (unsigned)(rev >> 16), (unsigned)(rev & 0xFFFFu),
                   (unsigned long long)g_rt_set_virtual_status);
    } else if (g_rt_rejected) {
        log_printf(LOG_LEVEL_WARN,
                   "efi-rt: runtime services unavailable (v3 handoff rejected)\n");
    } else {
        log_printf(LOG_LEVEL_INFO,
                   "efi-rt: runtime services unavailable on this boot path\n");
    }
}

/*
 * FIXED (v4.9.3): E-RT-CRC — CRC-32/ISO-HDLC (the one UEFI specifies for
 * EFI_TABLE_HEADER.CRC32: reflected polynomial 0xEDB88320, init and final XOR
 * 0xFFFFFFFF).  Self-written because the kernel has no generic CRC helper.
 */
static uint32_t efi_rt_crc32(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            uint32_t mask = (uint32_t)(-(int32_t)(crc & 1u));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

void efi_runtime_init(struct uefi_boot_info *bi) {
    g_rt = NULL;
    g_rt_mode = 0;
    g_rt_region_count = 0;
    g_rt_set_virtual_status = 0;
    g_rt_hdr_ok = 0;
    g_rt_regions_ok = 0;
    g_rt_rejected = 0;

    if (!bi) {
        log_printf(LOG_LEVEL_INFO,
                   "efi-rt: no boot information (non-UEFI boot path)\n");
        return;
    }

    /*
     * A v1/v2 loader never wrote the v3 tail (it is zero-filled memory), and
     * a v3 loader that could not keep the table alive publishes mode 0.
     * Both are legal boot outcomes: say so and keep every other call failing
     * cleanly instead of calling into a table we do not own.
     */
    if (bi->version < UEFI_BOOT_INFO_VERSION) {
        log_printf(LOG_LEVEL_INFO,
                   "efi-rt: no runtime handoff (boot_info v%u)\n",
                   (unsigned)bi->version);
        return;
    }
    if (bi->rt_mode == 0 || bi->rt_table == 0) {
        log_printf(LOG_LEVEL_INFO,
                   "efi-rt: loader published no runtime table (mode=%u); "
                   "runtime services unavailable\n",
                   (unsigned)bi->rt_mode);
        return;
    }

    if (bi->rt_mode != 1 && bi->rt_mode != 2) {
        log_printf(LOG_LEVEL_ERR,
                   "efi-rt: invalid runtime mode %u (expected 1/2); "
                   "refusing the handoff\n",
                   (unsigned)bi->rt_mode);
        g_rt_rejected = 1;
        return;
    }

    uint64_t table = bi->rt_table;
    if (!efi_rt_addr_ok(table, sizeof(efi_runtime_services_t)) ||
        (table & 7ULL) != 0) {
        log_printf(LOG_LEVEL_ERR,
                   "efi-rt: runtime table 0x%llx is outside the identity map "
                   "and the high window, or misaligned; refusing the handoff\n",
                   (unsigned long long)table);
        g_rt_rejected = 1;
        return;
    }

    efi_runtime_services_t *rt = (efi_runtime_services_t *)(uintptr_t)table;
    uint32_t rev = rt->hdr.revision;

    /*
     * Prove the pointer really is a UEFI Runtime Services table before any
     * function in it is called: a wrong address would otherwise be executed
     * as firmware code, which is an unrecoverable crash.
     */
    if (rt->hdr.signature != EFI_RT_TABLE_SIGNATURE) {
        log_printf(LOG_LEVEL_ERR,
                   "efi-rt: runtime table signature 0x%llx is not RUNTSERV; "
                   "refusing the handoff\n",
                   (unsigned long long)rt->hdr.signature);
        g_rt_rejected = 1;
        return;
    }
    if ((rev >> 16) == 0) {
        log_printf(LOG_LEVEL_ERR,
                   "efi-rt: runtime table revision 0x%08x is invalid; "
                   "refusing the handoff\n",
                   (unsigned)rev);
        g_rt_rejected = 1;
        return;
    }
    /*
     * EFI_TABLE_HEADER.HeaderSize covers the whole table (24-byte header +
     * 14 runtime function pointers = 136 bytes for UEFI 2.x).  It is a
     * sanity floor here, not an exact-size match: a future UEFI revision may
     * append functions and report a larger table.
     */
    g_rt_hdr_ok = (rt->hdr.header_size >= EFI_RT_HEADER_MIN_SIZE &&
                   rt->hdr.header_size <= 4096u);
    if (rt->hdr.header_size != EFI_RT_TABLE_UEFI2_SIZE) {
        log_printf(LOG_LEVEL_DEBUG,
                   "efi-rt: runtime table header size %u (UEFI 2.x reports %u)\n",
                   (unsigned)rt->hdr.header_size, EFI_RT_TABLE_UEFI2_SIZE);
    }

    /*
     * FIXED (v4.9.3): E-RT-CRC — the table header carries a CRC32, and it was
     * never checked even though this code claims to "prove the pointer really
     * is a UEFI table".  A corrupted or truncated table whose signature
     * happened to survive would have been executed as firmware code.  The CRC
     * is computed over HeaderSize bytes with the Crc32 field taken as zero
     * (UEFI 2.x, section 4.2).  A firmware that leaves Crc32 zero cannot be
     * verified, which is reported but not treated as fatal (some firmware does
     * this); a *non-zero* CRC that does not match is.
     */
    if (g_rt_hdr_ok) {
        if (rt->hdr.crc32 == 0) {
            log_printf(LOG_LEVEL_WARN,
                       "efi-rt: runtime table header has no CRC32; skipping "
                       "integrity check\n");
            g_rt_hdr_ok = 0;
        } else {
            uint32_t want = rt->hdr.crc32;
            rt->hdr.crc32 = 0;
            uint32_t got = efi_rt_crc32((const uint8_t *)rt,
                                        (size_t)rt->hdr.header_size);
            rt->hdr.crc32 = want;               /* restore the firmware image */
            if (got != want) {
                log_printf(LOG_LEVEL_ERR,
                           "efi-rt: runtime table CRC32 mismatch "
                           "(computed 0x%08x, header 0x%08x); refusing the "
                           "handoff\n", (unsigned)got, (unsigned)want);
                g_rt_rejected = 1;
                return;
            }
        }
    }

    /*
     * A virtual-mode handoff is only trustworthy when SetVirtualAddressMap()
     * actually succeeded: otherwise the published pointers were never
     * converted and calling them would execute garbage.
     */
    if (bi->rt_mode == 2 && bi->rt_set_virtual_status != EFI_SUCCESS) {
        log_printf(LOG_LEVEL_ERR,
                   "efi-rt: rt_mode=virtual but SetVirtualAddressMap returned "
                   "0x%llx; refusing the handoff\n",
                   (unsigned long long)bi->rt_set_virtual_status);
        g_rt_rejected = 1;
        return;
    }

    /*
     * Validate the published runtime code/data ranges.  They are not needed
     * for the calls themselves (the identity map already covers them) but a
     * v3 loader that reports them wrong is a handoff bug worth surfacing.
     */
    uint32_t count = bi->rt_region_count;
    if (count > UEFI_RT_MAX_REGIONS) {
        log_printf(LOG_LEVEL_WARN,
                   "efi-rt: loader reported %u runtime regions, only %u fit; "
                   "truncating for validation\n",
                   (unsigned)count, (unsigned)UEFI_RT_MAX_REGIONS);
        count = UEFI_RT_MAX_REGIONS;
        g_rt_regions_ok = 0;
    } else {
        g_rt_regions_ok = 1;
    }
    if (count == 0) {
        log_printf(LOG_LEVEL_WARN,
                   "efi-rt: loader published no runtime code/data regions\n");
        g_rt_regions_ok = 0;
    }

    for (uint32_t i = 0; i < count; i++) {
        struct uefi_runtime_region r = bi->rt_regions[i];
        int valid = 1;
        if (r.pages == 0) {
            valid = 0;
        } else if (!efi_rt_addr_ok(r.start, (uint64_t)r.pages * 4096ULL)) {
            valid = 0;   /* outside both the identity map and the window */
        } else if (r.type != UEFI_MMAP_RUNTIME_CODE &&
                   r.type != UEFI_MMAP_RUNTIME_DATA) {
            valid = 0;
        }
        if (!valid) {
            log_printf(LOG_LEVEL_ERR,
                       "efi-rt: runtime region %u invalid (type=%u start=0x%llx "
                       "pages=%llu)\n",
                       i, (unsigned)r.type,
                       (unsigned long long)r.start,
                       (unsigned long long)r.pages);
            g_rt_regions_ok = 0;
        }
        g_rt_regions[i] = r;
    }
    g_rt_region_count = count;

    g_rt = rt;
    g_rt_mode = bi->rt_mode;
    g_rt_set_virtual_status = bi->rt_set_virtual_status;

    efi_runtime_status_banner();
}

int efi_runtime_available(void) {
    return g_rt != NULL;
}

int efi_runtime_virtual(void) {
    return g_rt != NULL && g_rt_mode == 2;
}

/*
 * S9: publish the recorded handoff state for /proc/efi.  Deliberately a
 * single snapshot function so every line of the procfs file describes the
 * same boot-time state (separate getters could in principle be read across
 * a state change; here the state is write-once, but one snapshot keeps the
 * reporting code honest and simple).
 */
void efi_runtime_get_status(struct efi_runtime_status *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->set_virtual_status = g_rt_set_virtual_status;
    if (!g_rt) {
        /* No handoff (Multiboot path / loader published mode 0): off. */
        out->mode = EFI_RUNTIME_MODE_OFF;
        return;
    }
    out->mode = (g_rt_mode == 2) ? EFI_RUNTIME_MODE_VIRTUAL
                                 : EFI_RUNTIME_MODE_PHYSICAL;
    out->region_count = g_rt_region_count;
    out->table_address = (uint64_t)(uintptr_t)g_rt;
    out->table_revision = g_rt->hdr.revision;
}

int efi_runtime_get_time(efi_time_t *out) {
    if (!out || !g_rt || !g_rt->get_time) return -1;

    efi_time_t t;
    memset(&t, 0, sizeof(t));
    efi_status_t status = g_rt->get_time(&t, NULL);
    if (EFI_ERROR(status)) {
        log_printf(LOG_LEVEL_WARN,
                   "efi-rt: GetTime failed (status 0x%llx)\n",
                   (unsigned long long)status);
        return -1;
    }
    *out = t;
    return 0;
}

int efi_runtime_get_variable(const char *ascii_name, void *buf,
                             uint64_t *size, uint32_t *attributes) {
    if (!g_rt || !g_rt->get_variable || !ascii_name || !ascii_name[0] ||
        !size || !buf) {
        return -1;
    }
    if (ascii_to_utf16(ascii_name, g_efi_name16, EFI_RT_NAME_CHARS) != 0) {
        log_printf(LOG_LEVEL_WARN,
                   "efi-rt: variable name %s is not a supported ASCII name\n",
                   ascii_name);
        return -1;
    }

    uint32_t attrs = 0;
    uint64_t data_size = *size;
    efi_status_t status =
        g_rt->get_variable(g_efi_name16, (void *)(uintptr_t)g_efi_global_variable_guid,
                           &attrs, &data_size, buf);

    if (status == EFI_BUFFER_TOO_SMALL) {
        /* Firmware reports the required size through data_size; tell the
         * caller how much to allocate for the retry. */
        *size = data_size;
        return -1;
    }
    if (EFI_ERROR(status)) return -1;

    *size = data_size;
    if (attributes) *attributes = attrs;
    return 0;
}

int efi_runtime_get_variable_u8(const char *ascii_name, uint8_t *out) {
    if (!out) return -1;
    uint8_t value = 0;
    uint64_t size = sizeof(value);
    uint32_t attrs = 0;
    if (efi_runtime_get_variable(ascii_name, &value, &size, &attrs) != 0) {
        return -1;
    }
    if (size != 1) return -1;
    *out = value;
    return 0;
}

void efi_runtime_reset_system(uint32_t reset_type) {
    if (!g_rt || !g_rt->reset_system) return;

    const char *what = "reset";
    if (reset_type == EFI_RESET_SHUTDOWN)      what = "shutdown";
    else if (reset_type == EFI_RESET_COLD)     what = "cold reset";
    else if (reset_type == EFI_RESET_WARM)     what = "warm reset";
    else if (reset_type == EFI_RESET_PLATFORM_SPECIFIC) what = "platform reset";

    log_printf(LOG_LEVEL_INFO,
               "efi-rt: ResetSystem(%s) via firmware runtime services\n", what);
    g_rt->reset_system(reset_type, EFI_SUCCESS, 0, NULL);

    /*
     * ResetSystem() is not supposed to return on success.  Reaching this
     * line means the firmware refused it, so the caller keeps its ACPI
     * fallback path and says so truthfully.
     */
    log_printf(LOG_LEVEL_WARN,
               "efi-rt: firmware ResetSystem(%s) returned; falling back\n", what);
}

int efi_runtime_selftest(void) {
    int failures = 0;

    /*
     * Absent runtime: exactly ONE explicit check is recorded, so the total
     * assertion count of a Multiboot boot / a v1-v2 loader is stable and the
     * "All Tests Passed" verdict stays meaningful instead of quietly
     * skipping coverage.  A v3 handoff that was present but inconsistent is
     * a real FAIL: the loader promised runtime services and broke the
     * contract, which must not be hidden inside a SKIP line.
     */
    if (!g_rt) {
        if (g_rt_rejected) {
            failures += !selftest_check("efi-rt: runtime handoff rejected", 0);
        } else {
            failures += !selftest_check(
                "efi-rt: not applicable on this boot path", 1);
        }
        return failures;
    }

    failures += !selftest_check("efi-rt: runtime table header valid",
                                g_rt_hdr_ok);

    /*
     * Handoff consistency: valid mode, table inside the identity window,
     * virtual-mode only with a successful SetVirtualAddressMap and a
     * validated runtime code/data range list.
     */
    {
        int consistent =
            (g_rt_mode == 1 || g_rt_mode == 2) &&
            efi_rt_addr_ok((uint64_t)(uintptr_t)g_rt,
                           sizeof(efi_runtime_services_t)) &&
            (efi_runtime_virtual() == (g_rt_mode == 2)) &&
            (g_rt_mode != 2 || g_rt_set_virtual_status == EFI_SUCCESS) &&
            g_rt_regions_ok;
        failures += !selftest_check("efi-rt: runtime handoff consistent",
                                    consistent);
    }

    /* Real GetTime() call through the ms_abi pointer, with field validation. */
    {
        efi_time_t t;
        int got = (efi_runtime_get_time(&t) == 0);
        int plausible = got && efi_runtime_time_valid(&t);
        if (got && !plausible) {
            log_printf(LOG_LEVEL_ERR,
                       "efi-rt: GetTime returned implausible time "
                       "%04u-%02u-%02u %02u:%02u:%02u.%09u\n",
                       (unsigned)t.year, (unsigned)t.month, (unsigned)t.day,
                       (unsigned)t.hour, (unsigned)t.minute,
                       (unsigned)t.second, (unsigned)t.nanosecond);
        } else if (plausible) {
            log_printf(LOG_LEVEL_INFO,
                       "efi-rt: GetTime success: %04u-%02u-%02u "
                       "%02u:%02u:%02u (timezone=%d, daylight=%u)\n",
                       (unsigned)t.year, (unsigned)t.month, (unsigned)t.day,
                       (unsigned)t.hour, (unsigned)t.minute,
                       (unsigned)t.second,
                       (int)(int16_t)t.timezone, (unsigned)t.daylight);
        }
        failures += !selftest_check("efi-rt: GetTime plausible date/time",
                                    plausible);
    }

    /*
     * Real GetVariable() call.  SecureBoot is the security-relevant variable
     * the boot policy uses, but a firmware with Secure Boot not provisioned
     * returns EFI_NOT_FOUND for it (OVMF without the secboot build does),
     * which is a legitimate firmware answer, not a failure.  The test then
     * falls back to a well-known runtime-access platform variable and, as a
     * last resort, enumerates the firmware namespace with
     * GetNextVariableName() and reads whatever variable it returns.  That
     * keeps the check a real end-to-end GetVariable test on every firmware
     * instead of assuming a particular variable set, and the log line always
     * names the variable that was actually read.
     */
    {
        static const char *known_names[] = { "PlatformLang", "BootOrder" };
        int read_ok = 0;

        /* 1) SecureBoot: 1-byte data, the variable the boot policy uses. */
        {
            uint8_t value = 0;
            if (efi_runtime_get_variable_u8("SecureBoot", &value) == 0) {
                read_ok = 1;
                log_printf(LOG_LEVEL_INFO,
                           "efi-rt: GetVariable(\"SecureBoot\") success: %u\n",
                           (unsigned)value);
            } else {
                log_printf(LOG_LEVEL_INFO,
                           "efi-rt: GetVariable(\"SecureBoot\") not provisioned "
                           "(Secure Boot absent); probing platform variables\n");
            }
        }

        /* 2) Well-known names every UEFI firmware publishes with runtime
         *    access (global-variable namespace). */
        for (unsigned i = 0;
             !read_ok && i < (unsigned)(sizeof(known_names) / sizeof(known_names[0]));
             i++) {
            uint8_t buf[64];
            uint64_t size = sizeof(buf);
            uint32_t attrs = 0;
            if (efi_runtime_get_variable(known_names[i], buf, &size,
                                         &attrs) == 0) {
                read_ok = 1;
                log_printf(LOG_LEVEL_INFO,
                           "efi-rt: GetVariable(\"%s\") success: %llu bytes, "
                           "attrs=0x%x\n",
                           known_names[i], (unsigned long long)size,
                           (unsigned)attrs);
            }
        }

        /* 3) Namespace probe: walk the firmware's variable namespace with
         *    GetNextVariableName() and read the first one that permits a
         *    runtime read.  Firmware may expose variables with boot-services-
         *    only access, so a failed read continues the walk. */
        if (!read_ok) {
            static uint16_t probe_name[256];
            uint8_t probe_guid[16];
            memset(probe_guid, 0, sizeof(probe_guid));
            memset(probe_name, 0, sizeof(probe_name));
            for (unsigned attempt = 0; attempt < 8 && !read_ok; attempt++) {
                uint64_t name_size = sizeof(probe_name);
                efi_status_t status = rt_get_next_variable_name(
                    &name_size, probe_name, probe_guid);
                if (EFI_ERROR(status) || !probe_name[0]) break;

                uint8_t buf[256];
                uint64_t size = sizeof(buf);
                uint32_t attrs = 0;
                status = rt_get_variable_utf16(probe_name, probe_guid, buf,
                                               &size, &attrs);
                if (!EFI_ERROR(status)) {
                    char shown[65];
                    unsigned k = 0;
                    /* FIXED (v4.11.0): cppcheck arrayIndexThenCheck — the
                     * loop used probe_name[k] before checking k against the
                     * destination bound.  probe_name[] is a fixed firmware
                     * buffer here, so the old order was not an out-of-bounds
                     * read, but the bound must be checked before the index is
                     * used (defence in depth, and the terminator write below
                     * must not depend on evaluation order to stay inside
                     * shown[]). */
                    while (k < (unsigned)sizeof(shown) - 1 &&
                           probe_name[k] != 0) {
                        shown[k] = (char)(probe_name[k] & 0x7F);
                        k++;
                    }
                    shown[k] = '\0';
                    read_ok = 1;
                    log_printf(LOG_LEVEL_INFO,
                               "efi-rt: GetVariable(\"%s\") success: %llu bytes, "
                               "attrs=0x%x (namespace probe)\n",
                               shown, (unsigned long long)size,
                               (unsigned)attrs);
                }
            }
        }

        if (!read_ok) {
            log_printf(LOG_LEVEL_ERR,
                       "efi-rt: GetVariable failed for every probed variable\n");
        }
        failures += !selftest_check("efi-rt: GetVariable firmware read",
                                    read_ok);
    }

    return failures;
}
