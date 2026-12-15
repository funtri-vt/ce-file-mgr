#include <stdbool.h>
#include <string.h>
#include <tice.h>
#include <keypadc.h>
#include <graphx.h>
#include "vfs/vfs_usb.h"
#include "vfs/vfs_calc.h"

#define VISIBLE_ROWS 15

typedef enum {
    PANE_CALC = 0,
    PANE_USB  = 1
} active_pane_t;

typedef struct {
    size_t cursor;
    size_t scroll;
} pane_view_t;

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

static void draw_ui(
    const calc_vfs_list_t *calc,
    const pane_view_t *calc_view,
    const usb_vfs_ctx_t *usb,
    const pane_view_t *usb_view,
    active_pane_t active_pane
) {
    gfx_FillScreen(255);

    /* Top Header Bars (Active pane highlighted in dark blue/black, inactive in gray) */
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

    /* Sub-header showing current USB path */
    gfx_SetColor(231);
    gfx_FillRectangle(0, 16, 320, 12);
    gfx_SetTextFGColor(0);
    gfx_SetTextXY(4, 18);
    gfx_PrintString("VAT: ");
    gfx_PrintUInt((unsigned int)calc->count, 1);
    gfx_PrintString(" vars");

    gfx_SetTextXY(164, 18);
    if (usb->state == USB_STATE_MOUNTED) {
        const char *path_disp = usb->cwd;
        size_t plen = strlen(path_disp);
        if (plen > 18) {
            path_disp += (plen - 18);
        }
        gfx_PrintString(path_disp);
    } else {
        gfx_PrintString("Not Mounted");
    }

    /* Center Divider */
    gfx_SetColor(0);
    gfx_VertLine(160, 0, 224);

    /* Left Pane: Calculator Variables */
    for (size_t row = 0; row < VISIBLE_ROWS; row++) {
        size_t idx = calc_view->scroll + row;
        if (idx >= calc->count) {
            break;
        }

        const calc_entry_t *e = &calc->entries[idx];
        int y = 32 + (int)(row * 12);

        if (idx == calc_view->cursor) {
            gfx_SetColor(active_pane == PANE_CALC ? 191 : 231);
            gfx_FillRectangle(1, y - 1, 158, 11);
        }

        gfx_SetTextFGColor(e->selected ? 192 : 0);
        gfx_SetTextXY(4, y);
        gfx_PrintString(e->selected ? "*" : " ");
        gfx_PrintString(e->display_name);

        gfx_SetTextXY(84, y);
        gfx_PrintString(vfs_calc_type_label(e->type));

        gfx_SetTextXY(124, y);
        gfx_PrintString(e->archived ? "ARC" : "RAM");
    }

    /* Right Pane: USB Drive Status & Directory Listing */
    gfx_SetTextFGColor(0);
    if (usb->state != USB_STATE_MOUNTED) {
        gfx_SetTextXY(166, 36);
        switch (usb->state) {
            case USB_STATE_DISCONNECTED:
                gfx_PrintString("No USB drive");
                break;
            case USB_STATE_ENUMERATING:
                gfx_PrintString("Enumerating...");
                break;
            case USB_STATE_DEVICE_READY:
                gfx_PrintString("Mounting FAT32...");
                break;
            case USB_STATE_ERROR:
                gfx_PrintString("Mount Error: ");
                gfx_PrintInt(usb->last_error, 1);
                break;
            default:
                break;
        }
    } else if (usb->dir_list.count == 0) {
        gfx_SetTextXY(166, 36);
        gfx_PrintString("(Empty directory)");
    } else {
        for (size_t row = 0; row < VISIBLE_ROWS; row++) {
            size_t idx = usb_view->scroll + row;
            if (idx >= usb->dir_list.count) {
                break;
            }

            const usb_entry_t *e = &usb->dir_list.entries[idx];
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

    /* Bottom Status Bar */
    gfx_SetColor(0);
    gfx_FillRectangle(0, 224, 320, 16);
    gfx_SetTextFGColor(255);
    gfx_SetTextXY(4, 228);

    if (active_pane == PANE_CALC && calc->count > 0) {
        const calc_entry_t *e = &calc->entries[calc_view->cursor];
        gfx_PrintString(e->display_name);
        gfx_PrintString(": ");
        gfx_PrintUInt((unsigned int)e->size, 1);
        gfx_PrintString(" B");
    } else if (active_pane == PANE_USB && usb->state == USB_STATE_MOUNTED && usb->dir_list.count > 0) {
        const usb_entry_t *e = &usb->dir_list.entries[usb_view->cursor];
        gfx_PrintString(e->name);
        if (e->is_dir) {
            gfx_PrintString(" <DIR>");
        } else {
            gfx_PrintString(": ");
            gfx_PrintUInt((unsigned int)e->size, 1);
            gfx_PrintString(" B");
        }
    }

    gfx_SetTextXY(182, 228);
    gfx_PrintString("[</>]Pane [ENT]Open");

    gfx_SwapDraw();
}

/* Place large VFS state buffers in .bss (~60 KB available) instead of the 4 KB stack */
static usb_vfs_ctx_t usb_ctx;
static calc_vfs_list_t calc_list;

int main(void) {
    active_pane_t active_pane = PANE_CALC;
    pane_view_t calc_view = {0, 0};
    pane_view_t usb_view = {0, 0};

    uint8_t prev_up = 0, prev_down = 0, prev_left = 0, prev_right = 0;
    uint8_t prev_alpha = 0, prev_enter = 0, prev_del = 0;
    bool dirty = true;
    usb_mount_state_t prev_usb_state = (usb_mount_state_t)-1;

    gfx_Begin();
    gfx_SetDrawBuffer();

    vfs_calc_scan(&calc_list);
    vfs_usb_init(&usb_ctx);

    while (true) {
        kb_Scan();
        if (kb_Data[6] & kb_Clear) {
            break;
        }

        uint8_t up    = kb_Data[7] & kb_Up;
        uint8_t down  = kb_Data[7] & kb_Down;
        uint8_t left  = kb_Data[7] & kb_Left;
        uint8_t right = kb_Data[7] & kb_Right;
        uint8_t alpha = kb_Data[2] & kb_Alpha;
        uint8_t enter = kb_Data[6] & kb_Enter;
        uint8_t del   = kb_Data[1] & kb_Del;

        /* Switch active pane */
        if (left && !prev_left && active_pane != PANE_CALC) {
            active_pane = PANE_CALC;
            dirty = true;
        }
        if (right && !prev_right && active_pane != PANE_USB) {
            active_pane = PANE_USB;
            dirty = true;
        }

        /* Vertical scrolling in active pane */
        pane_view_t *view = (active_pane == PANE_CALC) ? &calc_view : &usb_view;
        size_t item_count = (active_pane == PANE_CALC)
            ? calc_list.count
            : (usb_ctx.state == USB_STATE_MOUNTED ? usb_ctx.dir_list.count : 0);

        if (down && !prev_down && view->cursor + 1 < item_count) {
            view->cursor++;
            clamp_view(view, item_count);
            dirty = true;
        }
        if (up && !prev_up && view->cursor > 0) {
            view->cursor--;
            clamp_view(view, item_count);
            dirty = true;
        }

        /* Multi-select toggle with [ALPHA] */
        if (alpha && !prev_alpha && item_count > 0) {
            if (active_pane == PANE_CALC) {
                calc_list.entries[calc_view.cursor].selected =
                    !calc_list.entries[calc_view.cursor].selected;
                dirty = true;
            } else {
                usb_entry_t *ue = &usb_ctx.dir_list.entries[usb_view.cursor];
                if (!ue->is_parent) {
                    ue->selected = !ue->selected;
                    dirty = true;
                }
            }
        }

        /* Folder traversal on USB pane with [ENTER] */
        if (enter && !prev_enter && active_pane == PANE_USB &&
            usb_ctx.state == USB_STATE_MOUNTED && usb_ctx.dir_list.count > 0) {
            const usb_entry_t *ue = &usb_ctx.dir_list.entries[usb_view.cursor];
            if (ue->is_dir && vfs_usb_enter_dir(&usb_ctx, ue->name)) {
                usb_view.cursor = 0;
                usb_view.scroll = 0;
                dirty = true;
            }
        }

        /* Safe eject hotkey */
        if (del && !prev_del && usb_ctx.state == USB_STATE_MOUNTED) {
            vfs_usb_eject(&usb_ctx);
            usb_view.cursor = 0;
            usb_view.scroll = 0;
            dirty = true;
        }

        prev_up = up;
        prev_down = down;
        prev_left = left;
        prev_right = right;
        prev_alpha = alpha;
        prev_enter = enter;
        prev_del = del;

        vfs_usb_poll(&usb_ctx);
        if (usb_ctx.state != prev_usb_state) {
            prev_usb_state = usb_ctx.state;
            usb_view.cursor = 0;
            usb_view.scroll = 0;
            dirty = true;
        }

        if (dirty) {
            draw_ui(&calc_list, &calc_view, &usb_ctx, &usb_view, active_pane);
            dirty = false;
        }
    }

    vfs_usb_cleanup(&usb_ctx);
    gfx_End();
    return 0;
}