#include "launcher.h"
#include "ti_format.h"
#include "../ui/ui_progress.h"
#include <string.h>
#include <sys/timers.h>
#include <fileioc.h>
#include <ti/vars.h>
#include <graphx.h>

#define LAUNCH_CHUNK_BYTES (FAT_BLOCK_SIZE * 8U)

static uint8_t stage_buf[LAUNCH_CHUNK_BYTES];
static char    stage_path[USB_MAX_PATH_LEN];

static void wait_vbus_settle_ms(uint16_t ms) {
    /* Timer 1 is safe to use after vfs_usb_cleanup() releases Timer 2 */
    uint32_t target_ticks = (uint32_t)ms * 33U;
    timer_Disable(1);
    timer_Set(1, 0);
    timer_Enable(1, TIMER_32K, TIMER_0INT, TIMER_UP);
    while (timer_Get(1) < target_ticks) {
        /* Allow USB flash drive controller to discharge and reset */
    }
    timer_Disable(1);
}

static void build_path(const char *cwd, const char *name, char out[USB_MAX_PATH_LEN]) {
    size_t len = strlen(cwd);
    if (len == 1 && cwd[0] == '/') {
        out[0] = '/';
        strncpy(&out[1], name, USB_MAX_PATH_LEN - 2);
        out[USB_MAX_PATH_LEN - 1] = '\0';
    } else {
        strncpy(out, cwd, USB_MAX_PATH_LEN - 1);
        out[USB_MAX_PATH_LEN - 1] = '\0';
        size_t cur = strlen(out);
        if (cur + 1 < USB_MAX_PATH_LEN) {
            out[cur++] = '/';
            strncpy(&out[cur], name, USB_MAX_PATH_LEN - cur - 1);
            out[USB_MAX_PATH_LEN - 1] = '\0';
        }
    }
}

static bool has_ci_ext(const char *name, const char *ext3) {
    const char *dot = strrchr(name, '.');
    if (!dot || strlen(dot + 1) != 3) {
        return false;
    }
    for (int i = 0; i < 3; i++) {
        char a = dot[1 + i];
        char b = ext3[i];
        if (a >= 'a' && a <= 'z') a -= 32;
        if (b >= 'a' && b <= 'z') b -= 32;
        if (a != b) return false;
    }
    return true;
}

static bool shares_prefix4(const char *a, const char *b) {
    size_t n = 0;
    while (n < 4 && a[n] != '\0' && a[n] != '.' && b[n] != '\0' && b[n] != '.') {
        char ca = a[n];
        char cb = b[n];
        if (ca >= 'a' && ca <= 'z') ca -= 32;
        if (cb >= 'a' && cb <= 'z') cb -= 32;
        if (ca != cb) return false;
        n++;
    }
    return (n >= 3);
}

const char *launcher_strerror(launch_err_t err) {
    switch (err) {
        case LAUNCH_ERR_INVALID_TYPE: return "Not a runnable .8xp program";
        case LAUNCH_ERR_NOT_MOUNTED:  return "USB drive not mounted";
        case LAUNCH_ERR_NO_RAM:       return "Not enough RAM to run";
        case LAUNCH_ERR_IO_FAILED:    return "Failed to stage program";
        case LAUNCH_ERR_OS_REJECTED:  return "TI-OS failed to start prgm";
        default:                      return "Launch error";
    }
}

bool launcher_usb_has_companions(const usb_vfs_ctx_t *usb, const char *target_usb_name) {
    for (size_t i = 0; i < usb->dir_list.count; i++) {
        const usb_entry_t *e = &usb->dir_list.entries[i];
        if (e->is_dir || strcmp(e->name, target_usb_name) == 0) {
            continue;
        }
        /* Flag .8xv AppVars or files sharing a name prefix (e.g., TIBOYCE + TIBOYCFG.8xv) */
        if (has_ci_ext(e->name, "8XV") ||
            (has_ci_ext(e->name, "8XP") && shares_prefix4(e->name, target_usb_name))) {
            return true;
        }
    }
    return false;
}

launch_err_t launcher_run_calc_prgm(
    usb_vfs_ctx_t *usb,
    const calc_entry_t *entry,
    os_runprgm_callback_t on_return
) {
    if (entry->type != OS_TYPE_PRGM && entry->type != OS_TYPE_PROT_PRGM) {
        return LAUNCH_ERR_INVALID_TYPE;
    }

    if (os_MemChk(NULL) < ((size_t)entry->size + 512U)) {
        return LAUNCH_ERR_NO_RAM;
    }

    run_handoff_t handoff;
    memset(&handoff, 0, sizeof(handoff));
    handoff.delete_on_return = false;
    handoff.return_pane = 0;

    vfs_usb_cleanup(usb);
    gfx_End();
    wait_vbus_settle_ms(300);

    os_RunPrgm(entry->raw_name, &handoff, sizeof(handoff), on_return);

    gfx_Begin();
    gfx_SetDrawBuffer();
    vfs_usb_init(usb);
    return LAUNCH_ERR_OS_REJECTED;
}

launch_err_t launcher_run_usb_prgm(
    usb_vfs_ctx_t *usb,
    const usb_entry_t *usb_entry,
    bool keep_installed,
    os_runprgm_callback_t on_return
) {
    if (!usb->fat_mounted) {
        return LAUNCH_ERR_NOT_MOUNTED;
    }

    build_path(usb->cwd, usb_entry->name, stage_path);

    fat_file_t src;
    if (fat_OpenFile(&usb->fat, stage_path, 0, &src) != FAT_SUCCESS) {
        return LAUNCH_ERR_IO_FAILED;
    }

    uint32_t file_size = fat_GetFileSize(&src);
    if (file_size < TI_FILE_MIN_OVERHEAD || fat_ReadFile(&src, 1, stage_buf) != 1) {
        fat_CloseFile(&src);
        return LAUNCH_ERR_IO_FAILED;
    }

    size_t first_valid = (file_size < FAT_BLOCK_SIZE) ? (size_t)file_size : FAT_BLOCK_SIZE;
    ti_file_meta_t meta;
    if (!ti_format_inspect_usb_file(stage_buf, first_valid, file_size, usb_entry->name, &meta) ||
        !meta.is_ti_file ||
        (meta.var_type != OS_TYPE_PRGM && meta.var_type != OS_TYPE_PROT_PRGM)) {
        fat_CloseFile(&src);
        return LAUNCH_ERR_INVALID_TYPE;
    }

    if (os_MemChk(NULL) < ((size_t)meta.payload_size + 512U)) {
        fat_CloseFile(&src);
        return LAUNCH_ERR_NO_RAM;
    }

    bool existed_before = false;
    uint8_t probe = ti_OpenVar(meta.var_name, "r", meta.var_type);
    if (probe) {
        existed_before = true;
        ti_Close(probe);
    }

    uint8_t slot = ti_OpenVar(meta.var_name, "w", meta.var_type);
    if (!slot) {
        fat_CloseFile(&src);
        return LAUNCH_ERR_IO_FAILED;
    }

    ui_progress_t prog;
    ui_progress_begin(&prog, "Staging Program...", meta.var_name, meta.payload_size, true);

    size_t start_offset = meta.data_offset;
    size_t avail_first = (first_valid > start_offset) ? (first_valid - start_offset) : 0U;
    uint16_t rem = meta.payload_size;
    uint32_t copied = 0;
    bool ok = true;

    if (avail_first > 0 && rem > 0) {
        size_t n = (rem < avail_first) ? rem : avail_first;
        if (ti_Write(&stage_buf[start_offset], 1, n, slot) != n) {
            ok = false;
        } else {
            rem = (uint16_t)(rem - n);
            copied += (uint32_t)n;
            if (!ui_progress_update(&prog, copied, NULL)) ok = false;
        }
    }

    uint32_t pos = (uint32_t)first_valid;
    while (ok && rem > 0) {
        uint32_t rem_file = file_size - pos;
        if (rem_file == 0) {
            ok = false;
            break;
        }
        uint32_t chunk = (rem_file < LAUNCH_CHUNK_BYTES) ? rem_file : LAUNCH_CHUNK_BYTES;
        uint24_t blocks = (uint24_t)((chunk + FAT_BLOCK_SIZE - 1U) / FAT_BLOCK_SIZE);

        if (fat_ReadFile(&src, blocks, stage_buf) != blocks) {
            ok = false;
            break;
        }

        size_t n = (rem < chunk) ? rem : (size_t)chunk;
        if (ti_Write(stage_buf, 1, n, slot) != n) {
            ok = false;
            break;
        }

        rem = (uint16_t)(rem - n);
        copied += (uint32_t)n;
        pos += chunk;

        if (!ui_progress_update(&prog, copied, NULL)) {
            ok = false;
            break;
        }
    }

    ui_progress_end(&prog);
    fat_CloseFile(&src);

    if (!ok) {
        ti_Close(slot);
        ti_DeleteVar(meta.var_name, meta.var_type);
        return LAUNCH_ERR_IO_FAILED;
    }

    /*
     * Archive when keep_installed is true so os_RunPrgm executes a copy in userMem
     * without consuming the installed variable when CEFILEMGR reloads afterward.
     */
    if (keep_installed) {
        ti_SetArchiveStatus(true, slot);
    }
    ti_Close(slot);

    run_handoff_t handoff;
    memset(&handoff, 0, sizeof(handoff));
    strncpy(handoff.cleanup_name, meta.var_name, 8);
    handoff.cleanup_type = meta.var_type;
    handoff.delete_on_return = (!keep_installed && !existed_before);
    handoff.return_pane = 1;

    vfs_usb_cleanup(usb);
    gfx_End();

    os_RunPrgm(meta.var_name, &handoff, sizeof(handoff), on_return);

    gfx_Begin();
    gfx_SetDrawBuffer();
    vfs_usb_init(usb);
    return LAUNCH_ERR_OS_REJECTED;
}