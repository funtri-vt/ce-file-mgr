#ifndef VFS_USB_H
#define VFS_USB_H

#include <stdbool.h>
#include <stdint.h>
#include <usbdrvce.h>
#include <msddrvce.h>
#include <fatdrvce.h>

#ifdef __cplusplus
extern "C" {
#endif

#define USB_MAX_PARTITIONS 4

typedef enum {
    USB_STATE_DISCONNECTED = 0,
    USB_STATE_ENUMERATING,
    USB_STATE_DEVICE_READY,
    USB_STATE_MOUNTED,
    USB_STATE_ERROR
} usb_mount_state_t;

typedef struct {
    usb_mount_state_t state;
    usb_device_t      usb_dev;
    msd_t             msd;
    fat_t             fat;
    bool              msd_open;
    bool              fat_mounted;
    uint8_t           partition_count;
    uint8_t           active_partition;
    msd_partition_t   partitions[USB_MAX_PARTITIONS];
    int               last_error;
} usb_vfs_ctx_t;

/**
 * Initializes usbdrvce and prepares the hot-plug context.
 * Must be paired with vfs_usb_cleanup() before program exit.
 */
bool vfs_usb_init(usb_vfs_ctx_t *ctx);

/**
 * Advances USB events and drives mounting transitions.
 * Call once per frame inside the main event loop.
 */
void vfs_usb_poll(usb_vfs_ctx_t *ctx);

/**
 * Safely flushes and unmounts FAT32 and MSD without tearing down the USB host.
 * Call this when the user selects "Safely Eject".
 */
void vfs_usb_eject(usb_vfs_ctx_t *ctx);

/**
 * Tears down active mounts and shuts down usbdrvce completely.
 */
void vfs_usb_cleanup(usb_vfs_ctx_t *ctx);

#ifdef __cplusplus
}
#endif

#endif /* VFS_USB_H */