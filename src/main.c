#include <stdbool.h>
#include <string.h>
#include <tice.h>
#include <keypadc.h>
#include <graphx.h>
#include <fileioc.h>
#include <ti/vars.h>
#include "vfs/vfs_usb.h"
#include "vfs/vfs_calc.h"
#include "transfer/copy_engine.h"
#include "transfer/ti_format.h"
#include "transfer/launcher.h"
#include "ui/ui_progress.h"

#define VISIBLE_ROWS   15
#define MAX_MENU_ITEMS 14

typedef enum {
    PANE_CALC = 0,
    PANE_USB  = 1
} active_pane_t;

typedef enum {
    UI_MODE_BROWSE = 0,
    UI_MODE_HELP,
    UI_MODE_FILE_MENU,
    UI_MODE_TEXT_INPUT,
    UI_MODE_CONFIRM,
    UI_MODE_DIR_PICKER
} ui_mode_t;

typedef enum {
    ACT_RUN_PRGM = 0,
    ACT_RUN_KEEP_PRGM,
    ACT_COPY_SINGLE,
    ACT_MOVE_SINGLE,
    ACT_COPY_BATCH,
    ACT_MOVE_BATCH,
    ACT_DELETE_BATCH,
    ACT_USB_COPY_DIR,
    ACT_USB_MOVE_DIR,
    ACT_USB_COPY_DIR_BATCH,
    ACT_USB_MOVE_DIR_BATCH,
    ACT_CALC_ARCHIVE,
    ACT_CALC_LOCK,
    ACT_CALC_HIDE,
    ACT_CALC_RENAME,
    ACT_DELETE_SINGLE,
    ACT_NEW_FOLDER,
    ACT_SELECT_ALL,
    ACT_CLEAR_MARKS,
    ACT_INVERT_MARKS,
    ACT_REFRESH,
    ACT_CLOSE_MENU
} menu_action_id_t;

typedef enum {
    TEXT_PURPOSE_CALC_RENAME = 0,
    TEXT_PURPOSE_USB_MKDIR
} text_purpose_t;

typedef struct {
    const char      *label;
    menu_action_id_t id;
} menu_item_t;

typedef struct {
    size_t cursor;
    size_t scroll;
} pane_view_t;

/* Keep all large state structures in .bss (outside the 4 KiB eZ80 stack) */
static usb_vfs_ctx_t    usb_ctx;
static calc_vfs_list_t  calc_list;
static menu_item_t      menu_items[MAX_MENU_ITEMS];
static size_t           menu_count = 0;
static size_t           menu_cursor = 0;
static char             status_toast[42] = "Press [ALPHA] for Help";
static bool             menu_is_tools = false;
static text_purpose_t   text_purpose = TEXT_PURPOSE_CALC_RENAME;
static char             text_title[30];
static char             text_buf[9];
static size_t           text_len = 0;
static size_t           text_max_len = 8;
static bool             text_digit_mode = false;
static bool             text_allow_theta = true;
static bool             text_allow_underscore = false;
static bool             gc_redraw_pending = false;

/* Scratch buffers in .bss for preserving marks across full rescans */
static char             saved_calc_marks[CALC_MAX_ENTRIES][9];
static char             saved_usb_marks[USB_MAX_ENTRIES][14];

/* Confirmation modal state */
static menu_action_id_t pending_action = ACT_CLOSE_MENU;
static char             confirm_title[28];
static char             confirm_line1[38];
static char             confirm_line2[38];

/* Separate .bss folder-picker state (preserves usb_ctx.cwd and '*' marks) */
#define PICKER_VISIBLE_ROWS 12

static char             picker_cwd[USB_MAX_PATH_LEN];
static char             picker_backup[USB_MAX_PATH_LEN];
static char             picker_entries[USB_MAX_ENTRIES][14];
static size_t           picker_count = 0;
static size_t           picker_cursor = 0;
static size_t           picker_scroll = 0;
static menu_action_id_t picker_action = ACT_CLOSE_MENU;
static fat_dir_t        picker_dir;
static fat_dir_entry_t  picker_raw;

static int app_loop(active_pane_t initial_pane);
static size_t count_selected_usb_files(void);

/* -------------------------------------------------------------------------
 * Program Return & TI-OS Garbage Collection Hooks
 * ------------------------------------------------------------------------- */

static int on_prgm_return(void *data, int retval) {
    const run_handoff_t *handoff = (const run_handoff_t *)data;
    active_pane_t pane = PANE_CALC;

    if (handoff != NULL) {
        if (handoff->delete_on_return && handoff->cleanup_name[0] != '\0') {
            ti_DeleteVar(handoff->cleanup_name, handoff->cleanup_type);
        }
        pane = (handoff->return_pane == 1) ? PANE_USB : PANE_CALC;
    }

    memset(status_toast, 0, sizeof(status_toast));
    if (retval != 0) {
        strcpy(status_toast, "Prgm exit code: ");
        char num[12];
        int v = retval;
        size_t pos = 0;
        if (v < 0) {
            num[pos++] = '-';
            v = -v;
        }
        char rev[10];
        size_t r = 0;
        do {
            rev[r++] = (char)('0' + (v % 10));
            v /= 10;
        } while (v > 0);
        while (r > 0) {
            num[pos++] = rev[--r];
        }
        num[pos] = '\0';
        strncat(status_toast, num, sizeof(status_toast) - strlen(status_toast) - 1);
    } else {
        strncpy(status_toast, "Returned from program (0)", sizeof(status_toast) - 1);
    }

    return app_loop(pane);
}

static void on_gc_start(void) {
    gfx_End();
}

static void on_gc_end(void) {
    gfx_Begin();
    gfx_SetDrawBuffer();
    gfx_SetTextTransparentColor(254);
    gfx_SetTextBGColor(254);
    gc_redraw_pending = true;
}

/* -------------------------------------------------------------------------
 * Helpers
 * ------------------------------------------------------------------------- */

static void set_toast(const char *msg) {
    memset(status_toast, 0, sizeof(status_toast));
    strncpy(status_toast, msg, sizeof(status_toast) - 1);
}

static void set_batch_toast(const char *verb, size_t count, const char *noun) {
    memset(status_toast, 0, sizeof(status_toast));
    strncpy(status_toast, verb, sizeof(status_toast) - 1);

    size_t len = strlen(status_toast);
    if (len + 2 < sizeof(status_toast)) {
        status_toast[len++] = ' ';
        char rev[10];
        size_t r = 0;
        size_t v = count;
        do {
            rev[r++] = (char)('0' + (v % 10U));
            v /= 10U;
        } while (v > 0U && r < sizeof(rev));
        while (r > 0 && len + 1 < sizeof(status_toast)) {
            status_toast[len++] = rev[--r];
        }
        status_toast[len] = '\0';
    }

    strncat(status_toast, " ", sizeof(status_toast) - strlen(status_toast) - 1);
    strncat(status_toast, noun, sizeof(status_toast) - strlen(status_toast) - 1);
}

static void append_uint(char *dst, size_t dst_size, size_t val) {
    size_t len = strlen(dst);
    char rev[10];
    size_t r = 0;
    do {
        rev[r++] = (char)('0' + (val % 10U));
        val /= 10U;
    } while (val > 0U && r < sizeof(rev));
    while (r > 0 && len + 1 < dst_size) {
        dst[len++] = rev[--r];
    }
    dst[len] = '\0';
}

static void set_batch_skip_toast(const char *verb, size_t done, size_t skipped) {
    memset(status_toast, 0, sizeof(status_toast));
    strncpy(status_toast, verb, sizeof(status_toast) - 1);
    strncat(status_toast, " ", sizeof(status_toast) - strlen(status_toast) - 1);
    append_uint(status_toast, sizeof(status_toast), done);
    strncat(status_toast, " (+", sizeof(status_toast) - strlen(status_toast) - 1);
    append_uint(status_toast, sizeof(status_toast), skipped);
    strncat(status_toast, " dir skip)", sizeof(status_toast) - strlen(status_toast) - 1);
}

static void open_text_input(
    text_purpose_t purpose,
    const char *title,
    const char *initial,
    size_t max_len,
    bool allow_theta,
    bool allow_underscore
) {
    if (max_len >= sizeof(text_buf)) {
        max_len = sizeof(text_buf) - 1;
    }
    text_purpose = purpose;
    text_max_len = max_len;
    text_allow_theta = allow_theta;
    text_allow_underscore = allow_underscore;
    text_digit_mode = false;

    memset(text_title, 0, sizeof(text_title));
    strncpy(text_title, title, sizeof(text_title) - 1);
    memset(text_buf, 0, sizeof(text_buf));
    strncpy(text_buf, initial, max_len);
    text_len = strlen(text_buf);
}

static void apply_mass_select(menu_action_id_t act, active_pane_t pane) {
    size_t count = 0;

    if (pane == PANE_CALC) {
        for (size_t i = 0; i < calc_list.count; i++) {
            if (act == ACT_SELECT_ALL)       calc_list.entries[i].selected = true;
            else if (act == ACT_CLEAR_MARKS) calc_list.entries[i].selected = false;
            else                             calc_list.entries[i].selected = !calc_list.entries[i].selected;
            if (calc_list.entries[i].selected) count++;
        }
    } else if (usb_ctx.state == USB_STATE_MOUNTED) {
        for (size_t i = 0; i < usb_ctx.dir_list.count; i++) {
            usb_entry_t *ue = &usb_ctx.dir_list.entries[i];
            if (ue->is_parent) {
                ue->selected = false;
                continue;
            }
            if (act == ACT_SELECT_ALL)       ue->selected = true;
            else if (act == ACT_CLEAR_MARKS) ue->selected = false;
            else                             ue->selected = !ue->selected;
            if (ue->selected) count++;
        }
    }

    memset(status_toast, 0, sizeof(status_toast));
    if (act == ACT_CLEAR_MARKS) {
        strcpy(status_toast, "Cleared marks");
    } else if (count == 0) {
        strcpy(status_toast, "No items marked");
    } else {
        strcpy(status_toast, act == ACT_SELECT_ALL ? "Selected (" : "Inverted (");
        append_uint(status_toast, sizeof(status_toast), count);
        strncat(status_toast, ")", sizeof(status_toast) - strlen(status_toast) - 1);
    }
}

static bool ci_equals(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a++;
        char cb = *b++;
        if (ca >= 'a' && ca <= 'z') ca -= 32;
        if (cb >= 'a' && cb <= 'z') cb -= 32;
        if (ca != cb) return false;
    }
    return (*a == '\0' && *b == '\0');
}

static void build_usb_item_path(const char *name, char out[USB_MAX_PATH_LEN]) {
    size_t cwd_len = strlen(usb_ctx.cwd);
    if (cwd_len == 1 && usb_ctx.cwd[0] == '/') {
        out[0] = '/';
        strncpy(&out[1], name, USB_MAX_PATH_LEN - 2);
        out[USB_MAX_PATH_LEN - 1] = '\0';
    } else {
        strncpy(out, usb_ctx.cwd, USB_MAX_PATH_LEN - 1);
        out[USB_MAX_PATH_LEN - 1] = '\0';
        size_t cur = strlen(out);
        if (cur + 1 < USB_MAX_PATH_LEN) {
            out[cur++] = '/';
            strncpy(&out[cur], name, USB_MAX_PATH_LEN - cur - 1);
            out[USB_MAX_PATH_LEN - 1] = '\0';
        }
    }
}

static void picker_clamp_view(void) {
    if (picker_count == 0) {
        picker_cursor = 0;
        picker_scroll = 0;
        return;
    }
    if (picker_cursor >= picker_count) {
        picker_cursor = picker_count - 1;
    }
    if (picker_cursor < picker_scroll) {
        picker_scroll = picker_cursor;
    }
    if (picker_cursor >= picker_scroll + PICKER_VISIBLE_ROWS) {
        picker_scroll = picker_cursor - PICKER_VISIBLE_ROWS + 1;
    }
}

static bool picker_scan_dir(void) {
    if (usb_ctx.state != USB_STATE_MOUNTED) {
        return false;
    }
    if (fat_OpenDir(&usb_ctx.fat, picker_cwd, &picker_dir) != FAT_SUCCESS) {
        return false;
    }

    picker_count = 0;
    if (strcmp(picker_cwd, "/") != 0) {
        strcpy(picker_entries[picker_count++], "..");
    }

    while (fat_ReadDir(&picker_dir, &picker_raw) == FAT_SUCCESS) {
        if (picker_raw.name[0] == '\0') {
            break;
        }
        if ((picker_raw.attrib & FAT_VOLLABEL) ||
            strcmp(picker_raw.name, ".") == 0 ||
            strcmp(picker_raw.name, "..") == 0) {
            continue;
        }
        if ((picker_raw.attrib & FAT_DIR) == 0) {
            continue;
        }
        if (picker_count >= USB_MAX_ENTRIES) {
            continue;
        }

        size_t pos = picker_count;
        while (pos > 0) {
            if (strcmp(picker_entries[pos - 1], "..") == 0) {
                break;
            }
            if (strcmp(picker_entries[pos - 1], picker_raw.name) <= 0) {
                break;
            }
            strcpy(picker_entries[pos], picker_entries[pos - 1]);
            pos--;
        }
        strncpy(picker_entries[pos], picker_raw.name, 13);
        picker_entries[pos][13] = '\0';
        picker_count++;
    }

    fat_CloseDir(&picker_dir);
    picker_cursor = 0;
    picker_scroll = 0;
    return true;
}

static bool picker_open(menu_action_id_t act) {
    if (usb_ctx.state != USB_STATE_MOUNTED) {
        set_toast("USB not mounted");
        return false;
    }
    if ((act == ACT_USB_COPY_DIR_BATCH || act == ACT_USB_MOVE_DIR_BATCH) &&
        count_selected_usb_files() == 0) {
        set_toast("No files marked");
        return false;
    }

    picker_action = act;
    strncpy(picker_cwd, usb_ctx.cwd, USB_MAX_PATH_LEN - 1);
    picker_cwd[USB_MAX_PATH_LEN - 1] = '\0';

    if (!picker_scan_dir()) {
        set_toast("Cannot open folder");
        return false;
    }
    return true;
}

static bool picker_enter_dir(const char *name) {
    strcpy(picker_backup, picker_cwd);

    if (strcmp(name, "..") == 0) {
        char *last_slash = strrchr(picker_cwd, '/');
        if (last_slash == NULL || last_slash == picker_cwd) {
            strcpy(picker_cwd, "/");
        } else {
            *last_slash = '\0';
        }
    } else {
        size_t cwd_len = strlen(picker_cwd);
        size_t name_len = strlen(name);
        bool at_root = (cwd_len == 1 && picker_cwd[0] == '/');
        if (cwd_len + (at_root ? 0U : 1U) + name_len >= USB_MAX_PATH_LEN) {
            set_toast("Path too long");
            return false;
        }
        if (!at_root) {
            strcat(picker_cwd, "/");
        }
        strcat(picker_cwd, name);
    }

    if (!picker_scan_dir()) {
        strcpy(picker_cwd, picker_backup);
        set_toast("Cannot open folder");
        return false;
    }
    return true;
}

static bool is_8xp_filename(const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot || strlen(dot + 1) != 3) {
        return false;
    }
    const char ext[3] = {'8', 'X', 'P'};
    for (int i = 0; i < 3; i++) {
        char c = dot[1 + i];
        if (c >= 'a' && c <= 'z') c -= 32;
        if (c != ext[i]) return false;
    }
    return true;
}

static void clamp_view(pane_view_t *view, size_t count) {
    if (count == 0) {
        view->cursor = 0;
        view->scroll = 0;
        return;
    }
    if (view->cursor >= count) {
        view->cursor = count - 1;
    }
    if (view->cursor < view->scroll) {
        view->scroll = view->cursor;
    }
    if (view->cursor >= view->scroll + VISIBLE_ROWS) {
        view->scroll = view->cursor - VISIBLE_ROWS + 1;
    }
}

static void focus_usb_filename(pane_view_t *usb_view, const char *target_name) {
    for (size_t i = 0; i < usb_ctx.dir_list.count; i++) {
        if (ci_equals(usb_ctx.dir_list.entries[i].name, target_name)) {
            usb_view->cursor = i;
            clamp_view(usb_view, usb_ctx.dir_list.count);
            return;
        }
    }
}

static void focus_calc_from_usb_name(pane_view_t *calc_view, const char *usb_filename) {
    if (calc_list.count == 0) {
        return;
    }

    char stem[9];
    memset(stem, 0, sizeof(stem));
    for (size_t i = 0; usb_filename[i] != '\0' && usb_filename[i] != '.' && i < 8; i++) {
        char c = usb_filename[i];
        if (c >= 'a' && c <= 'z') c -= 32;
        stem[i] = c;
    }

    for (size_t i = 0; i < calc_list.count; i++) {
        if (ci_equals(calc_list.entries[i].display_name, stem)) {
            calc_view->cursor = i;
            clamp_view(calc_view, calc_list.count);
            return;
        }
    }

    /* TI-OS appends newly created variables at the end of the VAT */
    calc_view->cursor = calc_list.count - 1;
    clamp_view(calc_view, calc_list.count);
}

static void refresh_all_panes(pane_view_t *calc_view, pane_view_t *usb_view, bool preserve_marks) {
    size_t saved_calc_n = 0;
    size_t saved_usb_n = 0;

    if (preserve_marks) {
        for (size_t i = 0; i < calc_list.count && saved_calc_n < CALC_MAX_ENTRIES; i++) {
            if (calc_list.entries[i].selected) {
                strncpy(saved_calc_marks[saved_calc_n], calc_list.entries[i].raw_name, 8);
                saved_calc_marks[saved_calc_n][8] = '\0';
                saved_calc_n++;
            }
        }
        if (usb_ctx.state == USB_STATE_MOUNTED) {
            for (size_t i = 0; i < usb_ctx.dir_list.count && saved_usb_n < USB_MAX_ENTRIES; i++) {
                if (usb_ctx.dir_list.entries[i].selected && !usb_ctx.dir_list.entries[i].is_parent) {
                    strncpy(saved_usb_marks[saved_usb_n], usb_ctx.dir_list.entries[i].name, 13);
                    saved_usb_marks[saved_usb_n][13] = '\0';
                    saved_usb_n++;
                }
            }
        }
    }

    vfs_calc_scan(&calc_list);
    if (preserve_marks && saved_calc_n > 0) {
        for (size_t i = 0; i < calc_list.count; i++) {
            for (size_t j = 0; j < saved_calc_n; j++) {
                if (strcmp(calc_list.entries[i].raw_name, saved_calc_marks[j]) == 0) {
                    calc_list.entries[i].selected = true;
                    break;
                }
            }
        }
    }
    clamp_view(calc_view, calc_list.count);

    if (usb_ctx.state == USB_STATE_MOUNTED) {
        vfs_usb_scan_dir(&usb_ctx);
        if (preserve_marks && saved_usb_n > 0) {
            for (size_t i = 0; i < usb_ctx.dir_list.count; i++) {
                if (usb_ctx.dir_list.entries[i].is_parent) continue;
                for (size_t j = 0; j < saved_usb_n; j++) {
                    if (strcmp(usb_ctx.dir_list.entries[i].name, saved_usb_marks[j]) == 0) {
                        usb_ctx.dir_list.entries[i].selected = true;
                        break;
                    }
                }
            }
        }
        clamp_view(usb_view, usb_ctx.dir_list.count);
    } else {
        usb_view->cursor = 0;
        usb_view->scroll = 0;
    }
}

static size_t count_selected_items(active_pane_t pane) {
    size_t n = 0;
    if (pane == PANE_CALC) {
        for (size_t i = 0; i < calc_list.count; i++) {
            if (calc_list.entries[i].selected) n++;
        }
    } else {
        for (size_t i = 0; i < usb_ctx.dir_list.count; i++) {
            if (usb_ctx.dir_list.entries[i].selected && !usb_ctx.dir_list.entries[i].is_parent) n++;
        }
    }
    return n;
}

static size_t count_selected_usb_files(void) {
    size_t n = 0;
    for (size_t i = 0; i < usb_ctx.dir_list.count; i++) {
        if (usb_ctx.dir_list.entries[i].selected && !usb_ctx.dir_list.entries[i].is_dir) {
            n++;
        }
    }
    return n;
}

static void build_file_menu(active_pane_t pane, const pane_view_t *calc_view, const pane_view_t *usb_view) {
    menu_count = 0;
    menu_cursor = 0;
    menu_is_tools = false;
    bool usb_ready = (usb_ctx.state == USB_STATE_MOUNTED);
    size_t batch_n = count_selected_items(pane);

    if (pane == PANE_CALC && calc_list.count > 0) {
        const calc_entry_t *e = &calc_list.entries[calc_view->cursor];

        if (e->type == OS_TYPE_PRGM || e->type == OS_TYPE_PROT_PRGM) {
            menu_items[menu_count++] = (menu_item_t){ "Run Program", ACT_RUN_PRGM };
        }

        if (usb_ready) {
            menu_items[menu_count++] = (menu_item_t){ "Copy to USB", ACT_COPY_SINGLE };
            menu_items[menu_count++] = (menu_item_t){ "Move to USB", ACT_MOVE_SINGLE };
            if (batch_n > 0) {
                menu_items[menu_count++] = (menu_item_t){ "Copy Marked -> USB", ACT_COPY_BATCH };
                menu_items[menu_count++] = (menu_item_t){ "Move Marked -> USB", ACT_MOVE_BATCH };
            }
        }

        if (batch_n > 0) {
            menu_items[menu_count++] = (menu_item_t){ "Delete Marked Vars", ACT_DELETE_BATCH };
        }

        menu_items[menu_count++] = (menu_item_t){
            e->archived ? "Unarchive to RAM" : "Archive to Flash",
            ACT_CALC_ARCHIVE
        };

        if (e->type == OS_TYPE_PRGM || e->type == OS_TYPE_PROT_PRGM) {
            menu_items[menu_count++] = (menu_item_t){
                e->locked ? "Unlock Program" : "Lock Program",
                ACT_CALC_LOCK
            };
        }

        if (e->type == OS_TYPE_PRGM || e->type == OS_TYPE_PROT_PRGM || e->type == OS_TYPE_APPVAR) {
            menu_items[menu_count++] = (menu_item_t){
                e->hidden ? "Unhide Variable" : "Hide Variable",
                ACT_CALC_HIDE
            };
            menu_items[menu_count++] = (menu_item_t){ "Rename Variable", ACT_CALC_RENAME };
        }

        menu_items[menu_count++] = (menu_item_t){ "Delete Variable", ACT_DELETE_SINGLE };
    } else if (pane == PANE_USB && usb_ready && usb_ctx.dir_list.count > 0) {
        const usb_entry_t *ue = &usb_ctx.dir_list.entries[usb_view->cursor];

        if (is_8xp_filename(ue->name)) {
            menu_items[menu_count++] = (menu_item_t){ "Run (Temp RAM)", ACT_RUN_PRGM };
            menu_items[menu_count++] = (menu_item_t){ "Install & Run", ACT_RUN_KEEP_PRGM };
        }

        if (!ue->is_dir) {
            menu_items[menu_count++] = (menu_item_t){ "Copy to Folder...", ACT_USB_COPY_DIR };
            menu_items[menu_count++] = (menu_item_t){ "Move to Folder...", ACT_USB_MOVE_DIR };
        }

        menu_items[menu_count++] = (menu_item_t){ "Copy to Calc", ACT_COPY_SINGLE };
        menu_items[menu_count++] = (menu_item_t){ "Move to Calc", ACT_MOVE_SINGLE };

        size_t usb_file_batch_n = count_selected_usb_files();
        if (usb_file_batch_n > 0) {
            menu_items[menu_count++] = (menu_item_t){ "Copy Files -> Calc", ACT_COPY_BATCH };
            menu_items[menu_count++] = (menu_item_t){ "Move Files -> Calc", ACT_MOVE_BATCH };
            menu_items[menu_count++] = (menu_item_t){ "Copy Files -> Dir...", ACT_USB_COPY_DIR_BATCH };
            menu_items[menu_count++] = (menu_item_t){ "Move Files -> Dir...", ACT_USB_MOVE_DIR_BATCH };
        }
        if (batch_n > 0) {
            menu_items[menu_count++] = (menu_item_t){ "Delete Marked", ACT_DELETE_BATCH };
        }

        menu_items[menu_count++] = (menu_item_t){ "Delete File", ACT_DELETE_SINGLE };
    }
}

static void build_tools_menu(active_pane_t pane, const pane_view_t *usb_view) {
    menu_count = 0;
    menu_cursor = 0;
    menu_is_tools = true;

    bool has_markable = false;
    if (pane == PANE_CALC) {
        has_markable = (calc_list.count > 0);
    } else if (usb_ctx.state == USB_STATE_MOUNTED) {
        menu_items[menu_count++] = (menu_item_t){ "New Folder", ACT_NEW_FOLDER };
        if (usb_ctx.dir_list.count > 0) {
            const usb_entry_t *ue = &usb_ctx.dir_list.entries[usb_view->cursor];
            if (ue->is_dir && !ue->is_parent) {
                menu_items[menu_count++] = (menu_item_t){ "Delete Folder", ACT_DELETE_SINGLE };
            }
        }
        for (size_t i = 0; i < usb_ctx.dir_list.count; i++) {
            if (!usb_ctx.dir_list.entries[i].is_parent) {
                has_markable = true;
                break;
            }
        }
        if (count_selected_usb_files() > 0) {
            menu_items[menu_count++] = (menu_item_t){ "Copy Files -> Dir...", ACT_USB_COPY_DIR_BATCH };
            menu_items[menu_count++] = (menu_item_t){ "Move Files -> Dir...", ACT_USB_MOVE_DIR_BATCH };
        }
    }

    if (count_selected_items(pane) > 0) {
        menu_items[menu_count++] = (menu_item_t){ "Delete Marked", ACT_DELETE_BATCH };
    }

    if (has_markable) {
        menu_items[menu_count++] = (menu_item_t){ "Select All", ACT_SELECT_ALL };
        menu_items[menu_count++] = (menu_item_t){ "Clear Marks", ACT_CLEAR_MARKS };
        menu_items[menu_count++] = (menu_item_t){ "Invert Marks", ACT_INVERT_MARKS };
    }

    menu_items[menu_count++] = (menu_item_t){ "Refresh Panes", ACT_REFRESH };
}

/* -------------------------------------------------------------------------
 * Execution Engine (Launch, Single & Batch Transfers / Deletions)
 * ------------------------------------------------------------------------- */

static void execute_action(
    menu_action_id_t act,
    active_pane_t pane,
    pane_view_t *calc_view,
    pane_view_t *usb_view
) {
    char created_usb_name[13] = {0};
    char copied_usb_src[13] = {0};
    bool scroll_usb_dest = false;
    bool scroll_calc_dest = false;

    if (pane == PANE_CALC && calc_list.count > 0) {
        calc_entry_t *e = &calc_list.entries[calc_view->cursor];

        switch (act) {
            case ACT_RUN_PRGM: {
                launch_err_t err = launcher_run_calc_prgm(&usb_ctx, e, on_prgm_return);
                set_toast(launcher_strerror(err));
                break;
            }

            case ACT_COPY_SINGLE:
            case ACT_MOVE_SINGLE: {
                bool is_move = (act == ACT_MOVE_SINGLE);
                ti_format_build_usb_filename(e->display_name, e->type, created_usb_name);
                copy_result_t res = copy_calc_to_usb(&usb_ctx, e, is_move);
                set_toast(copy_engine_strerror(res));
                if (res == COPY_OK) {
                    scroll_usb_dest = true;
                }
                break;
            }

            case ACT_COPY_BATCH:
            case ACT_MOVE_BATCH: {
                bool is_move = (act == ACT_MOVE_BATCH);
                copy_result_t last_res = COPY_OK;
                size_t done = 0;

                for (size_t i = 0; i < calc_list.count; i++) {
                    if (!calc_list.entries[i].selected) continue;
                    last_res = copy_calc_to_usb(&usb_ctx, &calc_list.entries[i], is_move);
                    if (last_res != COPY_OK) break;
                    calc_list.entries[i].selected = false;
                    done++;
                }

                if (last_res == COPY_OK) {
                    set_batch_toast(is_move ? "Moved" : "Copied", done, "var(s)");
                } else {
                    set_toast(copy_engine_strerror(last_res));
                }
                break;
            }

            case ACT_DELETE_SINGLE: {
                calc_op_result_t res = vfs_calc_delete(e);
                set_toast(vfs_calc_strerror(res));
                break;
            }

            case ACT_DELETE_BATCH: {
                size_t deleted = 0;
                calc_op_result_t last_err = CALC_OK;

                for (size_t i = 0; i < calc_list.count; i++) {
                    if (!calc_list.entries[i].selected) continue;
                    calc_op_result_t res = vfs_calc_delete(&calc_list.entries[i]);
                    if (res == CALC_OK) {
                        calc_list.entries[i].selected = false;
                        deleted++;
                    } else {
                        last_err = res;
                    }
                }

                if (last_err == CALC_OK) {
                    set_batch_toast("Deleted", deleted, "var(s)");
                } else {
                    set_toast(vfs_calc_strerror(last_err));
                }
                break;
            }

            case ACT_CALC_ARCHIVE: {
                ui_progress_pulse(e->archived ? "Unarchiving..." : "Archiving...", e->display_name, 160);
                calc_op_result_t res = vfs_calc_set_archived(e, !e->archived);
                set_toast(vfs_calc_strerror(res));
                break;
            }

            case ACT_CALC_LOCK: {
                calc_op_result_t res = vfs_calc_set_locked(e, !e->locked);
                set_toast(vfs_calc_strerror(res));
                break;
            }

            case ACT_CALC_HIDE: {
                calc_op_result_t res = vfs_calc_set_hidden(e, !e->hidden);
                set_toast(vfs_calc_strerror(res));
                break;
            }

            default:
                break;
        }
    } else if (pane == PANE_USB && usb_ctx.state == USB_STATE_MOUNTED && usb_ctx.dir_list.count > 0) {
        usb_entry_t *ue = &usb_ctx.dir_list.entries[usb_view->cursor];

        switch (act) {
            case ACT_RUN_PRGM:
            case ACT_RUN_KEEP_PRGM: {
                bool keep = (act == ACT_RUN_KEEP_PRGM);
                launch_err_t err = launcher_run_usb_prgm(&usb_ctx, ue, keep, on_prgm_return);
                set_toast(launcher_strerror(err));
                break;
            }

            case ACT_COPY_SINGLE:
            case ACT_MOVE_SINGLE: {
                bool is_move = (act == ACT_MOVE_SINGLE);
                strncpy(copied_usb_src, ue->name, sizeof(copied_usb_src) - 1);
                copy_result_t res = copy_usb_to_calc(&usb_ctx, ue, is_move);
                set_toast(copy_engine_strerror(res));
                if (res == COPY_OK) {
                    scroll_calc_dest = true;
                }
                break;
            }

            case ACT_COPY_BATCH:
            case ACT_MOVE_BATCH: {
                bool is_move = (act == ACT_MOVE_BATCH);
                copy_result_t last_res = COPY_OK;
                size_t done = 0;
                size_t skipped_dirs = 0;

                for (size_t i = 0; i < usb_ctx.dir_list.count; i++) {
                    if (!usb_ctx.dir_list.entries[i].selected) continue;
                    if (usb_ctx.dir_list.entries[i].is_dir) {
                        skipped_dirs++;
                        continue;
                    }
                    last_res = copy_usb_to_calc(&usb_ctx, &usb_ctx.dir_list.entries[i], is_move);
                    if (last_res != COPY_OK) break;
                    usb_ctx.dir_list.entries[i].selected = false;
                    done++;
                }

                if (last_res == COPY_OK) {
                    if (done == 0 && skipped_dirs > 0) {
                        set_toast("Dirs skipped (Calc)");
                    } else if (skipped_dirs > 0) {
                        set_batch_skip_toast(is_move ? "Moved" : "Copied", done, skipped_dirs);
                    } else {
                        set_batch_toast(is_move ? "Moved" : "Copied", done, "file(s)");
                    }
                    if (done > 0 && calc_list.count > 0) {
                        scroll_calc_dest = true;
                    }
                } else {
                    set_toast(copy_engine_strerror(last_res));
                }
                break;
            }

            case ACT_DELETE_SINGLE: {
                char del_path[USB_MAX_PATH_LEN];
                build_usb_item_path(ue->name, del_path);

                if (ue->is_dir) {
                    if (ue->is_parent) {
                        set_toast("Cannot delete '..'");
                        break;
                    }
                    bool cancelled = false;
                    fat_error_t err = vfs_usb_delete_tree(&usb_ctx, del_path, true, NULL, &cancelled);
                    if (cancelled) {
                        set_toast("Delete cancelled");
                    } else if (err == FAT_SUCCESS) {
                        set_toast("Folder deleted");
                    } else {
                        set_toast(vfs_usb_strerror(err));
                    }
                } else {
                    fat_error_t err = fat_Delete(&usb_ctx.fat, del_path);
                    set_toast(err == FAT_SUCCESS ? "Deleted USB file" : vfs_usb_strerror(err));
                }
                break;
            }

            case ACT_DELETE_BATCH: {
                char del_path[USB_MAX_PATH_LEN];
                size_t deleted_files = 0;
                size_t deleted_dirs = 0;
                bool cancelled = false;
                fat_error_t first_err = FAT_SUCCESS;

                for (size_t i = 0; i < usb_ctx.dir_list.count; i++) {
                    usb_entry_t *item = &usb_ctx.dir_list.entries[i];
                    if (!item->selected || item->is_parent) continue;
                    build_usb_item_path(item->name, del_path);

                    if (item->is_dir) {
                        fat_error_t err = vfs_usb_delete_tree(&usb_ctx, del_path, true, NULL, &cancelled);
                        if (cancelled) {
                            break;
                        }
                        if (err == FAT_SUCCESS) {
                            item->selected = false;
                            deleted_dirs++;
                        } else if (first_err == FAT_SUCCESS) {
                            first_err = err;
                        }
                    } else {
                        fat_error_t err = fat_Delete(&usb_ctx.fat, del_path);
                        if (err == FAT_SUCCESS) {
                            item->selected = false;
                            deleted_files++;
                        } else if (first_err == FAT_SUCCESS) {
                            first_err = err;
                        }
                    }
                }

                if (cancelled) {
                    set_toast("Delete cancelled");
                } else if (first_err != FAT_SUCCESS) {
                    set_toast(vfs_usb_strerror(first_err));
                } else if (deleted_dirs > 0 && deleted_files > 0) {
                    memset(status_toast, 0, sizeof(status_toast));
                    strcpy(status_toast, "Del ");
                    append_uint(status_toast, sizeof(status_toast), deleted_files);
                    strncat(status_toast, " file(s), ", sizeof(status_toast) - strlen(status_toast) - 1);
                    append_uint(status_toast, sizeof(status_toast), deleted_dirs);
                    strncat(status_toast, " dir(s)", sizeof(status_toast) - strlen(status_toast) - 1);
                } else if (deleted_dirs > 0) {
                    set_batch_toast("Deleted", deleted_dirs, "dir(s)");
                } else {
                    set_batch_toast("Deleted", deleted_files, "file(s)");
                }
                break;
            }

            case ACT_USB_COPY_DIR:
            case ACT_USB_MOVE_DIR: {
                bool is_move = (act == ACT_USB_MOVE_DIR);
                copy_result_t res = copy_usb_to_usb_dir(&usb_ctx, ue, picker_cwd, is_move);
                if (res == COPY_OK) {
                    set_toast(is_move ? "Moved 1 file" : "Copied 1 file");
                } else {
                    set_toast(copy_engine_strerror(res));
                }
                break;
            }

            case ACT_USB_COPY_DIR_BATCH:
            case ACT_USB_MOVE_DIR_BATCH: {
                bool is_move = (act == ACT_USB_MOVE_DIR_BATCH);
                copy_result_t last_res = COPY_OK;
                size_t done = 0;
                size_t skipped_dirs = 0;

                for (size_t i = 0; i < usb_ctx.dir_list.count; i++) {
                    usb_entry_t *item = &usb_ctx.dir_list.entries[i];
                    if (!item->selected || item->is_parent) continue;
                    if (item->is_dir) {
                        skipped_dirs++;
                        continue;
                    }
                    last_res = copy_usb_to_usb_dir(&usb_ctx, item, picker_cwd, is_move);
                    if (last_res != COPY_OK) break;
                    item->selected = false;
                    done++;
                }

                if (last_res == COPY_OK) {
                    if (done == 0 && skipped_dirs > 0) {
                        set_toast("Dirs skipped (files only)");
                    } else if (skipped_dirs > 0) {
                        set_batch_skip_toast(is_move ? "Moved" : "Copied", done, skipped_dirs);
                    } else {
                        set_batch_toast(is_move ? "Moved" : "Copied", done, "file(s)");
                    }
                } else {
                    set_toast(copy_engine_strerror(last_res));
                }
                break;
            }

            default:
                break;
        }
    }

    refresh_all_panes(calc_view, usb_view, true);

    if (scroll_usb_dest && created_usb_name[0] != '\0') {
        focus_usb_filename(usb_view, created_usb_name);
    }
    if (scroll_calc_dest) {
        if (copied_usb_src[0] != '\0') {
            focus_calc_from_usb_name(calc_view, copied_usb_src);
        } else if (calc_list.count > 0) {
            calc_view->cursor = calc_list.count - 1;
            clamp_view(calc_view, calc_list.count);
        }
    }
}

/* -------------------------------------------------------------------------
 * Keypad Decoder for Rename Dialog
 * ------------------------------------------------------------------------- */

static char poll_keypad_char(bool digit_mode, bool allow_theta, bool allow_underscore) {
    if (digit_mode) {
        if (kb_Data[3] & kb_0) return '0';
        if (kb_Data[3] & kb_1) return '1';
        if (kb_Data[4] & kb_2) return '2';
        if (kb_Data[5] & kb_3) return '3';
        if (kb_Data[3] & kb_4) return '4';
        if (kb_Data[4] & kb_5) return '5';
        if (kb_Data[5] & kb_6) return '6';
        if (kb_Data[3] & kb_7) return '7';
        if (kb_Data[4] & kb_8) return '8';
        if (kb_Data[5] & kb_9) return '9';
        if (allow_underscore && (kb_Data[6] & kb_Sub)) return '_';
        return 0;
    }

    if (kb_Data[2] & kb_Math)   return 'A';
    if (kb_Data[3] & kb_Apps)   return 'B';
    if (kb_Data[4] & kb_Prgm)   return 'C';
    if (kb_Data[2] & kb_Recip)  return 'D';
    if (kb_Data[3] & kb_Sin)    return 'E';
    if (kb_Data[4] & kb_Cos)    return 'F';
    if (kb_Data[5] & kb_Tan)    return 'G';
    if (kb_Data[6] & kb_Power)  return 'H';
    if (kb_Data[2] & kb_Square) return 'I';
    if (kb_Data[3] & kb_Comma)  return 'J';
    if (kb_Data[4] & kb_LParen) return 'K';
    if (kb_Data[5] & kb_RParen) return 'L';
    if (kb_Data[6] & kb_Div)    return 'M';
    if (kb_Data[2] & kb_Log)    return 'N';
    if (kb_Data[3] & kb_7)      return 'O';
    if (kb_Data[4] & kb_8)      return 'P';
    if (kb_Data[5] & kb_9)      return 'Q';
    if (kb_Data[6] & kb_Mul)    return 'R';
    if (kb_Data[2] & kb_Ln)     return 'S';
    if (kb_Data[3] & kb_4)      return 'T';
    if (kb_Data[4] & kb_5)      return 'U';
    if (kb_Data[5] & kb_6)      return 'V';
    if (kb_Data[6] & kb_Sub)    return 'W';
    if (kb_Data[2] & kb_Sto)    return 'X';
    if (kb_Data[3] & kb_1)      return 'Y';
    if (kb_Data[4] & kb_2)      return 'Z';
    if (allow_theta && (kb_Data[5] & kb_3)) return 0x5B;
    return 0;
}

/* -------------------------------------------------------------------------
 * UI Rendering
 * ------------------------------------------------------------------------- */

static void draw_help_modal(void) {
    const int x = 24, y = 26, w = 272, h = 188;

    gfx_SetColor(255);
    gfx_FillRectangle(x, y, w, h);
    gfx_SetColor(0);
    gfx_Rectangle(x, y, w, h);
    gfx_FillRectangle(x, y, w, 16);

    gfx_SetTextFGColor(255);
    gfx_SetTextXY(x + 8, y + 4);
    gfx_PrintString("HELP & KEYBOARD SHORTCUTS");

    gfx_SetTextFGColor(0);
    int row_y = y + 24;
    const int step = 15;

    gfx_SetTextXY(x + 10, row_y);              gfx_PrintString("[UP / DOWN]   Scroll active file list");
    gfx_SetTextXY(x + 10, row_y + step);       gfx_PrintString("[LEFT / RIGHT] Switch Calc / USB pane");
    gfx_SetTextXY(x + 10, row_y + step * 2);   gfx_PrintString("[ENTER]       Open folder or File Menu");
    gfx_SetTextXY(x + 10, row_y + step * 3);   gfx_PrintString("[2nd]         Pane Tools / New Folder");
    gfx_SetTextXY(x + 10, row_y + step * 4);   gfx_PrintString("[MODE]        Mark/unmark item (*)");
    gfx_SetTextXY(x + 10, row_y + step * 5);   gfx_PrintString("[DEL]         Safely eject USB drive");
    gfx_SetTextXY(x + 10, row_y + step * 6);   gfx_PrintString("[ALPHA]       Toggle this Help screen");
    gfx_SetTextXY(x + 10, row_y + step * 7);   gfx_PrintString("[CLEAR]       Close dialog / Exit app");

    gfx_SetTextFGColor(24);
    gfx_SetTextXY(x + 48, y + h - 18);
    gfx_PrintString("Press [ALPHA] or [CLEAR] to close");
}

static void draw_file_menu_modal(const char *target_name, bool is_tools) {
    const int w = 216;
    const int h = 26 + (int)(menu_count * 14);
    const int x = (320 - w) / 2;
    const int y = (240 - h) / 2;

    gfx_SetColor(255);
    gfx_FillRectangle(x, y, w, h);
    gfx_SetColor(0);
    gfx_Rectangle(x, y, w, h);
    gfx_FillRectangle(x, y, w, 16);

    gfx_SetTextFGColor(255);
    gfx_SetTextXY(x + 6, y + 4);
    if (!is_tools) {
        gfx_PrintString("ACTIONS: ");
    }
    gfx_PrintString(target_name);

    for (size_t i = 0; i < menu_count; i++) {
        int item_y = y + 20 + (int)(i * 14);
        if (i == menu_cursor) {
            gfx_SetColor(191);
            gfx_FillRectangle(x + 2, item_y - 2, w - 4, 12);
        }
        gfx_SetTextFGColor(0);
        gfx_SetTextXY(x + 10, item_y);
        gfx_PrintString(menu_items[i].label);
    }
}

static void draw_confirm_modal(void) {
    const int x = 32, y = 74, w = 256, h = 92;

    gfx_SetColor(255);
    gfx_FillRectangle(x, y, w, h);
    gfx_SetColor(192);
    gfx_Rectangle(x, y, w, h);
    gfx_FillRectangle(x, y, w, 16);

    gfx_SetTextFGColor(255);
    gfx_SetTextXY(x + 8, y + 4);
    gfx_PrintString(confirm_title);

    gfx_SetTextFGColor(0);
    gfx_SetTextXY(x + 12, y + 26);
    gfx_PrintString(confirm_line1);

    gfx_SetTextFGColor(128);
    gfx_SetTextXY(x + 12, y + 42);
    gfx_PrintString(confirm_line2);

    gfx_SetTextFGColor(0);
    gfx_SetTextXY(x + 28, y + 68);
    gfx_PrintString("[ENTER] Confirm     [CLEAR] Cancel");
}

static void draw_text_input_modal(void) {
    const int x = 44, y = 76, w = 232, h = 88;

    gfx_SetColor(255);
    gfx_FillRectangle(x, y, w, h);
    gfx_SetColor(0);
    gfx_Rectangle(x, y, w, h);
    gfx_FillRectangle(x, y, w, 16);

    gfx_SetTextFGColor(255);
    gfx_SetTextXY(x + 6, y + 4);
    gfx_PrintString(text_title);

    gfx_SetColor(231);
    gfx_FillRectangle(x + 12, y + 26, w - 24, 16);
    gfx_SetColor(0);
    gfx_Rectangle(x + 12, y + 26, w - 24, 16);

    gfx_SetTextFGColor(0);
    gfx_SetTextXY(x + 16, y + 30);
    gfx_PrintString(text_buf);
    gfx_PrintString("_");

    gfx_SetTextXY(x + 12, y + 48);
    gfx_PrintString("Mode: ");
    if (text_digit_mode) {
        gfx_PrintString(text_allow_underscore ? "DIGITS [0-9, - = _]" : "DIGITS [0-9]");
    } else {
        gfx_PrintString(text_allow_theta ? "LETTERS [A-Z, theta]" : "LETTERS [A-Z]");
    }

    gfx_SetTextFGColor(128);
    gfx_SetTextXY(x + 12, y + 66);
    gfx_PrintString("[2nd]Mode [DEL]Del [ENT]OK [CLR]No");
}

static void draw_dir_picker_modal(void) {
    const int x = 12, y = 18, w = 296, h = 198;

    gfx_SetColor(255);
    gfx_FillRectangle(x, y, w, h);
    gfx_SetColor(0);
    gfx_Rectangle(x, y, w, h);
    gfx_FillRectangle(x, y, w, 16);

    gfx_SetTextFGColor(255);
    gfx_SetTextXY(x + 6, y + 4);
    switch (picker_action) {
        case ACT_USB_COPY_DIR:       gfx_PrintString("COPY FILE TO FOLDER"); break;
        case ACT_USB_MOVE_DIR:       gfx_PrintString("MOVE FILE TO FOLDER"); break;
        case ACT_USB_COPY_DIR_BATCH: gfx_PrintString("COPY MARKED -> FOLDER"); break;
        case ACT_USB_MOVE_DIR_BATCH: gfx_PrintString("MOVE MARKED -> FOLDER"); break;
        default:                     gfx_PrintString("SELECT FOLDER"); break;
    }

    gfx_SetColor(231);
    gfx_FillRectangle(x + 1, y + 16, w - 2, 14);
    gfx_SetTextFGColor(0);
    gfx_SetTextXY(x + 6, y + 19);
    gfx_PrintString("Target: ");
    const size_t max_target = 26;
    const char *pdisp = picker_cwd;
    size_t plen = strlen(pdisp);
    if (plen > max_target) {
        pdisp += (plen - max_target);
    }
    gfx_PrintString(pdisp);

    if (picker_count == 0) {
        gfx_SetTextFGColor(128);
        gfx_SetTextXY(x + 12, y + 38);
        gfx_PrintString("(No subfolders)");
    } else {
        for (size_t row = 0; row < PICKER_VISIBLE_ROWS; row++) {
            size_t idx = picker_scroll + row;
            if (idx >= picker_count) break;

            int row_y = y + 34 + (int)(row * 12);
            if (idx == picker_cursor) {
                gfx_SetColor(191);
                gfx_FillRectangle(x + 2, row_y - 1, w - 4, 11);
            }
            gfx_SetTextFGColor(0);
            gfx_SetTextXY(x + 8, row_y);
            gfx_PrintString(picker_entries[idx]);
            gfx_SetTextXY(x + w - 46, row_y);
            gfx_PrintString("<DIR>");
        }
    }

    gfx_SetColor(0);
    gfx_HorizLine(x, y + h - 18, w);
    gfx_SetTextFGColor(128);
    gfx_SetTextXY(x + 6, y + h - 13);
    gfx_PrintString("[ENT]Open [2nd/MOD]OK [CLR]Cancel");
}

static void draw_ui(
    const pane_view_t *calc_view,
    const pane_view_t *usb_view,
    active_pane_t active_pane,
    ui_mode_t ui_mode
) {
    gfx_FillScreen(255);

    gfx_SetColor(active_pane == PANE_CALC ? 0 : 148);
    gfx_FillRectangle(0, 0, 160, 16);
    gfx_SetTextFGColor(255);
    gfx_SetTextXY(4, 4);
    gfx_PrintString("CALC (RAM/ARC)");

    gfx_SetColor(active_pane == PANE_USB ? 0 : 148);
    gfx_FillRectangle(160, 0, 160, 16);
    gfx_SetTextFGColor(255);
    gfx_SetTextXY(164, 4);
    gfx_PrintString("USB MASS STORAGE");

    gfx_SetColor(231);
    gfx_FillRectangle(0, 16, 320, 12);
    gfx_SetTextFGColor(0);
    size_t calc_marked = count_selected_items(PANE_CALC);
    gfx_SetTextXY(4, 18);
    if (calc_marked > 0) {
        gfx_PrintString("VAT:");
        gfx_PrintUInt((unsigned int)calc_list.count, 1);
        gfx_PrintString(" [");
        gfx_PrintUInt((unsigned int)calc_marked, 1);
        gfx_PrintString("*]");
    } else {
        gfx_PrintString("VAT: ");
        gfx_PrintUInt((unsigned int)calc_list.count, 1);
        gfx_PrintString(" vars");
    }

    gfx_SetTextXY(164, 18);
    if (usb_ctx.state == USB_STATE_MOUNTED) {
        size_t usb_marked = count_selected_items(PANE_USB);
        size_t reserve = 0;
        if (usb_marked > 0) {
            reserve = 4; /* " [" + digits + "*]" */
            for (size_t tmp = usb_marked; tmp > 0; tmp /= 10U) reserve++;
        }
        size_t max_path = (reserve < 18) ? (18 - reserve) : 0;
        const char *path_disp = usb_ctx.cwd;
        size_t plen = strlen(path_disp);
        if (max_path > 0 && plen > max_path) {
            path_disp += (plen - max_path);
        }
        if (max_path > 0) {
            gfx_PrintString(path_disp);
        }
        if (usb_marked > 0) {
            gfx_PrintString(" [");
            gfx_PrintUInt((unsigned int)usb_marked, 1);
            gfx_PrintString("*]");
        }
    } else {
        gfx_PrintString("Not Mounted");
    }

    gfx_SetColor(0);
    gfx_VertLine(160, 0, 224);

    for (size_t row = 0; row < VISIBLE_ROWS; row++) {
        size_t idx = calc_view->scroll + row;
        if (idx >= calc_list.count) break;

        const calc_entry_t *e = &calc_list.entries[idx];
        int y = 32 + (int)(row * 12);

        if (idx == calc_view->cursor) {
            gfx_SetColor(active_pane == PANE_CALC ? 191 : 231);
            gfx_FillRectangle(1, y - 1, 158, 11);
        }

        gfx_SetTextFGColor(e->selected ? 192 : (e->hidden ? 128 : 0));
        gfx_SetTextXY(4, y);
        gfx_PrintString(e->selected ? "*" : " ");
        gfx_PrintString(e->display_name);

        gfx_SetTextXY(84, y);
        gfx_PrintString(vfs_calc_type_label(e->type));

        gfx_SetTextXY(124, y);
        gfx_PrintString(e->archived ? "ARC" : "RAM");
    }

    gfx_SetTextFGColor(0);
    if (usb_ctx.state != USB_STATE_MOUNTED) {
        gfx_SetTextXY(166, 36);
        switch (usb_ctx.state) {
            case USB_STATE_DISCONNECTED: gfx_PrintString("No USB drive"); break;
            case USB_STATE_ENUMERATING:  gfx_PrintString("Enumerating..."); break;
            case USB_STATE_DEVICE_READY: gfx_PrintString("Mounting FAT32..."); break;
            case USB_STATE_ERROR:
                gfx_PrintString("Mount Error: ");
                gfx_PrintInt(usb_ctx.last_error, 1);
                break;
            default: break;
        }
    } else if (usb_ctx.dir_list.count == 0) {
        gfx_SetTextXY(166, 36);
        gfx_PrintString("(Empty directory)");
    } else {
        for (size_t row = 0; row < VISIBLE_ROWS; row++) {
            size_t idx = usb_view->scroll + row;
            if (idx >= usb_ctx.dir_list.count) break;

            const usb_entry_t *e = &usb_ctx.dir_list.entries[idx];
            int y = 32 + (int)(row * 12);

            if (idx == usb_view->cursor) {
                gfx_SetColor(active_pane == PANE_USB ? 191 : 231);
                gfx_FillRectangle(161, y - 1, 158, 11);
            }

            gfx_SetTextFGColor(e->selected ? 192 : 0);
            gfx_SetTextXY(164, y);
            gfx_PrintString(e->selected ? "*" : " ");
            gfx_PrintString(e->name);

            if (e->is_dir) {
                gfx_SetTextXY(276, y);
                gfx_PrintString("<DIR>");
            }
        }
    }

    gfx_SetColor(0);
    gfx_FillRectangle(0, 224, 320, 16);
    gfx_SetTextFGColor(255);
    gfx_SetTextXY(4, 228);
    gfx_PrintString(status_toast);

    gfx_SetTextXY(236, 228);
    gfx_PrintString("[ALPHA]Help");

    if (ui_mode == UI_MODE_HELP) {
        draw_help_modal();
    } else if (ui_mode == UI_MODE_FILE_MENU) {
        const char *title = menu_is_tools
            ? (active_pane == PANE_CALC ? "TOOLS: CALC" : "TOOLS: USB")
            : (active_pane == PANE_CALC && calc_list.count > 0
                ? calc_list.entries[calc_view->cursor].display_name
                : (usb_ctx.dir_list.count > 0 ? usb_ctx.dir_list.entries[usb_view->cursor].name : "FILE"));
        draw_file_menu_modal(title, menu_is_tools);
    } else if (ui_mode == UI_MODE_TEXT_INPUT) {
        draw_text_input_modal();
    } else if (ui_mode == UI_MODE_CONFIRM) {
        draw_confirm_modal();
    } else if (ui_mode == UI_MODE_DIR_PICKER) {
        draw_dir_picker_modal();
    }

    gfx_SwapDraw();
}

/* -------------------------------------------------------------------------
 * Confirmation Gate Helper
 * ------------------------------------------------------------------------- */

static bool request_confirmation_if_needed(
    menu_action_id_t act,
    active_pane_t pane,
    const pane_view_t *calc_view,
    const pane_view_t *usb_view
) {
    memset(confirm_title, 0, sizeof(confirm_title));
    memset(confirm_line1, 0, sizeof(confirm_line1));
    memset(confirm_line2, 0, sizeof(confirm_line2));

    if ((act == ACT_RUN_PRGM || act == ACT_RUN_KEEP_PRGM) && pane == PANE_USB) {
        const usb_entry_t *ue = &usb_ctx.dir_list.entries[usb_view->cursor];
        if (launcher_usb_has_companions(&usb_ctx, ue->name)) {
            strcpy(confirm_title, "COMPANION FILES FOUND");
            strcpy(confirm_line1, "Dir has .8xv/.8xp dependencies.");
            strcpy(confirm_line2, "Copy folder first or run anyway?");
            pending_action = act;
            return true;
        }
        if (copy_usb_target_exists(&usb_ctx, ue)) {
            strcpy(confirm_title, "CONFIRM OVERWRITE");
            strcpy(confirm_line1, "Var already exists on Calc.");
            strcpy(confirm_line2, "Overwrite and run program?");
            pending_action = act;
            return true;
        }
        return false;
    }

    if (act == ACT_DELETE_SINGLE) {
        const char *target = (pane == PANE_CALC)
            ? calc_list.entries[calc_view->cursor].display_name
            : usb_ctx.dir_list.entries[usb_view->cursor].name;
        strcpy(confirm_title, "CONFIRM DELETE");
        strcpy(confirm_line1, "Delete: ");
        strncat(confirm_line1, target, 26);
        strcpy(confirm_line2, "This cannot be undone.");
        pending_action = act;
        return true;
    }

    if (act == ACT_MOVE_SINGLE) {
        const char *target = (pane == PANE_CALC)
            ? calc_list.entries[calc_view->cursor].display_name
            : usb_ctx.dir_list.entries[usb_view->cursor].name;
        strcpy(confirm_title, "CONFIRM MOVE");
        strcpy(confirm_line1, "Move: ");
        strncat(confirm_line1, target, 28);
        strcpy(confirm_line2, "Source will be deleted.");
        pending_action = act;
        return true;
    }

    if (act == ACT_COPY_SINGLE) {
        bool exists = (pane == PANE_CALC)
            ? copy_calc_target_exists(&usb_ctx, &calc_list.entries[calc_view->cursor])
            : copy_usb_target_exists(&usb_ctx, &usb_ctx.dir_list.entries[usb_view->cursor]);
        if (exists) {
            strcpy(confirm_title, "CONFIRM OVERWRITE");
            strcpy(confirm_line1, "Destination already exists.");
            strcpy(confirm_line2, "Overwrite existing file?");
            pending_action = act;
            return true;
        }
        return false;
    }

    if (act == ACT_COPY_BATCH || act == ACT_MOVE_BATCH || act == ACT_DELETE_BATCH) {
        strcpy(confirm_title, "CONFIRM BATCH OPERATION");
        if (act == ACT_COPY_BATCH) {
            strcpy(confirm_line1, "Copy all marked (*) items?");
            strcpy(confirm_line2, "Existing targets will overwrite.");
        } else if (act == ACT_MOVE_BATCH) {
            strcpy(confirm_line1, "Move all marked (*) items?");
            strcpy(confirm_line2, "Sources will be deleted.");
        } else {
            strcpy(confirm_line1, "Delete all marked (*) items?");
            strcpy(confirm_line2, "This cannot be undone.");
        }
        pending_action = act;
        return true;
    }

    return false;
}

typedef enum {
    CONFIRM_NONE = 0,
    CONFIRM_SHOW,
    CONFIRM_ABORT
} confirm_status_t;

static confirm_status_t prepare_confirm(
    menu_action_id_t act,
    active_pane_t pane,
    const pane_view_t *calc_view,
    const pane_view_t *usb_view
) {
    if (pane == PANE_USB && usb_ctx.state == USB_STATE_MOUNTED) {
        if (act == ACT_DELETE_SINGLE && usb_ctx.dir_list.count > 0) {
            const usb_entry_t *ue = &usb_ctx.dir_list.entries[usb_view->cursor];
            if (ue->is_dir) {
                if (ue->is_parent) {
                    set_toast("Cannot delete '..'");
                    return CONFIRM_ABORT;
                }

                char path[USB_MAX_PATH_LEN];
                build_usb_item_path(ue->name, path);

                usb_dir_stats_t stats;
                fat_error_t err = vfs_usb_inspect_dir(&usb_ctx, path, &stats);
                if (err != FAT_SUCCESS) {
                    set_toast(vfs_usb_strerror(err));
                    return CONFIRM_ABORT;
                }
                if (stats.depth_exceeded) {
                    set_toast("Folder nested too deep");
                    return CONFIRM_ABORT;
                }

                memset(confirm_title, 0, sizeof(confirm_title));
                memset(confirm_line1, 0, sizeof(confirm_line1));
                memset(confirm_line2, 0, sizeof(confirm_line2));

                if (stats.files == 0 && stats.dirs == 0) {
                    strcpy(confirm_title, "DELETE EMPTY FOLDER");
                    strcpy(confirm_line1, "Delete: ");
                    strncat(confirm_line1, ue->name, 20);
                    strcpy(confirm_line2, "This cannot be undone.");
                } else {
                    strcpy(confirm_title, "DELETE NON-EMPTY DIR");
                    strncpy(confirm_line1, ue->name, 12);
                    strncat(confirm_line1, ": ", sizeof(confirm_line1) - strlen(confirm_line1) - 1);
                    append_uint(confirm_line1, sizeof(confirm_line1), stats.files);
                    strncat(confirm_line1, "f, ", sizeof(confirm_line1) - strlen(confirm_line1) - 1);
                    append_uint(confirm_line1, sizeof(confirm_line1), stats.dirs);
                    strncat(confirm_line1, "d", sizeof(confirm_line1) - strlen(confirm_line1) - 1);
                    strcpy(confirm_line2, "Deletes ALL inside forever!");
                }
                pending_action = act;
                return CONFIRM_SHOW;
            }
        }

        if (act == ACT_DELETE_BATCH) {
            size_t marked_files = 0;
            size_t marked_dirs = 0;
            size_t nested_files = 0;
            size_t nested_dirs = 0;
            char path[USB_MAX_PATH_LEN];

            for (size_t i = 0; i < usb_ctx.dir_list.count; i++) {
                const usb_entry_t *item = &usb_ctx.dir_list.entries[i];
                if (!item->selected || item->is_parent) continue;

                if (item->is_dir) {
                    marked_dirs++;
                    build_usb_item_path(item->name, path);

                    usb_dir_stats_t stats;
                    fat_error_t err = vfs_usb_inspect_dir(&usb_ctx, path, &stats);
                    if (err != FAT_SUCCESS) {
                        set_toast(vfs_usb_strerror(err));
                        return CONFIRM_ABORT;
                    }
                    if (stats.depth_exceeded) {
                        set_toast("Folder nested too deep");
                        return CONFIRM_ABORT;
                    }
                    nested_files += stats.files;
                    nested_dirs += stats.dirs;
                } else {
                    marked_files++;
                }
            }

            if (marked_files == 0 && marked_dirs == 0) {
                set_toast("No items marked");
                return CONFIRM_ABORT;
            }

            memset(confirm_title, 0, sizeof(confirm_title));
            memset(confirm_line1, 0, sizeof(confirm_line1));
            memset(confirm_line2, 0, sizeof(confirm_line2));
            strcpy(confirm_title, "CONFIRM BATCH DELETE");

            if (marked_dirs == 0) {
                strcpy(confirm_line1, "Del ");
                append_uint(confirm_line1, sizeof(confirm_line1), marked_files);
                strncat(confirm_line1, " marked file(s)?", sizeof(confirm_line1) - strlen(confirm_line1) - 1);
                strcpy(confirm_line2, "This cannot be undone.");
            } else if (nested_files == 0 && nested_dirs == 0) {
                append_uint(confirm_line1, sizeof(confirm_line1), marked_files);
                strncat(confirm_line1, " file(s), ", sizeof(confirm_line1) - strlen(confirm_line1) - 1);
                append_uint(confirm_line1, sizeof(confirm_line1), marked_dirs);
                strncat(confirm_line1, " empty dir(s)", sizeof(confirm_line1) - strlen(confirm_line1) - 1);
                strcpy(confirm_line2, "This cannot be undone.");
            } else {
                strcpy(confirm_line1, "Total: ");
                append_uint(confirm_line1, sizeof(confirm_line1), marked_files + nested_files);
                strncat(confirm_line1, "f, ", sizeof(confirm_line1) - strlen(confirm_line1) - 1);
                append_uint(confirm_line1, sizeof(confirm_line1), marked_dirs + nested_dirs);
                strncat(confirm_line1, "d", sizeof(confirm_line1) - strlen(confirm_line1) - 1);
                strcpy(confirm_line2, "Deletes ALL inside forever!");
            }

            pending_action = act;
            return CONFIRM_SHOW;
        }

        if ((act == ACT_USB_COPY_DIR || act == ACT_USB_MOVE_DIR) && usb_ctx.dir_list.count > 0) {
            const usb_entry_t *ue = &usb_ctx.dir_list.entries[usb_view->cursor];
            if (ue->is_dir || ue->is_parent) {
                set_toast("Select a file to move/copy");
                return CONFIRM_ABORT;
            }
            if (ci_equals(picker_cwd, usb_ctx.cwd)) {
                set_toast("Already in folder");
                return CONFIRM_ABORT;
            }

            bool is_move = (act == ACT_USB_MOVE_DIR);
            bool dst_is_dir = false;
            bool exists = copy_usb_dst_exists(&usb_ctx, picker_cwd, ue->name, &dst_is_dir);
            if (exists && dst_is_dir) {
                set_toast("Target is a folder");
                return CONFIRM_ABORT;
            }
            if (!exists && !is_move) {
                return CONFIRM_NONE;
            }

            memset(confirm_title, 0, sizeof(confirm_title));
            memset(confirm_line1, 0, sizeof(confirm_line1));
            memset(confirm_line2, 0, sizeof(confirm_line2));
            if (exists) {
                strcpy(confirm_title, "CONFIRM OVERWRITE");
                strcpy(confirm_line1, "Exists in target folder.");
                strcpy(confirm_line2, is_move ? "Overwrite & move file?" : "Overwrite existing file?");
            } else {
                strcpy(confirm_title, "CONFIRM MOVE");
                strcpy(confirm_line1, "Move: ");
                strncat(confirm_line1, ue->name, 20);
                strcpy(confirm_line2, "Source will be deleted.");
            }
            pending_action = act;
            return CONFIRM_SHOW;
        }

        if (act == ACT_USB_COPY_DIR_BATCH || act == ACT_USB_MOVE_DIR_BATCH) {
            if (ci_equals(picker_cwd, usb_ctx.cwd)) {
                set_toast("Already in folder");
                return CONFIRM_ABORT;
            }

            bool is_move = (act == ACT_USB_MOVE_DIR_BATCH);
            size_t marked_files = 0;
            size_t marked_dirs = 0;
            size_t overwrites = 0;
            size_t dir_conflicts = 0;

            for (size_t i = 0; i < usb_ctx.dir_list.count; i++) {
                const usb_entry_t *item = &usb_ctx.dir_list.entries[i];
                if (!item->selected || item->is_parent) continue;
                if (item->is_dir) {
                    marked_dirs++;
                    continue;
                }
                marked_files++;
                bool dst_is_dir = false;
                if (copy_usb_dst_exists(&usb_ctx, picker_cwd, item->name, &dst_is_dir)) {
                    if (dst_is_dir) dir_conflicts++;
                    else overwrites++;
                }
            }

            if (marked_files == 0) {
                set_toast(marked_dirs > 0 ? "Dirs skipped (files only)" : "No files marked");
                return CONFIRM_ABORT;
            }
            if (dir_conflicts > 0) {
                set_toast("Name clashes w/ folder");
                return CONFIRM_ABORT;
            }

            memset(confirm_title, 0, sizeof(confirm_title));
            memset(confirm_line1, 0, sizeof(confirm_line1));
            memset(confirm_line2, 0, sizeof(confirm_line2));
            strcpy(confirm_title, is_move ? "CONFIRM BATCH MOVE" : "CONFIRM BATCH COPY");
            strcpy(confirm_line1, is_move ? "Move " : "Copy ");
            append_uint(confirm_line1, sizeof(confirm_line1), marked_files);
            strncat(confirm_line1, " file(s)?", sizeof(confirm_line1) - strlen(confirm_line1) - 1);

            if (overwrites > 0) {
                strcpy(confirm_line2, "Overwrite ");
                append_uint(confirm_line2, sizeof(confirm_line2), overwrites);
                strncat(confirm_line2, " existing?", sizeof(confirm_line2) - strlen(confirm_line2) - 1);
            } else if (marked_dirs > 0) {
                strcpy(confirm_line2, "+");
                append_uint(confirm_line2, sizeof(confirm_line2), marked_dirs);
                strncat(confirm_line2, " dir(s) will be skipped.", sizeof(confirm_line2) - strlen(confirm_line2) - 1);
            } else {
                strcpy(confirm_line2, is_move ? "Sources will be deleted." : "No name conflicts.");
            }

            pending_action = act;
            return CONFIRM_SHOW;
        }
    }

    return request_confirmation_if_needed(act, pane, calc_view, usb_view)
        ? CONFIRM_SHOW
        : CONFIRM_NONE;
}

/* -------------------------------------------------------------------------
 * Main Event Loop & Entry Points
 * ------------------------------------------------------------------------- */

static int app_loop(active_pane_t initial_pane) {
    active_pane_t active_pane = initial_pane;
    ui_mode_t ui_mode = UI_MODE_BROWSE;
    pane_view_t calc_view = {0, 0};
    pane_view_t usb_view = {0, 0};

    uint8_t prev_up = 0, prev_down = 0, prev_left = 0, prev_right = 0;
    uint8_t prev_alpha = 0, prev_enter = 0, prev_del = 0, prev_clear = 0;
    uint8_t prev_mode = 0, prev_2nd = 0;
    char prev_char = 0;
    bool dirty = true;
    usb_mount_state_t prev_usb_state = (usb_mount_state_t)-1;

    gfx_Begin();
    gfx_SetDrawBuffer();
    gfx_SetTextTransparentColor(254);
    gfx_SetTextBGColor(254);
    ti_SetGCBehavior(on_gc_start, on_gc_end);

    vfs_calc_scan(&calc_list);
    vfs_usb_init(&usb_ctx);

    while (true) {
        kb_Scan();

        uint8_t up     = kb_Data[7] & kb_Up;
        uint8_t down   = kb_Data[7] & kb_Down;
        uint8_t left   = kb_Data[7] & kb_Left;
        uint8_t right  = kb_Data[7] & kb_Right;
        uint8_t alpha  = kb_Data[2] & kb_Alpha;
        uint8_t enter  = kb_Data[6] & kb_Enter;
        uint8_t del    = kb_Data[1] & kb_Del;
        uint8_t clear  = kb_Data[6] & kb_Clear;
        uint8_t mode   = kb_Data[1] & kb_Mode;
        uint8_t second = kb_Data[1] & kb_2nd;

        bool edge_up    = (up && !prev_up);
        bool edge_down  = (down && !prev_down);
        bool edge_left  = (left && !prev_left);
        bool edge_right = (right && !prev_right);
        bool edge_alpha = (alpha && !prev_alpha);
        bool edge_enter = (enter && !prev_enter);
        bool edge_del   = (del && !prev_del);
        bool edge_clear = (clear && !prev_clear);
        bool edge_mode  = (mode && !prev_mode);
        bool edge_2nd   = (second && !prev_2nd);

        if (ui_mode == UI_MODE_HELP) {
            if (edge_alpha || edge_clear || edge_enter) {
                ui_mode = UI_MODE_BROWSE;
                dirty = true;
            }
        } else if (ui_mode == UI_MODE_CONFIRM) {
            if (edge_clear) {
                ui_mode = UI_MODE_BROWSE;
                set_toast("Operation cancelled");
                dirty = true;
            } else if (edge_enter) {
                ui_mode = UI_MODE_BROWSE;
                execute_action(pending_action, active_pane, &calc_view, &usb_view);
                dirty = true;
            }
        } else if (ui_mode == UI_MODE_DIR_PICKER) {
            if (edge_clear) {
                ui_mode = UI_MODE_BROWSE;
                set_toast("Operation cancelled");
                dirty = true;
            } else if (edge_down && picker_cursor + 1 < picker_count) {
                picker_cursor++;
                picker_clamp_view();
                dirty = true;
            } else if (edge_up && picker_cursor > 0) {
                picker_cursor--;
                picker_clamp_view();
                dirty = true;
            } else if (edge_enter && picker_count > 0) {
                picker_enter_dir(picker_entries[picker_cursor]);
                dirty = true;
            } else if (edge_2nd || edge_mode) {
                if (usb_ctx.state != USB_STATE_MOUNTED) {
                    set_toast("USB not mounted");
                    ui_mode = UI_MODE_BROWSE;
                } else if (ci_equals(picker_cwd, usb_ctx.cwd)) {
                    set_toast("Already in folder");
                } else {
                    confirm_status_t cs = prepare_confirm(picker_action, PANE_USB, &calc_view, &usb_view);
                    if (cs == CONFIRM_SHOW) {
                        ui_mode = UI_MODE_CONFIRM;
                    } else if (cs == CONFIRM_NONE) {
                        ui_mode = UI_MODE_BROWSE;
                        execute_action(picker_action, PANE_USB, &calc_view, &usb_view);
                    } else {
                        ui_mode = UI_MODE_BROWSE;
                    }
                }
                dirty = true;
            }
        } else if (ui_mode == UI_MODE_TEXT_INPUT) {
            if (edge_clear) {
                ui_mode = UI_MODE_BROWSE;
                set_toast(text_purpose == TEXT_PURPOSE_USB_MKDIR ? "New folder cancelled" : "Rename cancelled");
                dirty = true;
            } else if (edge_2nd) {
                text_digit_mode = !text_digit_mode;
                dirty = true;
            } else if (edge_del && text_len > 0) {
                text_buf[--text_len] = '\0';
                dirty = true;
            } else if (edge_enter) {
                if (text_purpose == TEXT_PURPOSE_CALC_RENAME) {
                    calc_entry_t *e = &calc_list.entries[calc_view.cursor];
                    calc_op_result_t res = vfs_calc_rename(e, text_buf);
                    set_toast(vfs_calc_strerror(res));
                    refresh_all_panes(&calc_view, &usb_view, true);
                } else {
                    if (usb_ctx.state != USB_STATE_MOUNTED) {
                        set_toast("USB not mounted");
                    } else if (text_len == 0) {
                        set_toast("Name cannot be empty");
                    } else {
                        fat_error_t err = vfs_usb_create_dir(&usb_ctx, text_buf);
                        if (err == FAT_SUCCESS) {
                            set_toast("Folder created");
                            refresh_all_panes(&calc_view, &usb_view, true);
                            focus_usb_filename(&usb_view, text_buf);
                        } else {
                            set_toast(vfs_usb_strerror(err));
                        }
                    }
                }
                ui_mode = UI_MODE_BROWSE;
                dirty = true;
            } else {
                char ch = poll_keypad_char(text_digit_mode, text_allow_theta, text_allow_underscore);
                if (ch != 0 && ch != prev_char && text_len < text_max_len) {
                    text_buf[text_len++] = ch;
                    text_buf[text_len] = '\0';
                    dirty = true;
                }
                prev_char = ch;
            }
        } else if (ui_mode == UI_MODE_FILE_MENU) {
            if (edge_clear) {
                ui_mode = UI_MODE_BROWSE;
                dirty = true;
            } else if (edge_down && menu_cursor + 1 < menu_count) {
                menu_cursor++;
                dirty = true;
            } else if (edge_up && menu_cursor > 0) {
                menu_cursor--;
                dirty = true;
            } else if (edge_enter) {
                menu_action_id_t act = menu_items[menu_cursor].id;
                dirty = true;

                if (act == ACT_CALC_RENAME && active_pane == PANE_CALC && calc_list.count > 0) {
                    calc_entry_t *e = &calc_list.entries[calc_view.cursor];
                    open_text_input(TEXT_PURPOSE_CALC_RENAME, "RENAME VAR (MAX 8)", e->display_name, CALC_MAX_NAME_LEN, true, false);
                    prev_char = 0;
                    ui_mode = UI_MODE_TEXT_INPUT;
                } else if (act == ACT_NEW_FOLDER) {
                    if (usb_ctx.state != USB_STATE_MOUNTED) {
                        set_toast("USB not mounted");
                        ui_mode = UI_MODE_BROWSE;
                    } else {
                        open_text_input(TEXT_PURPOSE_USB_MKDIR, "NEW FOLDER (MAX 8)", "", 8, false, true);
                        prev_char = 0;
                        ui_mode = UI_MODE_TEXT_INPUT;
                    }
                } else if (act == ACT_SELECT_ALL || act == ACT_CLEAR_MARKS || act == ACT_INVERT_MARKS) {
                    apply_mass_select(act, active_pane);
                    ui_mode = UI_MODE_BROWSE;
                } else if (act == ACT_REFRESH) {
                    refresh_all_panes(&calc_view, &usb_view, true);
                    set_toast("Refreshed");
                    ui_mode = UI_MODE_BROWSE;
                } else if (act == ACT_USB_COPY_DIR || act == ACT_USB_MOVE_DIR ||
                           act == ACT_USB_COPY_DIR_BATCH || act == ACT_USB_MOVE_DIR_BATCH) {
                    ui_mode = picker_open(act) ? UI_MODE_DIR_PICKER : UI_MODE_BROWSE;
                } else {
                    confirm_status_t cs = prepare_confirm(act, active_pane, &calc_view, &usb_view);
                    if (cs == CONFIRM_SHOW) {
                        ui_mode = UI_MODE_CONFIRM;
                    } else if (cs == CONFIRM_NONE) {
                        ui_mode = UI_MODE_BROWSE;
                        execute_action(act, active_pane, &calc_view, &usb_view);
                    } else {
                        ui_mode = UI_MODE_BROWSE;
                    }
                }
            }
        } else {
            /* UI_MODE_BROWSE */
            if (edge_clear) {
                break;
            }

            if (edge_alpha) {
                ui_mode = UI_MODE_HELP;
                dirty = true;
            }

            if (edge_2nd) {
                build_tools_menu(active_pane, &usb_view);
                if (menu_count > 0) {
                    ui_mode = UI_MODE_FILE_MENU;
                    dirty = true;
                }
            }

            if (edge_left && active_pane != PANE_CALC) {
                active_pane = PANE_CALC;
                dirty = true;
            }
            if (edge_right && active_pane != PANE_USB) {
                active_pane = PANE_USB;
                dirty = true;
            }

            pane_view_t *view = (active_pane == PANE_CALC) ? &calc_view : &usb_view;
            size_t item_count = (active_pane == PANE_CALC)
                ? calc_list.count
                : (usb_ctx.state == USB_STATE_MOUNTED ? usb_ctx.dir_list.count : 0);

            if (edge_down && view->cursor + 1 < item_count) {
                view->cursor++;
                clamp_view(view, item_count);
                dirty = true;
            }
            if (edge_up && view->cursor > 0) {
                view->cursor--;
                clamp_view(view, item_count);
                dirty = true;
            }

            if (edge_mode && item_count > 0) {
                if (active_pane == PANE_CALC) {
                    calc_list.entries[calc_view.cursor].selected =
                        !calc_list.entries[calc_view.cursor].selected;
                    dirty = true;
                } else {
                    usb_entry_t *ue = &usb_ctx.dir_list.entries[usb_view.cursor];
                    if (ue->is_parent) {
                        set_toast("Cannot mark '..'");
                        dirty = true;
                    } else {
                        ue->selected = !ue->selected;
                        dirty = true;
                    }
                }
            }

            if (edge_enter && item_count > 0) {
                if (active_pane == PANE_USB) {
                    const usb_entry_t *ue = &usb_ctx.dir_list.entries[usb_view.cursor];
                    if (ue->is_dir) {
                        if (vfs_usb_enter_dir(&usb_ctx, ue->name)) {
                            usb_view.cursor = 0;
                            usb_view.scroll = 0;
                            dirty = true;
                        }
                    } else {
                        build_file_menu(active_pane, &calc_view, &usb_view);
                        if (menu_count > 0) {
                            ui_mode = UI_MODE_FILE_MENU;
                            dirty = true;
                        }
                    }
                } else {
                    build_file_menu(active_pane, &calc_view, &usb_view);
                    if (menu_count > 0) {
                        ui_mode = UI_MODE_FILE_MENU;
                        dirty = true;
                    }
                }
            }

            if (edge_del && usb_ctx.state == USB_STATE_MOUNTED) {
                vfs_usb_eject(&usb_ctx);
                usb_view.cursor = 0;
                usb_view.scroll = 0;
                set_toast("USB drive safely ejected");
                dirty = true;
            }
        }

        prev_up = up;
        prev_down = down;
        prev_left = left;
        prev_right = right;
        prev_alpha = alpha;
        prev_enter = enter;
        prev_del = del;
        prev_clear = clear;
        prev_mode = mode;
        prev_2nd = second;

        vfs_usb_poll(&usb_ctx);
        if (usb_ctx.state != prev_usb_state) {
            prev_usb_state = usb_ctx.state;
            usb_view.cursor = 0;
            usb_view.scroll = 0;
            dirty = true;
        }

        if (gc_redraw_pending) {
            gc_redraw_pending = false;
            dirty = true;
        }

        if (dirty) {
            draw_ui(&calc_view, &usb_view, active_pane, ui_mode);
            dirty = false;
        }
    }

    vfs_usb_cleanup(&usb_ctx);
    gfx_End();
    return 0;
}

int main(void) {
    return app_loop(PANE_CALC);
}