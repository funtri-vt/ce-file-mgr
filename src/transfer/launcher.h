#ifndef LAUNCHER_H
#define LAUNCHER_H

#include <stdbool.h>
#include <stdint.h>
#include "../vfs/vfs_calc.h"
#include "../vfs/vfs_usb.h"
#include "ti/vars.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Kept small (12 bytes) because os_RunPrgm stores this payload on the stack */
typedef struct {
    char    cleanup_name[9];   /* Temp RAM variable to delete on return */
    uint8_t cleanup_type;      /* OS_TYPE_PRGM or OS_TYPE_PROT_PRGM */
    bool    delete_on_return;  /* True when staged temporarily from USB */
    uint8_t return_pane;       /* 0 = Calc pane, 1 = USB pane */
} run_handoff_t;

typedef enum {
    LAUNCH_ERR_INVALID_TYPE = 1,
    LAUNCH_ERR_NOT_MOUNTED,
    LAUNCH_ERR_NO_RAM,
    LAUNCH_ERR_IO_FAILED,
    LAUNCH_ERR_OS_REJECTED
} launch_err_t;

const char *launcher_strerror(launch_err_t err);

/**
 * Checks if a USB directory contains other .8xv/.8xp files alongside `target_usb_name`
 * (e.g., TI-Boy CE ROMs/AppVars or TI-BASIC subprograms).
 */
bool launcher_usb_has_companions(const usb_vfs_ctx_t *usb, const char *target_usb_name);

/**
 * Tears down USB/GFX and executes an on-calculator program via os_RunPrgm().
 * Does not return on success; resumes execution at `on_return` when the program exits.
 */
launch_err_t launcher_run_calc_prgm(
    usb_vfs_ctx_t *usb,
    const calc_entry_t *entry,
    os_runprgm_callback_t on_return
);

/**
 * Stages a .8xp file from USB into RAM under its real variable name, tears down
 * USB/GFX, and executes it via os_RunPrgm(). If `keep_installed` is false, the
 * staged variable is deleted automatically inside `on_return` (unless it already
 * existed on the calculator beforehand).
 */
launch_err_t launcher_run_usb_prgm(
    usb_vfs_ctx_t *usb,
    const usb_entry_t *usb_entry,
    bool keep_installed,
    os_runprgm_callback_t on_return
);

#ifdef __cplusplus
}
#endif

#endif /* LAUNCHER_H */