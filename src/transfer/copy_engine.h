#ifndef COPY_ENGINE_H
#define COPY_ENGINE_H

#include <stdbool.h>
#include "../vfs/vfs_calc.h"
#include "../vfs/vfs_usb.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    COPY_OK = 0,
    COPY_ERR_CANCELLED,
    COPY_ERR_USB_NOT_MOUNTED,
    COPY_ERR_FILE_TOO_LARGE,
    COPY_ERR_NO_RAM,
    COPY_ERR_CHECKSUM,
    COPY_ERR_READ_FAILED,
    COPY_ERR_WRITE_FAILED
} copy_result_t;

const char *copy_engine_strerror(copy_result_t err);

/**
 * Checks if copying `entry` to USB would overwrite an existing file in `usb->cwd`.
 */
bool copy_calc_target_exists(usb_vfs_ctx_t *usb, const calc_entry_t *entry);

/**
 * Checks if importing `usb_entry` to the calculator would overwrite an existing variable.
 */
bool copy_usb_target_exists(usb_vfs_ctx_t *usb, const usb_entry_t *usb_entry);

/**
 * Exports a calculator variable to `usb->cwd` as a TI Connect CE compatible .8x* file.
 * If `move_mode` is true, deletes the source variable upon successful export.
 */
copy_result_t copy_calc_to_usb(usb_vfs_ctx_t *usb, const calc_entry_t *entry, bool move_mode);

/**
 * Imports a .8x* file (or wraps a raw file <= 64 KB as an AppVar) from `usb->cwd` to Calc.
 * If `move_mode` is true, deletes the source USB file upon successful import.
 */
copy_result_t copy_usb_to_calc(usb_vfs_ctx_t *usb, const usb_entry_t *usb_entry, bool move_mode);

/**
 * Checks if `filename` already exists inside `dst_dir` on USB (case-insensitive).
 * If found and `out_is_dir` is non-NULL, sets `*out_is_dir` to true for folders.
 */
bool copy_usb_dst_exists(
    usb_vfs_ctx_t *usb,
    const char *dst_dir,
    const char *filename,
    bool *out_is_dir
);

/**
 * Copies (or moves) a single USB file from `usb->cwd` into `dst_dir` using the
 * shared 4 KiB .bss buffer. Verifies full byte count before deleting source.
 * Files only: folders are rejected.
 */
copy_result_t copy_usb_to_usb_dir(
    usb_vfs_ctx_t *usb,
    const usb_entry_t *usb_entry,
    const char *dst_dir,
    bool move_mode
);

#ifdef __cplusplus
}
#endif

#endif /* COPY_ENGINE_H */