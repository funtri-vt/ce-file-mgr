#include "vfs_usb.h"
#include <string.h>

/* -------------------------------------------------------------------------
 * fatdrvce <-> msddrvce Sector I/O Glue Callbacks
 * ------------------------------------------------------------------------- */

static uint24_t fat_read_sector(void *usr, uint32_t lba, uint24_t count, void *buffer) {
    return msd_Read((msd_t *)usr, lba, count, buffer);
}

static uint24_t fat_write_sector(void *usr, uint32_t lba, uint24_t count, const void *buffer) {
    return msd_Write((msd_t *)usr, lba, count, buffer);
}

/* -------------------------------------------------------------------------
 * Internal Unmount Helper
 * ------------------------------------------------------------------------- */

static void unmount_storage(usb_vfs_ctx_t *ctx) {
    if (ctx->fat_mounted) {
        fat_Close(&ctx->fat);
        ctx->fat_mounted = false;
    }
    if (ctx->msd_open) {
        msd_Close(&ctx->msd);
        ctx->msd_open = false;
    }
    ctx->partition_count = 0;
    ctx->active_partition = 0;
}

/* -------------------------------------------------------------------------
 * usbdrvce Hot-Plug Event Callback
 * ------------------------------------------------------------------------- */

static usb_error_t usb_event_handler(usb_event_t event, void *event_data, usb_callback_data_t *callback_data) {
    usb_vfs_ctx_t *ctx = (usb_vfs_ctx_t *)callback_data;

    switch (event) {
        case USB_DEVICE_CONNECTED_EVENT: {
            usb_device_t dev = (usb_device_t)event_data;
            /* Keep a reference and trigger a USB bus reset to begin enumeration */
            usb_RefDevice(dev);
            usb_ResetDevice(dev);
            ctx->state = USB_STATE_ENUMERATING;
            break;
        }

        case USB_DEVICE_ENABLED_EVENT: {
            usb_device_t dev = (usb_device_t)event_data;
            /* Ignore secondary devices if one is already active */
            if (ctx->usb_dev == NULL) {
                ctx->usb_dev = dev;
                ctx->state = USB_STATE_DEVICE_READY;
            }
            break;
        }

        case USB_DEVICE_DISCONNECTED_EVENT: {
            usb_device_t dev = (usb_device_t)event_data;
            if (dev == ctx->usb_dev) {
                unmount_storage(ctx);
                ctx->usb_dev = NULL;
                ctx->state = USB_STATE_DISCONNECTED;
            }
            usb_UnrefDevice(dev);
            break;
        }

        default:
            break;
    }

    return USB_SUCCESS;
}

/* -------------------------------------------------------------------------
 * Public API
 * ------------------------------------------------------------------------- */

bool vfs_usb_init(usb_vfs_ctx_t *ctx) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->state = USB_STATE_DISCONNECTED;

    usb_error_t err = usb_Init(usb_event_handler, ctx, NULL, USB_DEFAULT_INIT_FLAGS);
    if (err != USB_SUCCESS) {
        ctx->state = USB_STATE_ERROR;
        ctx->last_error = err;
        return false;
    }
    return true;
}

static void mount_device(usb_vfs_ctx_t *ctx) {
    msd_error_t msd_err = msd_Open(&ctx->msd, ctx->usb_dev);
    if (msd_err != MSD_SUCCESS) {
        ctx->state = USB_STATE_ERROR;
        ctx->last_error = msd_err;
        return;
    }
    ctx->msd_open = true;

    /* Discover MBR/GPT partitions */
    ctx->partition_count = msd_FindPartitions(&ctx->msd, ctx->partitions, USB_MAX_PARTITIONS);

    /*
     * Superfloppy fallback: Some flash drives are formatted directly as FAT32
     * without an MBR/GPT partition table (partition_count == 0, start LBA = 0).
     */
    uint32_t start_lba = 0;
    if (ctx->partition_count > 0) {
        ctx->active_partition = 0;
        start_lba = ctx->partitions[0].first_lba;
    }

    fat_error_t fat_err = fat_Open(
        &ctx->fat,
        fat_read_sector,
        fat_write_sector,
        &ctx->msd,
        start_lba
    );

    if (fat_err != FAT_SUCCESS) {
        unmount_storage(ctx);
        ctx->state = USB_STATE_ERROR;
        ctx->last_error = fat_err;
        return;
    }

    ctx->fat_mounted = true;
    ctx->state = USB_STATE_MOUNTED;
}

void vfs_usb_poll(usb_vfs_ctx_t *ctx) {
    /* Pump USB host controller events */
    usb_HandleEvents();

    /* Complete MSD + FAT mounting outside the USB callback context */
    if (ctx->state == USB_STATE_DEVICE_READY && ctx->usb_dev != NULL) {
        mount_device(ctx);
    }
}

void vfs_usb_eject(usb_vfs_ctx_t *ctx) {
    unmount_storage(ctx);
    if (ctx->usb_dev != NULL) {
        ctx->state = USB_STATE_DISCONNECTED;
    }
}

void vfs_usb_cleanup(usb_vfs_ctx_t *ctx) {
    unmount_storage(ctx);
    if (ctx->usb_dev != NULL) {
        usb_UnrefDevice(ctx->usb_dev);
        ctx->usb_dev = NULL;
    }
    usb_Cleanup();
}