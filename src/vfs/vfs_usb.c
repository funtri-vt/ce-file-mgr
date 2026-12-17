#include "vfs_usb.h"
#include "fatdrvce.h"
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
    ctx->dir_list.count = 0;
    strcpy(ctx->cwd, "/");
}

/* -------------------------------------------------------------------------
 * usbdrvce Hot-Plug Event Callback
 * ------------------------------------------------------------------------- */

static usb_error_t usb_event_handler(usb_event_t event, void *event_data, usb_callback_data_t *callback_data) {
    usb_vfs_ctx_t *ctx = (usb_vfs_ctx_t *)callback_data;

    switch (event) {
        case USB_DEVICE_CONNECTED_EVENT: {
            usb_device_t dev = (usb_device_t)event_data;
            usb_RefDevice(dev);
            usb_ResetDevice(dev);
            ctx->state = USB_STATE_ENUMERATING;
            break;
        }

        case USB_DEVICE_ENABLED_EVENT: {
            usb_device_t dev = (usb_device_t)event_data;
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
 * Lifecycle & Mounting
 * ------------------------------------------------------------------------- */

bool vfs_usb_init(usb_vfs_ctx_t *ctx) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->state = USB_STATE_DISCONNECTED;
    strcpy(ctx->cwd, "/");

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

    ctx->partition_count = msd_FindPartitions(&ctx->msd, ctx->partitions, USB_MAX_PARTITIONS);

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
    strcpy(ctx->cwd, "/");
    vfs_usb_scan_dir(ctx);
}

void vfs_usb_poll(usb_vfs_ctx_t *ctx) {
    usb_HandleEvents();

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

/* -------------------------------------------------------------------------
 * FAT32 Directory Listing & Folder Traversal
 * ------------------------------------------------------------------------- */

static void insert_sorted_entry(usb_dir_list_t *list, const usb_entry_t *item) {
    if (list->count >= USB_MAX_ENTRIES) {
        return;
    }

    /* Keep ".." pinned at index 0, then directories before files */
    size_t pos = list->count;
    while (pos > 0) {
        const usb_entry_t *prev = &list->entries[pos - 1];
        if (prev->is_parent) {
            break;
        }
        if (prev->is_dir && !item->is_dir) {
            break;
        }
        if (prev->is_dir == item->is_dir && strcmp(prev->name, item->name) <= 0) {
            break;
        }
        list->entries[pos] = list->entries[pos - 1];
        pos--;
    }

    list->entries[pos] = *item;
    list->count++;
}

bool vfs_usb_scan_dir(usb_vfs_ctx_t *ctx) {
    if (!ctx->fat_mounted) {
        ctx->dir_list.count = 0;
        return false;
    }

    fat_dir_t dir;
    fat_error_t err = fat_OpenDir(&ctx->fat, ctx->cwd, &dir);
    if (err != FAT_SUCCESS) {
        ctx->last_error = err;
        return false;
    }

    ctx->dir_list.count = 0;

    /* Synthesize ".." entry whenever not at the root directory */
    if (strcmp(ctx->cwd, "/") != 0) {
        usb_entry_t parent;
        memset(&parent, 0, sizeof(parent));
        strcpy(parent.name, "..");
        parent.is_dir = true;
        parent.is_parent = true;
        ctx->dir_list.entries[ctx->dir_list.count++] = parent;
    }

    fat_dir_entry_t raw;
    while (fat_ReadDir(&dir, &raw) == FAT_SUCCESS) {
        if (raw.name[0] == '\0') {
            break;
        }

        /* Skip volume labels and raw "." / ".." entries */
        if (raw.attrib & FAT_VOLLABEL) {
            continue;
        }
        if (strcmp(raw.name, ".") == 0 || strcmp(raw.name, "..") == 0) {
            continue;
        }

        usb_entry_t item;
        memset(&item, 0, sizeof(item));
        strncpy(item.name, raw.name, sizeof(item.name) - 1);
        item.size     = raw.size;
        item.attrib   = raw.attrib;
        item.is_dir   = ((raw.attrib & FAT_DIR) != 0);
        item.is_parent = false;
        item.selected = false;

        insert_sorted_entry(&ctx->dir_list, &item);
    }

    fat_CloseDir(&dir);
    return true;
}

bool vfs_usb_go_up(usb_vfs_ctx_t *ctx) {
    if (!ctx->fat_mounted || strcmp(ctx->cwd, "/") == 0) {
        return false;
    }

    static char backup[USB_MAX_PATH_LEN];
    strcpy(backup, ctx->cwd);

    char *last_slash = strrchr(ctx->cwd, '/');
    if (last_slash == NULL || last_slash == ctx->cwd) {
        strcpy(ctx->cwd, "/");
    } else {
        *last_slash = '\0';
    }

    if (!vfs_usb_scan_dir(ctx)) {
        strcpy(ctx->cwd, backup);
        return false;
    }
    return true;
}

bool vfs_usb_enter_dir(usb_vfs_ctx_t *ctx, const char *dir_name) {
    if (!ctx->fat_mounted || dir_name == NULL) {
        return false;
    }

    if (strcmp(dir_name, "..") == 0) {
        return vfs_usb_go_up(ctx);
    }

    static char backup[USB_MAX_PATH_LEN];
    strcpy(backup, ctx->cwd);

    size_t cwd_len = strlen(ctx->cwd);
    size_t name_len = strlen(dir_name);
    bool at_root = (cwd_len == 1 && ctx->cwd[0] == '/');

    if (cwd_len + (at_root ? 0 : 1) + name_len >= USB_MAX_PATH_LEN) {
        return false;
    }

    if (!at_root) {
        strcat(ctx->cwd, "/");
    }
    strcat(ctx->cwd, dir_name);

    if (!vfs_usb_scan_dir(ctx)) {
        strcpy(ctx->cwd, backup);
        return false;
    }
    return true;
}

static bool names_equal_ci(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a++;
        char cb = *b++;
        if (ca >= 'a' && ca <= 'z') ca = (char)(ca - 32);
        if (cb >= 'a' && cb <= 'z') cb = (char)(cb - 32);
        if (ca != cb) return false;
    }
    return (*a == '\0' && *b == '\0');
}

const char *vfs_usb_strerror(fat_error_t err) {
    switch (err) {
        case FAT_SUCCESS:                   return "OK";
        case FAT_ERROR_EXISTS:              return "Name already exists";
        case FAT_ERROR_INVALID_NAME:        return "Invalid name";
        case FAT_ERROR_INVALID_PATH:        return "Path too long/bad";
        case FAT_ERROR_DIRECTORY_NOT_EMPTY: return "Folder not empty";
        case FAT_ERROR_RDONLY:              return "Item is read-only";
        case FAT_ERROR_FAILED_ALLOC:        return "USB drive full";
        case FAT_ERROR_NOT_FOUND:           return "Not found";
        default:                            return "USB FAT error";
    }
}

fat_error_t vfs_usb_create_dir(usb_vfs_ctx_t *ctx, const char *dir_name) {
    if (ctx == NULL || !ctx->fat_mounted) {
        return FAT_ERROR_INVALID_PARAM;
    }
    if (dir_name == NULL || dir_name[0] == '\0') {
        return FAT_ERROR_INVALID_NAME;
    }

    char upper[9];
    size_t len = 0;
    while (dir_name[len] != '\0') {
        if (len >= 8) {
            return FAT_ERROR_INVALID_NAME;
        }
        char c = dir_name[len];
        if (c >= 'a' && c <= 'z') {
            c = (char)(c - 32);
        }
        bool valid = (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9') ||
                     (c == '_') || (c == '-');
        if (!valid) {
            return FAT_ERROR_INVALID_NAME;
        }
        upper[len++] = c;
    }
    upper[len] = '\0';

    size_t cwd_len = strlen(ctx->cwd);
    bool at_root = (cwd_len == 1 && ctx->cwd[0] == '/');
    if (cwd_len + (at_root ? 0 : 1) + len >= USB_MAX_PATH_LEN) {
        return FAT_ERROR_INVALID_PATH;
    }

    fat_dir_t dir;
    fat_error_t err = fat_OpenDir(&ctx->fat, ctx->cwd, &dir);
    if (err != FAT_SUCCESS) {
        return err;
    }

    bool exists = false;
    fat_dir_entry_t raw;
    while (fat_ReadDir(&dir, &raw) == FAT_SUCCESS) {
        if (raw.name[0] == '\0') {
            break;
        }
        if (raw.attrib & FAT_VOLLABEL) {
            continue;
        }
        if (names_equal_ci(raw.name, upper)) {
            exists = true;
            break;
        }
    }
    fat_CloseDir(&dir);

    if (exists) {
        return FAT_ERROR_EXISTS;
    }

    return fat_Create(&ctx->fat, ctx->cwd, upper, FAT_DIR);
}