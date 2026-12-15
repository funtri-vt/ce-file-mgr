#include "vfs_calc.h"
#include <string.h>
#include <fileioc.h>
#include <ti/vars.h>

#define TI_CHAR_THETA 0x5B

/* -------------------------------------------------------------------------
 * Internal Helpers
 * ------------------------------------------------------------------------- */

static bool is_valid_first_char(uint8_t c) {
    return (c >= 'A' && c <= 'Z') || (c == TI_CHAR_THETA);
}

static bool is_valid_body_char(uint8_t c) {
    return is_valid_first_char(c) || (c >= '0' && c <= '9');
}

static bool is_named_var_type(uint8_t type) {
    return (type == OS_TYPE_PRGM ||
            type == OS_TYPE_PROT_PRGM ||
            type == OS_TYPE_APPVAR);
}

static bool var_exists(const char *raw_name, uint8_t type) {
    uint8_t slot = ti_OpenVar(raw_name, "r", type);
    if (slot) {
        ti_Close(slot);
        return true;
    }
    return false;
}

static bool has_ram_for_unarchive(uint16_t size) {
    size_t free_ram = os_MemChk(NULL);
    return free_ram >= ((size_t)size + CALC_RAM_MARGIN);
}

static void format_display_name(const char *raw, char out[9], bool *is_hidden) {
    memset(out, 0, 9);
    strncpy(out, raw, CALC_MAX_NAME_LEN);

    /* TI-OS hides programs/AppVars by subtracting 0x40 from the first char */
    uint8_t first = (uint8_t)out[0];
    if (first > 0 && first < 0x20) {
        *is_hidden = true;
        out[0] = (char)(first + 0x40);
    } else {
        *is_hidden = false;
    }
}

/* -------------------------------------------------------------------------
 * Public Scanning & Metadata API
 * ------------------------------------------------------------------------- */

void vfs_calc_scan(calc_vfs_list_t *list) {
    void *vat_ptr = NULL;
    uint8_t var_type = 0;
    char *var_name = NULL;

    list->count = 0;

    while ((var_name = ti_DetectAny(&vat_ptr, NULL, &var_type)) != NULL) {
        if (list->count >= CALC_MAX_ENTRIES) {
            break;
        }

        /* Skip system/temporary variables starting with '#', '!', or null */
        uint8_t first = (uint8_t)var_name[0];
        if (first == '#' || first == '!' || first == 0) {
            continue;
        }

        uint8_t slot = ti_OpenVar(var_name, "r", var_type);
        if (!slot) {
            continue;
        }

        calc_entry_t *entry = &list->entries[list->count];
        memset(entry, 0, sizeof(*entry));

        strncpy(entry->raw_name, var_name, CALC_MAX_NAME_LEN);
        format_display_name(var_name, entry->display_name, &entry->hidden);

        entry->type     = var_type;
        entry->size     = ti_GetSize(slot);
        entry->archived = ti_IsArchived(slot);
        entry->locked   = (var_type == OS_TYPE_PROT_PRGM);
        entry->selected = false;

        ti_Close(slot);
        list->count++;
    }
}

const char *vfs_calc_type_label(uint8_t type) {
    switch (type) {
        case OS_TYPE_PRGM:      return "PRGM";
        case OS_TYPE_PROT_PRGM: return "PROT";
        case OS_TYPE_APPVAR:    return "APPV";
        case OS_TYPE_REAL:      return "REAL";
        case OS_TYPE_CPLX:      return "CPLX";
        case OS_TYPE_REAL_LIST: return "LIST";
        case OS_TYPE_CPLX_LIST: return "CLST";
        case OS_TYPE_MATRIX:    return "MATX";
        case OS_TYPE_STR:       return "STRN";
        case OS_TYPE_EQU:       return "EQU ";
        case OS_TYPE_PIC:       return "PIC ";
        case OS_TYPE_GDB:       return "GDB ";
        default:                return "VAR ";
    }
}

const char *vfs_calc_strerror(calc_op_result_t err) {
    switch (err) {
        case CALC_OK:                   return "Success";
        case CALC_ERR_NOT_FOUND:        return "Variable not found";
        case CALC_ERR_ALREADY_EXISTS:   return "Name already exists";
        case CALC_ERR_INVALID_NAME:     return "Invalid TI-OS name";
        case CALC_ERR_UNSUPPORTED_TYPE: return "Unsupported var type";
        case CALC_ERR_NO_RAM:           return "Not enough free RAM";
        case CALC_ERR_OS_FAILED:        return "TI-OS operation failed";
        default:                        return "Unknown error";
    }
}

bool vfs_calc_validate_name(const char *name) {
    if (name == NULL) {
        return false;
    }

    size_t len = strlen(name);
    if (len == 0 || len > CALC_MAX_NAME_LEN) {
        return false;
    }

    if (!is_valid_first_char((uint8_t)name[0])) {
        return false;
    }

    for (size_t i = 1; i < len; i++) {
        if (!is_valid_body_char((uint8_t)name[i])) {
            return false;
        }
    }

    return true;
}

/* -------------------------------------------------------------------------
 * Variable Operations: Archive, Lock, Hide, Delete, Rename
 * ------------------------------------------------------------------------- */

calc_op_result_t vfs_calc_set_archived(calc_entry_t *entry, bool archive) {
    if (entry == NULL) {
        return CALC_ERR_NOT_FOUND;
    }
    if (entry->archived == archive) {
        return CALC_OK;
    }

    /* Unarchiving allocates the full variable size in user RAM */
    if (!archive && !has_ram_for_unarchive(entry->size)) {
        return CALC_ERR_NO_RAM;
    }

    uint8_t slot = ti_OpenVar(entry->raw_name, "r", entry->type);
    if (!slot) {
        return CALC_ERR_NOT_FOUND;
    }

    int ok = ti_SetArchiveStatus(archive, slot);
    bool now_archived = ti_IsArchived(slot);
    ti_Close(slot);

    if (!ok || now_archived != archive) {
        return CALC_ERR_OS_FAILED;
    }

    entry->archived = archive;
    return CALC_OK;
}

calc_op_result_t vfs_calc_set_locked(calc_entry_t *entry, bool lock) {
    if (entry == NULL) {
        return CALC_ERR_NOT_FOUND;
    }
    if (entry->type != OS_TYPE_PRGM && entry->type != OS_TYPE_PROT_PRGM) {
        return CALC_ERR_UNSUPPORTED_TYPE;
    }

    uint8_t target_type = lock ? OS_TYPE_PROT_PRGM : OS_TYPE_PRGM;
    if (entry->type == target_type) {
        return CALC_OK;
    }

    /* Prevent duplicate name collision under target program type */
    if (var_exists(entry->raw_name, target_type)) {
        return CALC_ERR_ALREADY_EXISTS;
    }

    bool was_archived = entry->archived;
    if (was_archived) {
        calc_op_result_t unarc = vfs_calc_set_archived(entry, false);
        if (unarc != CALC_OK) {
            return unarc;
        }
    }

    uint8_t slot = ti_OpenVar(entry->raw_name, "r", entry->type);
    if (!slot) {
        return CALC_ERR_NOT_FOUND;
    }

    /* eZ80 VAT entry starts at vat[0] with the variable type byte */
    uint8_t *vat = (uint8_t *)ti_GetVATPtr(slot);
    if (vat == NULL || vat[0] != entry->type) {
        ti_Close(slot);
        return CALC_ERR_OS_FAILED;
    }

    vat[0] = target_type;
    ti_Close(slot);

    entry->type = target_type;
    entry->locked = lock;

    if (was_archived) {
        vfs_calc_set_archived(entry, true);
    }

    return CALC_OK;
}

calc_op_result_t vfs_calc_set_hidden(calc_entry_t *entry, bool hide) {
    if (entry == NULL) {
        return CALC_ERR_NOT_FOUND;
    }
    if (!is_named_var_type(entry->type)) {
        return CALC_ERR_UNSUPPORTED_TYPE;
    }
    if (entry->hidden == hide) {
        return CALC_OK;
    }

    uint8_t clean_first = (uint8_t)entry->display_name[0];
    if (!is_valid_first_char(clean_first)) {
        return CALC_ERR_INVALID_NAME;
    }

    char target_raw[9];
    memcpy(target_raw, entry->raw_name, sizeof(target_raw));
    target_raw[0] = hide ? (char)(clean_first - 0x40) : (char)clean_first;

    if (var_exists(target_raw, entry->type)) {
        return CALC_ERR_ALREADY_EXISTS;
    }

    bool was_archived = entry->archived;
    if (was_archived) {
        calc_op_result_t unarc = vfs_calc_set_archived(entry, false);
        if (unarc != CALC_OK) {
            return unarc;
        }
    }

    uint8_t slot = ti_OpenVar(entry->raw_name, "r", entry->type);
    if (!slot) {
        return CALC_ERR_NOT_FOUND;
    }

    /*
     * In the eZ80 VAT (grows downward from vat[0]):
     *   vat[-7] = name length (1..8)
     *   vat[-8] = first character of variable name
     */
    uint8_t *vat = (uint8_t *)ti_GetVATPtr(slot);
    if (vat == NULL || vat[-7] < 1 || vat[-7] > CALC_MAX_NAME_LEN ||
        vat[-8] != (uint8_t)entry->raw_name[0]) {
        ti_Close(slot);
        return CALC_ERR_OS_FAILED;
    }

    vat[-8] = (uint8_t)target_raw[0];
    ti_Close(slot);

    entry->raw_name[0] = target_raw[0];
    entry->hidden = hide;

    if (was_archived) {
        vfs_calc_set_archived(entry, true);
    }

    return CALC_OK;
}

calc_op_result_t vfs_calc_delete(const calc_entry_t *entry) {
    if (entry == NULL) {
        return CALC_ERR_NOT_FOUND;
    }

    int deleted = ti_DeleteVar(entry->raw_name, entry->type);
    return (deleted != 0) ? CALC_OK : CALC_ERR_OS_FAILED;
}

calc_op_result_t vfs_calc_rename(calc_entry_t *entry, const char *new_name) {
    if (entry == NULL) {
        return CALC_ERR_NOT_FOUND;
    }
    if (!is_named_var_type(entry->type)) {
        return CALC_ERR_UNSUPPORTED_TYPE;
    }
    if (!vfs_calc_validate_name(new_name)) {
        return CALC_ERR_INVALID_NAME;
    }

    char clean_new[9];
    memset(clean_new, 0, sizeof(clean_new));
    strncpy(clean_new, new_name, CALC_MAX_NAME_LEN);

    /* Preserve hidden state if the variable was hidden before renaming */
    char target_raw[9];
    memcpy(target_raw, clean_new, sizeof(target_raw));
    if (entry->hidden) {
        target_raw[0] = (char)((uint8_t)target_raw[0] - 0x40);
    }

    if (strcmp(entry->raw_name, target_raw) == 0) {
        return CALC_OK;
    }

    /* Rename using visible name first via ti_RenameVar, then restore hidden flag */
    bool was_hidden = entry->hidden;
    if (was_hidden) {
        calc_op_result_t unhide = vfs_calc_set_hidden(entry, false);
        if (unhide != CALC_OK) {
            return unhide;
        }
    }

    uint8_t res = ti_RenameVar(entry->raw_name, clean_new, entry->type);
    if (res != 0) {
        if (was_hidden) {
            vfs_calc_set_hidden(entry, true);
        }
        return (res == 1) ? CALC_ERR_ALREADY_EXISTS : CALC_ERR_OS_FAILED;
    }

    memcpy(entry->raw_name, clean_new, sizeof(entry->raw_name));
    memcpy(entry->display_name, clean_new, sizeof(entry->display_name));

    if (was_hidden) {
        vfs_calc_set_hidden(entry, true);
    }

    return CALC_OK;
}