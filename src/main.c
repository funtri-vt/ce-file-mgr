#include <stdbool.h>
#include <tice.h>
#include <keypadc.h>
#include <graphx.h>
#include "vfs/vfs_usb.h"

static void draw_status(const usb_vfs_ctx_t *usb) {
    gfx_FillScreen(255);
    gfx_SetTextFGColor(0);
    gfx_SetTextXY(10, 10);
    gfx_PrintString("TI-84 Plus CE File Manager");

    gfx_SetTextXY(10, 30);
    switch (usb->state) {
        case USB_STATE_DISCONNECTED:
            gfx_PrintString("USB: No drive connected");
            break;
        case USB_STATE_ENUMERATING:
            gfx_PrintString("USB: Enumerating device...");
            break;
        case USB_STATE_DEVICE_READY:
            gfx_PrintString("USB: Mounting FAT32...");
            break;
        case USB_STATE_MOUNTED:
            gfx_PrintString("USB: FAT32 Mounted! [DEL] to Eject");
            break;
        case USB_STATE_ERROR:
            gfx_PrintString("USB: Mount Error (Code: ");
            gfx_PrintInt(usb->last_error, 1);
            gfx_PrintString(")");
            break;
    }

    gfx_SetTextXY(10, 220);
    gfx_PrintString("Press [CLEAR] to exit");
    gfx_SwapDraw();
}

int main(void) {
    usb_vfs_ctx_t usb_ctx;
    usb_mount_state_t prev_state = (usb_mount_state_t)-1;

    gfx_Begin();
    gfx_SetDrawBuffer();

    vfs_usb_init(&usb_ctx);

    while (true) {
        kb_Scan();
        if (kb_Data[6] & kb_Clear) {
            break;
        }

        /* Safe eject hotkey */
        if ((kb_Data[1] & kb_Del) && usb_ctx.state == USB_STATE_MOUNTED) {
            vfs_usb_eject(&usb_ctx);
        }

        vfs_usb_poll(&usb_ctx);

        /* Re-render on state change (or whenever UI updates) */
        if (usb_ctx.state != prev_state) {
            draw_status(&usb_ctx);
            prev_state = usb_ctx.state;
        }
    }

    vfs_usb_cleanup(&usb_ctx);
    gfx_End();
    return 0;
}