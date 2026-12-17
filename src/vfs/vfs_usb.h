#ifndef VFS_USB_H
#define VFS_USB_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <usbdrvce.h>
#include <msddrvce.h>
#include <fatdrvce.h>

#ifdef __cplusplus
extern "C" {
#endif

#define USB_MAX_PARTITIONS 4
#define USB_MAX_ENTRIES    256
#define USB_MAX_PATH_LEN   256

typedef enum {
    USB_STATE_DISCONNECTED = 0,
    USB_STATE_ENUMERATING,
    USB_STATE_DEVICE_READY,
    USB_STATE_MOUNTED,
    USB_STATE_ERROR
} usb_mount_state_t;

typedef struct {
    char     name[14];    /* 8.3 filename + null terminator */
    uint32_t size;        /* File size in bytes (0 for directories) */
    uint8_t  attrib;      /* Raw FAT attribute bitmask */
    bool     is_dir;      /* True if directory or ".." */
    bool     is_parent;   /* True for synthetic ".." navigation entry */
    bool     selected;    /* Marked for batch copy/move/delete */
} usb_entry_t;

typedef struct {
    usb_entry_t entries[USB_MAX_ENTRIES];
    size_t      count;
} usb_dir_list_t;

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

    char              cwd[USB_MAX_PATH_LEN];
    usb_dir_list_t    dir_list;
} usb_vfs_ctx_t;

bool vfs_usb_init(usb_vfs_ctx_t *ctx);
void vfs_usb_poll(usb_vfs_ctx_t *ctx);
void vfs_usb_eject(usb_vfs_ctx_t *ctx);
void vfs_usb_cleanup(usb_vfs_ctx_t *ctx);

/**
 * Reads all entries in ctx->cwd into ctx->dir_list (folders sorted first).
 */
bool vfs_usb_scan_dir(usb_vfs_ctx_t *ctx);

/**
 * Enters a child directory name (or ".." to move up one level) and rescans.
 */
bool vfs_usb_enter_dir(usb_vfs_ctx_t *ctx, const char *dir_name);

/**
 * Navigates to the parent directory of ctx->cwd and rescans.
 */
bool vfs_usb_go_up(usb_vfs_ctx_t *ctx);

/**
 * Maps a fatdrvce error code to a short status-bar message (<= 20 chars).
 */
const char *vfs_usb_strerror(fat_error_t err);

/**
 * Creates a directory (1..8 char uppercase 8.3 name: A-Z, 0-9, '_', '-') inside ctx->cwd.
 */
fat_error_t vfs_usb_create_dir(usb_vfs_ctx_t *ctx, const char *dir_name);

#define USB_TREE_MAX_DEPTH 8

typedef struct {
    size_t files;
    size_t dirs;
    bool   depth_exceeded;
} usb_dir_stats_t;

/**
 * Pass 1 (read-only): iteratively counts descendant files and subdirectories inside dir_path.
 * Sets out->depth_exceeded = true if nesting exceeds USB_TREE_MAX_DEPTH or USB_MAX_PATH_LEN.
 */
fat_error_t vfs_usb_inspect_dir(usb_vfs_ctx_t *ctx, const char *dir_path, usb_dir_stats_t *out);

/**
 * Pass 2 (bottom-up): iteratively deletes all contents and then dir_path itself.
 * Refuses to delete "/", ctx->cwd, any ancestor of ctx->cwd, or trees exceeding USB_TREE_MAX_DEPTH.
 */
fat_error_t vfs_usb_delete_tree(
    usb_vfs_ctx_t *ctx,
    const char *dir_path,
    bool show_progress,
    usb_dir_stats_t *out_deleted,
    bool *out_cancelled
);

#ifdef __cplusplus
}
#endif

#endif /* VFS_USB_H */