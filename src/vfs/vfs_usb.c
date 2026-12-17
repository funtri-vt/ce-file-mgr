#include "vfs_usb.h"
#include "fatdrvce.h"
#include "../ui/ui_progress.h"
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


static char   last_err_msg[30];
static char   tree_fail_step = 0;
static size_t tree_fail_done = 0;
static char   tree_fail_name[13];

static const char *path_basename(const char *p) {
    const char *s = strrchr(p, '/');
    return (s != NULL && s[1] != '\0') ? (s + 1) : p;
}

static void record_tree_fail(char step, size_t done, const char *name) {
    tree_fail_step = step;
    tree_fail_done = done;
    memset(tree_fail_name, 0, sizeof(tree_fail_name));
    if (name != NULL) {
        strncpy(tree_fail_name, name, sizeof(tree_fail_name) - 1);
    }
}

static void append_int_str(char *dst, size_t dst_size, int val) {
    size_t len = strlen(dst);
    unsigned int uv;
    if (val < 0) {
        if (len + 1 < dst_size) {
            dst[len++] = '-';
        }
        uv = (unsigned int)(0L - (long)val);
    } else {
        uv = (unsigned int)val;
    }
    char rev[10];
    size_t r = 0;
    do {
        rev[r++] = (char)('0' + (uv % 10U));
        uv /= 10U;
    } while (uv > 0U && r < sizeof(rev));
    while (r > 0 && len + 1 < dst_size) {
        dst[len++] = rev[--r];
    }
    dst[len] = '\0';
}

const char *vfs_usb_strerror(fat_error_t err) {
    if (tree_fail_step != 0) {
        memset(last_err_msg, 0, sizeof(last_err_msg));
        last_err_msg[0] = tree_fail_step;
        last_err_msg[1] = '#';
        last_err_msg[2] = '\0';
        append_int_str(last_err_msg, sizeof(last_err_msg), (int)tree_fail_done);
        strncat(last_err_msg, " e", sizeof(last_err_msg) - strlen(last_err_msg) - 1);
        append_int_str(last_err_msg, sizeof(last_err_msg), (int)err);
        if (tree_fail_name[0] != '\0') {
            strncat(last_err_msg, " ", sizeof(last_err_msg) - strlen(last_err_msg) - 1);
            strncat(last_err_msg, tree_fail_name, sizeof(last_err_msg) - strlen(last_err_msg) - 1);
        }
        tree_fail_step = 0;
        return last_err_msg;
    }

    switch (err) {
        case FAT_SUCCESS:                   return "OK";
        case FAT_ERROR_INVALID_PARAM:       return "FAT: invalid param";
        case FAT_ERROR_INVALID_CLUSTER:     return "FAT: bad cluster";
        case FAT_ERROR_INVALID_POSITION:    return "FAT: bad position";
        case FAT_ERROR_NOT_FOUND:           return "Not found";
        case FAT_ERROR_EXISTS:              return "Name already exists";
        case FAT_ERROR_INVALID_PATH:        return "Path too long/bad";
        case FAT_ERROR_FAILED_ALLOC:        return "USB drive full";
        case FAT_ERROR_CLUSTER_CHAIN:       return "FAT: bad chain";
        case FAT_ERROR_DIRECTORY_NOT_EMPTY: return "Folder not empty";
        case FAT_ERROR_NO_VOLUME_LABEL:     return "FAT: no vol label";
        case FAT_ERROR_RDONLY:              return "Item is read-only";
        case FAT_ERROR_RW_FAILED:           return "FAT: R/W failed";
        case FAT_ERROR_INVALID_FILESYSTEM:  return "FAT: bad FS";
        case FAT_ERROR_INVALID_SIZE:        return "FAT: invalid size";
        case FAT_ERROR_INVALID_MAGIC:       return "FAT: bad magic";
        case FAT_ERROR_INVALID_SIGNATURE:   return "FAT: bad sig";
        case FAT_ERROR_NO_MORE_ENTRIES:     return "FAT: no more ents";
        case FAT_ERROR_INVALID_NAME:        return "Invalid name";
        default:
            memset(last_err_msg, 0, sizeof(last_err_msg));
            strcpy(last_err_msg, "FAT err ");
            append_int_str(last_err_msg, sizeof(last_err_msg), (int)err);
            return last_err_msg;
    }
}

fat_error_t vfs_usb_create_dir(usb_vfs_ctx_t *ctx, const char *dir_name) {
    tree_fail_step = 0;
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

/* -------------------------------------------------------------------------
 * Iterative Directory Inspect & Delete Engine (.bss state for 4 KiB stack)
 * ------------------------------------------------------------------------- */

#define USB_DEL_BATCH_SIZE 16

static char          tree_path[USB_MAX_PATH_LEN];
static char          tree_child_path[USB_MAX_PATH_LEN];
static fat_dir_t     tree_dirs[USB_TREE_MAX_DEPTH];
static size_t        tree_parent_len[USB_TREE_MAX_DEPTH];
static char          tree_file_batch[USB_DEL_BATCH_SIZE][13];
static char          tree_subdir_name[13];
static ui_progress_t tree_prog;

static bool join_child_path(const char *dir_path, const char *name, char out[USB_MAX_PATH_LEN]) {
    size_t dlen = strlen(dir_path);
    size_t nlen = strlen(name);
    bool at_root = (dlen == 1 && dir_path[0] == '/');
    if (dlen + (at_root ? 0U : 1U) + nlen >= USB_MAX_PATH_LEN) {
        return false;
    }
    memcpy(out, dir_path, dlen);
    size_t pos = dlen;
    if (!at_root) {
        out[pos++] = '/';
    }
    memcpy(&out[pos], name, nlen + 1U);
    return true;
}

static bool is_same_or_parent_path(const char *base, const char *target) {
    size_t blen = strlen(base);
    if (blen == 1 && base[0] == '/') {
        return (target[0] == '/');
    }
    if (strncmp(base, target, blen) != 0) {
        return false;
    }
    return (target[blen] == '\0' || target[blen] == '/');
}

fat_error_t vfs_usb_inspect_dir(usb_vfs_ctx_t *ctx, const char *dir_path, usb_dir_stats_t *out) {
    if (ctx == NULL || dir_path == NULL || out == NULL || !ctx->fat_mounted) {
        return FAT_ERROR_INVALID_PARAM;
    }

    tree_fail_step = 0;

    memset(out, 0, sizeof(*out));
    if (dir_path[0] == '\0' || strlen(dir_path) >= USB_MAX_PATH_LEN) {
        return FAT_ERROR_INVALID_PATH;
    }

    strcpy(tree_path, dir_path);

    int depth = 0;
    fat_error_t err = fat_OpenDir(&ctx->fat, tree_path, &tree_dirs[0]);
    if (err != FAT_SUCCESS) {
        record_tree_fail('I', 0, path_basename(tree_path));
        return err;
    }

    while (depth >= 0) {
        fat_dir_entry_t raw;
        err = fat_ReadDir(&tree_dirs[depth], &raw);
        if (err == FAT_ERROR_NO_MORE_ENTRIES) {
            raw.name[0] = '\0';
        } else if (err != FAT_SUCCESS) {
            for (int d = depth; d >= 0; d--) {
                fat_CloseDir(&tree_dirs[d]);
            }
            record_tree_fail('I', 0, path_basename(tree_path));
            return err;
        }

        if (raw.name[0] == '\0') {
            fat_CloseDir(&tree_dirs[depth]);
            if (depth > 0) {
                tree_path[tree_parent_len[depth]] = '\0';
            }
            depth--;
            continue;
        }

        if ((raw.attrib & FAT_VOLLABEL) ||
            strcmp(raw.name, ".") == 0 ||
            strcmp(raw.name, "..") == 0) {
            continue;
        }

        if (raw.attrib & FAT_DIR) {
            out->dirs++;
            if (depth + 1 >= (int)USB_TREE_MAX_DEPTH) {
                out->depth_exceeded = true;
                continue;
            }
            size_t prev_len = strlen(tree_path);
            if (!join_child_path(tree_path, raw.name, tree_child_path)) {
                out->depth_exceeded = true;
                continue;
            }
            fat_error_t child_err = fat_OpenDir(&ctx->fat, tree_child_path, &tree_dirs[depth + 1]);
            if (child_err != FAT_SUCCESS) {
                for (int d = depth; d >= 0; d--) {
                    fat_CloseDir(&tree_dirs[d]);
                }
                record_tree_fail('I', 0, path_basename(tree_path));
                return child_err;
            }
            tree_parent_len[depth + 1] = prev_len;
            strcpy(tree_path, tree_child_path);
            depth++;
        } else {
            out->files++;
        }
    }

    return FAT_SUCCESS;
}

fat_error_t vfs_usb_delete_tree(
    usb_vfs_ctx_t *ctx,
    const char *dir_path,
    bool show_progress,
    usb_dir_stats_t *out_deleted,
    bool *out_cancelled
) {
    if (out_deleted != NULL) {
        memset(out_deleted, 0, sizeof(*out_deleted));
    }
    if (out_cancelled != NULL) {
        *out_cancelled = false;
    }

    if (ctx == NULL || dir_path == NULL || !ctx->fat_mounted) {
        return FAT_ERROR_INVALID_PARAM;
    }
    if (dir_path[0] == '\0' || strcmp(dir_path, "/") == 0 || strlen(dir_path) >= USB_MAX_PATH_LEN) {
        return FAT_ERROR_INVALID_PATH;
    }
    if (is_same_or_parent_path(dir_path, ctx->cwd)) {
        return FAT_ERROR_INVALID_PATH;
    }

    /* Pass 1: verify depth limit and compute total work for progress bar */
    usb_dir_stats_t stats;
    fat_error_t err = vfs_usb_inspect_dir(ctx, dir_path, &stats);
    if (err != FAT_SUCCESS) {
        return err;
    }
    if (stats.depth_exceeded) {
        return FAT_ERROR_INVALID_PATH;
    }

    uint32_t total = (uint32_t)stats.files + (uint32_t)stats.dirs + 1U;
    uint32_t done = 0;
    bool use_progress = (show_progress && total > 1U);

    if (use_progress) {
        const char *root_name = strrchr(dir_path, '/');
        root_name = (root_name != NULL && root_name[1] != '\0') ? (root_name + 1) : dir_path;
        ui_progress_begin(&tree_prog, "Deleting folder...", root_name, total, true);
    }

    /* Pass 2: close dir handle before every fat_Delete() */
    strcpy(tree_path, dir_path);
    int depth = 0;

    while (depth >= 0) {
        err = fat_OpenDir(&ctx->fat, tree_path, &tree_dirs[0]);
        if (err != FAT_SUCCESS) {
            if (use_progress) ui_progress_end(&tree_prog);
            return err;
        }

        size_t batch_count = 0;
        bool has_subdir = false;
        fat_dir_entry_t raw;

        while ((err = fat_ReadDir(&tree_dirs[0], &raw)) == FAT_SUCCESS) {
            if (raw.name[0] == '\0') {
                break;
            }
            if ((raw.attrib & FAT_VOLLABEL) ||
                strcmp(raw.name, ".") == 0 ||
                strcmp(raw.name, "..") == 0) {
                continue;
            }
            if (raw.attrib & FAT_DIR) {
                if (!has_subdir) {
                    has_subdir = true;
                    memcpy(tree_subdir_name, raw.name, sizeof(tree_subdir_name));
                    tree_subdir_name[sizeof(tree_subdir_name) - 1] = '\0';
                }
            } else if (batch_count < USB_DEL_BATCH_SIZE) {
                memcpy(tree_file_batch[batch_count], raw.name, sizeof(tree_file_batch[0]));
                tree_file_batch[batch_count][sizeof(tree_file_batch[0]) - 1] = '\0';
                batch_count++;
                if (batch_count == USB_DEL_BATCH_SIZE) {
                    break;
                }
            }
        }

        fat_CloseDir(&tree_dirs[0]);

        if (err != FAT_SUCCESS && err != FAT_ERROR_NO_MORE_ENTRIES) {
            if (use_progress) ui_progress_end(&tree_prog);
            return err;
        }

        if (batch_count > 0) {
            for (size_t i = 0; i < batch_count; i++) {
                if (!join_child_path(tree_path, tree_file_batch[i], tree_child_path)) {
                    if (use_progress) ui_progress_end(&tree_prog);
                    return FAT_ERROR_INVALID_PATH;
                }
                err = fat_Delete(&ctx->fat, tree_child_path);
                if (err != FAT_SUCCESS) {
                    if (use_progress) ui_progress_end(&tree_prog);
                    return err;
                }
                done++;
                if (out_deleted != NULL) out_deleted->files++;
                if (use_progress && !ui_progress_update(&tree_prog, done, tree_file_batch[i])) {
                    if (out_cancelled != NULL) *out_cancelled = true;
                    ui_progress_end(&tree_prog);
                    return FAT_SUCCESS;
                }
            }
        } else if (has_subdir) {
            if (depth + 1 >= (int)USB_TREE_MAX_DEPTH) {
                if (use_progress) ui_progress_end(&tree_prog);
                return FAT_ERROR_INVALID_PATH;
            }
            size_t prev_len = strlen(tree_path);
            if (!join_child_path(tree_path, tree_subdir_name, tree_child_path)) {
                if (use_progress) ui_progress_end(&tree_prog);
                return FAT_ERROR_INVALID_PATH;
            }
            tree_parent_len[depth + 1] = prev_len;
            strcpy(tree_path, tree_child_path);
            depth++;
        } else {
            err = fat_Delete(&ctx->fat, tree_path);
            if (err != FAT_SUCCESS) {
                if (use_progress) ui_progress_end(&tree_prog);
                return err;
            }
            done++;
            if (out_deleted != NULL) out_deleted->dirs++;
            if (use_progress) {
                const char *dname = strrchr(tree_path, '/');
                dname = (dname != NULL && dname[1] != '\0') ? (dname + 1) : tree_path;
                bool keep_going = ui_progress_update(&tree_prog, done, dname);
                if (!keep_going && depth > 0) {
                    if (out_cancelled != NULL) *out_cancelled = true;
                    ui_progress_end(&tree_prog);
                    return FAT_SUCCESS;
                }
            }
            if (depth > 0) {
                tree_path[tree_parent_len[depth]] = '\0';
            }
            depth--;
        }
    }

    if (use_progress) {
        ui_progress_end(&tree_prog);
    }

    return FAT_SUCCESS;
}