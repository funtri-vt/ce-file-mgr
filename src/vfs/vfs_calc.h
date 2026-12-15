#ifndef VFS_CALC_H
#define VFS_CALC_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CALC_MAX_ENTRIES   256
#define CALC_MAX_NAME_LEN  8
#define CALC_RAM_MARGIN    256

typedef enum {
    CALC_OK = 0,
    CALC_ERR_NOT_FOUND,
    CALC_ERR_ALREADY_EXISTS,
    CALC_ERR_INVALID_NAME,
    CALC_ERR_UNSUPPORTED_TYPE,
    CALC_ERR_NO_RAM,
    CALC_ERR_OS_FAILED
} calc_op_result_t;

typedef struct {
    char     raw_name[9];      /* Exact VAT name (first byte < 0x20 if hidden) */
    char     display_name[9];  /* Printable ASCII/theta name for UI rendering */
    uint8_t  type;             /* OS_TYPE_PRGM, OS_TYPE_PROT_PRGM, OS_TYPE_APPVAR, etc. */
    uint16_t size;             /* Payload size in bytes (max 65535) */
    bool     archived;         /* Stored in Flash Archive vs RAM */
    bool     locked;           /* Protected program (OS_TYPE_PROT_PRGM) */
    bool     hidden;           /* First byte shifted by -0x40 in VAT */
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

/**
 * Returns a human-readable status message for a calc_op_result_t code.
 */
const char *vfs_calc_strerror(calc_op_result_t err);

/**
 * Validates a 1..8 character TI-OS variable name (A-Z, theta; 0-9 after char 0).
 */
bool vfs_calc_validate_name(const char *name);

/**
 * Moves a variable between RAM (archive = false) and Flash Archive (archive = true).
 */
calc_op_result_t vfs_calc_set_archived(calc_entry_t *entry, bool archive);

/**
 * Locks (OS_TYPE_PROT_PRGM) or unlocks (OS_TYPE_PRGM) a program variable.
 */
calc_op_result_t vfs_calc_set_locked(calc_entry_t *entry, bool lock);

/**
 * Hides or unhides a Program or AppVar by shifting the first VAT name byte by 0x40.
 */
calc_op_result_t vfs_calc_set_hidden(calc_entry_t *entry, bool hide);

/**
 * Deletes a variable from RAM or Flash Archive.
 */
calc_op_result_t vfs_calc_delete(const calc_entry_t *entry);

/**
 * Renames a Program or AppVar to `new_name` (1..8 valid TI-OS characters).
 */
calc_op_result_t vfs_calc_rename(calc_entry_t *entry, const char *new_name);

#ifdef __cplusplus
}
#endif

#endif /* VFS_CALC_H */