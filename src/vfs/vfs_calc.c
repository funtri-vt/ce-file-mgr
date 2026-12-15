#include "vfs_calc.h"
#include <string.h>
#include <fileioc.h>
#include <ti/vars.h>

static void format_display_name(const char *raw, char out[9], bool *is_hidden) {
    memset(out, 0, 9);
    strncpy(out, raw, 8);

    /* TI-OS hides programs/AppVars by subtracting 0x40 from the first char */
    if ((uint8_t)out[0] > 0 && (uint8_t)out[0] < 0x20) {
        *is_hidden = true;
        out[0] = (char)((uint8_t)out[0] + 0x40);
    } else {
        *is_hidden = false;
    }
}

void vfs_calc_scan(calc_vfs_list_t *list) {
    void *vat_ptr = NULL;
    uint8_t var_type = 0;
    char *var_name = NULL;

    list->count = 0;

    while ((var_name = ti_DetectAny(&vat_ptr, NULL, &var_type)) != NULL) {
        if (list->count >= CALC_MAX_ENTRIES) {
            break;
        }

        /* Skip system/temporary variables starting with '#', '!', or invalid tokens */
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

        strncpy(entry->raw_name, var_name, 8);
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