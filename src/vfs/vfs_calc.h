#ifndef VFS_CALC_H
#define VFS_CALC_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CALC_MAX_ENTRIES 256

typedef struct {
    char     raw_name[9];      /* Exact VAT name (may start with < 0x40 if hidden) */
    char     display_name[9];  /* Printable ASCII name for UI rendering */
    uint8_t  type;             /* TI_PRGM_TYPE, TI_PPRGM_TYPE, TI_APPVAR_TYPE, etc. */
    uint16_t size;             /* Payload size in bytes */
    bool     archived;         /* Stored in Flash Archive vs RAM */
    bool     locked;           /* Protected program (TI_PPRGM_TYPE) */
    bool     hidden;           /* First byte < 'A' (TI-OS hidden convention) */
    bool     selected;         /* Marked for batch copy/move/delete */
} calc_entry_t;

typedef struct {
    calc_entry_t entries[CALC_MAX_ENTRIES];
    size_t       count;
} calc_vfs_list_t;

/**
 * Scans the TI-OS VAT and populates `list` with variables, sizes, and flags.
 */
void vfs_calc_scan(calc_vfs_list_t *list);

/**
 * Returns a short 4-char type tag (e.g., "PRGM", "PROT", "APPV", "LIST").
 */
const char *vfs_calc_type_label(uint8_t type);

#ifdef __cplusplus
}
#endif

#endif /* VFS_CALC_H */