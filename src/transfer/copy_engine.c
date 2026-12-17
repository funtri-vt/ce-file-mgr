#include "copy_engine.h"
#include "ti_format.h"
#include "../ui/ui_progress.h"
#include <string.h>
#include <fileioc.h>
#include <ti/vars.h>

#define CHUNK_BLOCKS     8U
#define IO_CHUNK_BYTES   (FAT_BLOCK_SIZE * CHUNK_BLOCKS) /* 4096 bytes */

/* Placed in .bss to keep the 4 KiB hardware stack clean */
static uint8_t io_buf[IO_CHUNK_BYTES];
static char    full_path_buf[USB_MAX_PATH_LEN];
static char    last_err_detail[42];

static void set_err_detail(const char *prefix, int code) {
    memset(last_err_detail, 0, sizeof(last_err_detail));
    strncpy(last_err_detail, prefix, sizeof(last_err_detail) - 1);

    if (code >= 0) {
        size_t len = strlen(last_err_detail);
        if (len + 4 < sizeof(last_err_detail)) {
            last_err_detail[len++] = ' ';
            last_err_detail[len++] = '(';
            char rev[8];
            size_t r = 0;
            unsigned int v = (unsigned int)code;
            do {
                rev[r++] = (char)('0' + (v % 10U));
                v /= 10U;
            } while (v > 0U && r < sizeof(rev));
            while (r > 0 && len + 2 < sizeof(last_err_detail)) {
                last_err_detail[len++] = rev[--r];
            }
            last_err_detail[len++] = ')';
            last_err_detail[len] = '\0';
        }
    }
}

static void build_usb_full_path(const char *cwd, const char *filename, char out[USB_MAX_PATH_LEN]) {
    size_t cwd_len = strlen(cwd);
    if (cwd_len == 1 && cwd[0] == '/') {
        out[0] = '/';
        strncpy(&out[1], filename, USB_MAX_PATH_LEN - 2);
        out[USB_MAX_PATH_LEN - 1] = '\0';
    } else {
        strncpy(out, cwd, USB_MAX_PATH_LEN - 1);
        out[USB_MAX_PATH_LEN - 1] = '\0';
        size_t cur = strlen(out);
        if (cur + 1 < USB_MAX_PATH_LEN) {
            out[cur++] = '/';
            strncpy(&out[cur], filename, USB_MAX_PATH_LEN - cur - 1);
            out[USB_MAX_PATH_LEN - 1] = '\0';
        }
    }
}

const char *copy_engine_strerror(copy_result_t err) {
    if (err != COPY_OK && last_err_detail[0] != '\0') {
        return last_err_detail;
    }
    switch (err) {
        case COPY_OK:                  return "Transfer complete";
        case COPY_ERR_CANCELLED:       return "Transfer cancelled";
        case COPY_ERR_USB_NOT_MOUNTED: return "USB not mounted";
        case COPY_ERR_FILE_TOO_LARGE:  return "Exceeds 64 KB limit";
        case COPY_ERR_NO_RAM:          return "Not enough free RAM";
        case COPY_ERR_CHECKSUM:        return "Bad .8x* checksum";
        case COPY_ERR_READ_FAILED:     return "Read error";
        case COPY_ERR_WRITE_FAILED:    return "Write error";
        default:                       return "Transfer error";
    }
}

bool copy_calc_target_exists(usb_vfs_ctx_t *usb, const calc_entry_t *entry) {
    if (!usb->fat_mounted) {
        return false;
    }
    char usb_name[13];
    ti_format_build_usb_filename(entry->display_name, entry->type, usb_name);
    build_usb_full_path(usb->cwd, usb_name, full_path_buf);

    fat_file_t probe;
    if (fat_OpenFile(&usb->fat, full_path_buf, 0, &probe) == FAT_SUCCESS) {
        fat_CloseFile(&probe);
        return true;
    }
    return false;
}

bool copy_usb_target_exists(usb_vfs_ctx_t *usb, const usb_entry_t *usb_entry) {
    if (!usb->fat_mounted) {
        return false;
    }
    build_usb_full_path(usb->cwd, usb_entry->name, full_path_buf);

    fat_file_t file;
    if (fat_OpenFile(&usb->fat, full_path_buf, 0, &file) != FAT_SUCCESS) {
        return false;
    }

    uint32_t file_size = fat_GetFileSize(&file);
    uint24_t blocks_read = fat_ReadFile(&file, 1, io_buf);
    fat_CloseFile(&file);

    if (blocks_read != 1) {
        return false;
    }

    size_t valid = (file_size < FAT_BLOCK_SIZE) ? (size_t)file_size : FAT_BLOCK_SIZE;
    ti_file_meta_t meta;
    if (!ti_format_inspect_usb_file(io_buf, valid, file_size, usb_entry->name, &meta)) {
        return false;
    }

    uint8_t slot = ti_OpenVar(meta.var_name, "r", meta.var_type);
    if (slot) {
        ti_Close(slot);
        return true;
    }
    return false;
}

copy_result_t copy_calc_to_usb(usb_vfs_ctx_t *usb, const calc_entry_t *entry, bool move_mode) {
    last_err_detail[0] = '\0';

    if (!usb->fat_mounted) {
        set_err_detail("USB not mounted", -1);
        return COPY_ERR_USB_NOT_MOUNTED;
    }

    uint8_t slot = ti_OpenVar(entry->raw_name, "r", entry->type);
    if (!slot) {
        set_err_detail("Calc ti_OpenVar failed", -1);
        return COPY_ERR_READ_FAILED;
    }

    uint16_t payload_size = ti_GetSize(slot);
    uint16_t crc = 0;
    size_t hdr_size = ti_format_write_header(
        io_buf,
        entry->raw_name,
        entry->type,
        payload_size,
        entry->archived,
        &crc
    );
    uint32_t total_file_size = (uint32_t)hdr_size + (uint32_t)payload_size + TI_FILE_CHECKSUM_SIZE;

    char usb_name[13];
    ti_format_build_usb_filename(entry->display_name, entry->type, usb_name);
    build_usb_full_path(usb->cwd, usb_name, full_path_buf);

    fat_Delete(&usb->fat, full_path_buf);

    fat_error_t ferr = fat_Create(&usb->fat, usb->cwd, usb_name, 0);
    if (ferr != FAT_SUCCESS) {
        ti_Close(slot);
        set_err_detail("USB fat_Create err", (int)ferr);
        return COPY_ERR_WRITE_FAILED;
    }

    fat_file_t dst;
    ferr = fat_OpenFile(&usb->fat, full_path_buf, 0, &dst);
    if (ferr != FAT_SUCCESS) {
        ti_Close(slot);
        set_err_detail("USB fat_OpenFile err", (int)ferr);
        return COPY_ERR_WRITE_FAILED;
    }

    ferr = fat_SetFileSize(&dst, total_file_size);
    if (ferr != FAT_SUCCESS) {
        fat_CloseFile(&dst);
        fat_Delete(&usb->fat, full_path_buf);
        ti_Close(slot);
        set_err_detail("USB SetFileSize err", (int)ferr);
        return COPY_ERR_WRITE_FAILED;
    }

    ui_progress_t prog;
    ui_progress_begin(&prog, move_mode ? "Moving to USB..." : "Copying to USB...", usb_name, total_file_size, true);

    size_t buf_fill = hdr_size;
    uint32_t bytes_written = 0;
    uint16_t payload_rem = payload_size;
    uint8_t footer_rem = TI_FILE_CHECKSUM_SIZE;
    uint8_t footer_bytes[2] = {0, 0};
    copy_result_t status = COPY_OK;

    if (payload_rem == 0) {
        footer_bytes[0] = (uint8_t)(crc & 0xFFU);
        footer_bytes[1] = (uint8_t)((crc >> 8) & 0xFFU);
    }

    while (bytes_written < total_file_size) {
        if (payload_rem > 0 && buf_fill < IO_CHUNK_BYTES) {
            size_t space = IO_CHUNK_BYTES - buf_fill;
            size_t to_read = (payload_rem < space) ? payload_rem : space;
            size_t got = ti_Read(&io_buf[buf_fill], 1, to_read, slot);
            if (got != to_read) {
                set_err_detail("Calc ti_Read failed", -1);
                status = COPY_ERR_READ_FAILED;
                break;
            }
            crc = ti_format_checksum_update(crc, &io_buf[buf_fill], got);
            buf_fill += got;
            payload_rem = (uint16_t)(payload_rem - got);

            if (payload_rem == 0) {
                footer_bytes[0] = (uint8_t)(crc & 0xFFU);
                footer_bytes[1] = (uint8_t)((crc >> 8) & 0xFFU);
            }
        }

        if (payload_rem == 0 && footer_rem > 0 && buf_fill < IO_CHUNK_BYTES) {
            size_t space = IO_CHUNK_BYTES - buf_fill;
            size_t copy_f = (footer_rem < space) ? footer_rem : space;
            size_t offset = TI_FILE_CHECKSUM_SIZE - footer_rem;
            memcpy(&io_buf[buf_fill], &footer_bytes[offset], copy_f);
            buf_fill += copy_f;
            footer_rem = (uint8_t)(footer_rem - copy_f);
        }

        size_t rem_to_write = total_file_size - bytes_written;
        size_t valid_in_chunk = (buf_fill < rem_to_write) ? buf_fill : rem_to_write;
        uint24_t blocks = (uint24_t)((valid_in_chunk + FAT_BLOCK_SIZE - 1U) / FAT_BLOCK_SIZE);
        size_t padded_bytes = (size_t)blocks * FAT_BLOCK_SIZE;

        if (padded_bytes > valid_in_chunk) {
            memset(&io_buf[valid_in_chunk], 0, padded_bytes - valid_in_chunk);
        }

        if (fat_WriteFile(&dst, blocks, io_buf) != blocks) {
            set_err_detail("USB fat_WriteFile failed", -1);
            status = COPY_ERR_WRITE_FAILED;
            break;
        }

        bytes_written += (uint32_t)valid_in_chunk;
        buf_fill = 0;

        if (!ui_progress_update(&prog, bytes_written, NULL)) {
            set_err_detail("Transfer cancelled", -1);
            status = COPY_ERR_CANCELLED;
            break;
        }
    }

    ui_progress_end(&prog);
    fat_CloseFile(&dst);
    ti_Close(slot);

    if (status != COPY_OK) {
        fat_Delete(&usb->fat, full_path_buf);
        return status;
    }

    if (move_mode) {
        ti_DeleteVar(entry->raw_name, entry->type);
    }

    return COPY_OK;
}

copy_result_t copy_usb_to_calc(usb_vfs_ctx_t *usb, const usb_entry_t *usb_entry, bool move_mode) {
    last_err_detail[0] = '\0';

    if (!usb->fat_mounted) {
        set_err_detail("USB not mounted", -1);
        return COPY_ERR_USB_NOT_MOUNTED;
    }

    build_usb_full_path(usb->cwd, usb_entry->name, full_path_buf);

    fat_file_t src;
    fat_error_t ferr = fat_OpenFile(&usb->fat, full_path_buf, 0, &src);
    if (ferr != FAT_SUCCESS) {
        set_err_detail("USB OpenFile err", (int)ferr);
        return COPY_ERR_READ_FAILED;
    }

    uint32_t file_size = fat_GetFileSize(&src);
    if (file_size == 0) {
        fat_CloseFile(&src);
        set_err_detail("Empty 0-byte USB file", -1);
        return COPY_ERR_READ_FAILED;
    }

    uint24_t blocks_read = fat_ReadFile(&src, 1, io_buf);
    if (blocks_read != 1) {
        fat_CloseFile(&src);
        set_err_detail("USB ReadFile blk0 err", (int)blocks_read);
        return COPY_ERR_READ_FAILED;
    }

    size_t first_valid = (file_size < FAT_BLOCK_SIZE) ? (size_t)file_size : FAT_BLOCK_SIZE;
    ti_file_meta_t meta;
    if (!ti_format_inspect_usb_file(io_buf, first_valid, file_size, usb_entry->name, &meta)) {
        fat_CloseFile(&src);
        set_err_detail("Unsupported/over-64K file", -1);
        return COPY_ERR_FILE_TOO_LARGE;
    }

    size_t free_ram = os_MemChk(NULL);
    if (free_ram < ((size_t)meta.payload_size + 256U)) {
        fat_CloseFile(&src);
        set_err_detail("Low RAM: need", (int)(meta.payload_size + 256U));
        return COPY_ERR_NO_RAM;
    }

    uint8_t slot = ti_OpenVar(meta.var_name, "w", meta.var_type);
    if (!slot) {
        fat_CloseFile(&src);
        set_err_detail("Calc OpenVar failed", (int)meta.var_type);
        return COPY_ERR_WRITE_FAILED;
    }

    ui_progress_t prog;
    ui_progress_begin(&prog, move_mode ? "Moving to Calc..." : "Copying to Calc...", meta.var_name, meta.payload_size, true);

    uint16_t calc_crc = 0;
    if (meta.is_ti_file && meta.data_offset > TI_DATA_HDR_OFFSET) {
        calc_crc = ti_format_checksum_update(0, &io_buf[TI_DATA_HDR_OFFSET], meta.data_offset - TI_DATA_HDR_OFFSET);
    }

    size_t start_offset = meta.data_offset;
    size_t avail_in_first = (first_valid > start_offset) ? (first_valid - start_offset) : 0U;
    uint16_t payload_rem = meta.payload_size;
    uint32_t bytes_copied = 0;
    copy_result_t status = COPY_OK;

    if (avail_in_first > 0 && payload_rem > 0) {
        size_t to_write = (payload_rem < avail_in_first) ? payload_rem : avail_in_first;
        if (ti_Write(&io_buf[start_offset], 1, to_write, slot) != to_write) {
            set_err_detail("Calc ti_Write failed", -1);
            status = COPY_ERR_WRITE_FAILED;
        } else {
            calc_crc = ti_format_checksum_update(calc_crc, &io_buf[start_offset], to_write);
            payload_rem = (uint16_t)(payload_rem - to_write);
            bytes_copied += (uint32_t)to_write;
            if (!ui_progress_update(&prog, bytes_copied, NULL)) {
                set_err_detail("Transfer cancelled", -1);
                status = COPY_ERR_CANCELLED;
            }
        }
    }

    uint32_t file_pos = (uint32_t)first_valid;
    while (status == COPY_OK && payload_rem > 0) {
        uint32_t rem_file = file_size - file_pos;
        if (rem_file == 0) {
            set_err_detail("Unexpected USB EOF", -1);
            status = COPY_ERR_READ_FAILED;
            break;
        }

        uint32_t chunk_bytes = (rem_file < IO_CHUNK_BYTES) ? rem_file : IO_CHUNK_BYTES;
        uint24_t blocks = (uint24_t)((chunk_bytes + FAT_BLOCK_SIZE - 1U) / FAT_BLOCK_SIZE);

        if (fat_ReadFile(&src, blocks, io_buf) != blocks) {
            set_err_detail("USB chunk ReadFile err", -1);
            status = COPY_ERR_READ_FAILED;
            break;
        }

        size_t to_write = (payload_rem < chunk_bytes) ? payload_rem : (size_t)chunk_bytes;
        if (ti_Write(io_buf, 1, to_write, slot) != to_write) {
            set_err_detail("Calc chunk ti_Write err", -1);
            status = COPY_ERR_WRITE_FAILED;
            break;
        }

        calc_crc = ti_format_checksum_update(calc_crc, io_buf, to_write);
        payload_rem = (uint16_t)(payload_rem - to_write);
        bytes_copied += (uint32_t)to_write;
        file_pos += chunk_bytes;

        if (!ui_progress_update(&prog, bytes_copied, NULL)) {
            set_err_detail("Transfer cancelled", -1);
            status = COPY_ERR_CANCELLED;
            break;
        }
    }

    ui_progress_end(&prog);
    fat_CloseFile(&src);

    if (status != COPY_OK) {
        ti_Close(slot);
        ti_DeleteVar(meta.var_name, meta.var_type);
        return status;
    }

    if (meta.archived) {
        ti_SetArchiveStatus(true, slot);
    }
    ti_Close(slot);

    if (move_mode) {
        fat_Delete(&usb->fat, full_path_buf);
    }

    return COPY_OK;
}

/* -------------------------------------------------------------------------
 * Same-USB File Copy & Move Engine (files only, .bss state for 4 KiB stack)
 * ------------------------------------------------------------------------- */

static char            dst_path_buf[USB_MAX_PATH_LEN];
static char            dst_existing_name[13];
static fat_file_t      usb_src_file;
static fat_file_t      usb_dst_file;
static fat_dir_t       probe_dir;
static fat_dir_entry_t probe_raw;
static ui_progress_t   usb_copy_prog;

/*
 * TODO: CEdev v15.0 (and master) bug in fatdrvce's fat_Delete():
 * On the success path after util_dealloc_cluster_chain, fat_Delete forgets to
 * load FAT_SUCCESS (0) into HL before returning, leaving -1 (0xFFFFFF) in HL.
 * Existing calls in copy_calc_to_usb/copy_usb_to_calc ignore the return value;
 * remove this wrapper once the toolchain patches fat_Delete().
 */
static fat_error_t fat_delete_compat(fat_t *fat, const char *path) {
    fat_error_t err = fat_Delete(fat, path);
    if ((int)err == -1) {
        return FAT_SUCCESS;
    }
    return err;
}

static bool ci_equals_local(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a++;
        char cb = *b++;
        if (ca >= 'a' && ca <= 'z') ca = (char)(ca - 32);
        if (cb >= 'a' && cb <= 'z') cb = (char)(cb - 32);
        if (ca != cb) return false;
    }
    return (*a == '\0' && *b == '\0');
}

static bool try_build_usb_full_path(const char *dir, const char *filename, char out[USB_MAX_PATH_LEN]) {
    size_t dlen = strlen(dir);
    size_t nlen = strlen(filename);
    bool at_root = (dlen == 1 && dir[0] == '/');
    if (dlen + (at_root ? 0U : 1U) + nlen >= USB_MAX_PATH_LEN) {
        return false;
    }
    memcpy(out, dir, dlen);
    size_t pos = dlen;
    if (!at_root) {
        out[pos++] = '/';
    }
    memcpy(&out[pos], filename, nlen + 1U);
    return true;
}

static bool probe_dir_entry(
    usb_vfs_ctx_t *usb,
    const char *dir_path,
    const char *target_name,
    bool *out_is_dir,
    char out_actual_name[13]
) {
    if (out_is_dir != NULL) {
        *out_is_dir = false;
    }
    if (out_actual_name != NULL) {
        out_actual_name[0] = '\0';
    }
    if (fat_OpenDir(&usb->fat, dir_path, &probe_dir) != FAT_SUCCESS) {
        return false;
    }

    bool found = false;
    while (fat_ReadDir(&probe_dir, &probe_raw) == FAT_SUCCESS) {
        if (probe_raw.name[0] == '\0') {
            break;
        }
        if ((probe_raw.attrib & FAT_VOLLABEL) ||
            strcmp(probe_raw.name, ".") == 0 ||
            strcmp(probe_raw.name, "..") == 0) {
            continue;
        }
        if (ci_equals_local(probe_raw.name, target_name)) {
            found = true;
            if (out_is_dir != NULL) {
                *out_is_dir = ((probe_raw.attrib & FAT_DIR) != 0);
            }
            if (out_actual_name != NULL) {
                strncpy(out_actual_name, probe_raw.name, 12);
                out_actual_name[12] = '\0';
            }
            break;
        }
    }

    fat_CloseDir(&probe_dir);
    return found;
}

bool copy_usb_dst_exists(
    usb_vfs_ctx_t *usb,
    const char *dst_dir,
    const char *filename,
    bool *out_is_dir
) {
    if (usb == NULL || dst_dir == NULL || filename == NULL || !usb->fat_mounted) {
        if (out_is_dir != NULL) *out_is_dir = false;
        return false;
    }
    return probe_dir_entry(usb, dst_dir, filename, out_is_dir, NULL);
}

copy_result_t copy_usb_to_usb_dir(
    usb_vfs_ctx_t *usb,
    const usb_entry_t *usb_entry,
    const char *dst_dir,
    bool move_mode
) {
    last_err_detail[0] = '\0';

    if (usb == NULL || usb_entry == NULL || dst_dir == NULL || !usb->fat_mounted) {
        set_err_detail("USB not mounted", -1);
        return COPY_ERR_USB_NOT_MOUNTED;
    }
    if (usb_entry->is_dir || usb_entry->is_parent) {
        set_err_detail("Folders skipped", -1);
        return COPY_ERR_READ_FAILED;
    }
    if (ci_equals_local(usb->cwd, dst_dir)) {
        set_err_detail("Already in folder", -1);
        return COPY_ERR_WRITE_FAILED;
    }
    if (!try_build_usb_full_path(usb->cwd, usb_entry->name, full_path_buf)) {
        set_err_detail("Src path too long", -1);
        return COPY_ERR_READ_FAILED;
    }
    if (!try_build_usb_full_path(dst_dir, usb_entry->name, dst_path_buf)) {
        set_err_detail("Dst path too long", -1);
        return COPY_ERR_WRITE_FAILED;
    }

    bool dst_is_dir = false;
    if (probe_dir_entry(usb, dst_dir, usb_entry->name, &dst_is_dir, dst_existing_name)) {
        if (dst_is_dir) {
            set_err_detail("Target is a folder", -1);
            return COPY_ERR_WRITE_FAILED;
        }
        if (!try_build_usb_full_path(dst_dir, dst_existing_name, dst_path_buf)) {
            set_err_detail("Dst path too long", -1);
            return COPY_ERR_WRITE_FAILED;
        }
        fat_error_t derr = fat_delete_compat(&usb->fat, dst_path_buf);
        if (derr != FAT_SUCCESS) {
            set_err_detail("Dst delete err", (int)derr);
            return COPY_ERR_WRITE_FAILED;
        }
        try_build_usb_full_path(dst_dir, usb_entry->name, dst_path_buf);
    }

    fat_error_t ferr = fat_OpenFile(&usb->fat, full_path_buf, 0, &usb_src_file);
    if (ferr != FAT_SUCCESS) {
        set_err_detail("Src OpenFile err", (int)ferr);
        return COPY_ERR_READ_FAILED;
    }

    uint32_t file_size = fat_GetFileSize(&usb_src_file);

    ferr = fat_Create(&usb->fat, dst_dir, usb_entry->name, 0);
    if (ferr != FAT_SUCCESS) {
        fat_CloseFile(&usb_src_file);
        set_err_detail("Dst fat_Create err", (int)ferr);
        return COPY_ERR_WRITE_FAILED;
    }

    ferr = fat_OpenFile(&usb->fat, dst_path_buf, 0, &usb_dst_file);
    if (ferr != FAT_SUCCESS) {
        fat_CloseFile(&usb_src_file);
        fat_delete_compat(&usb->fat, dst_path_buf);
        set_err_detail("Dst OpenFile err", (int)ferr);
        return COPY_ERR_WRITE_FAILED;
    }

    if (file_size > 0) {
        ferr = fat_SetFileSize(&usb_dst_file, file_size);
        if (ferr != FAT_SUCCESS) {
            fat_CloseFile(&usb_dst_file);
            fat_CloseFile(&usb_src_file);
            fat_delete_compat(&usb->fat, dst_path_buf);
            set_err_detail("Dst SetFileSize err", (int)ferr);
            return COPY_ERR_WRITE_FAILED;
        }
    }

    uint32_t bytes_done = 0;
    copy_result_t status = COPY_OK;

    if (file_size > 0) {
        ui_progress_begin(
            &usb_copy_prog,
            move_mode ? "Moving on USB..." : "Copying on USB...",
            usb_entry->name,
            file_size,
            true
        );
    }

    while (bytes_done < file_size) {
        uint32_t rem = file_size - bytes_done;
        uint32_t chunk_bytes = (rem < IO_CHUNK_BYTES) ? rem : IO_CHUNK_BYTES;
        uint24_t blocks = (uint24_t)((chunk_bytes + FAT_BLOCK_SIZE - 1U) / FAT_BLOCK_SIZE);
        size_t padded_bytes = (size_t)blocks * FAT_BLOCK_SIZE;

        if (fat_ReadFile(&usb_src_file, blocks, io_buf) != blocks) {
            set_err_detail("Src ReadFile err", -1);
            status = COPY_ERR_READ_FAILED;
            break;
        }

        if (padded_bytes > chunk_bytes) {
            memset(&io_buf[chunk_bytes], 0, padded_bytes - chunk_bytes);
        }

        if (fat_WriteFile(&usb_dst_file, blocks, io_buf) != blocks) {
            set_err_detail("Dst WriteFile err", -1);
            status = COPY_ERR_WRITE_FAILED;
            break;
        }

        bytes_done += chunk_bytes;

        if (!ui_progress_update(&usb_copy_prog, bytes_done, NULL)) {
            set_err_detail("Transfer cancelled", -1);
            status = COPY_ERR_CANCELLED;
            break;
        }
    }

    if (file_size > 0) {
        ui_progress_end(&usb_copy_prog);
    }

    fat_CloseFile(&usb_dst_file);
    fat_CloseFile(&usb_src_file);

    if (status != COPY_OK || bytes_done != file_size) {
        fat_delete_compat(&usb->fat, dst_path_buf);
        if (status == COPY_OK) {
            set_err_detail("Size verify failed", -1);
            return COPY_ERR_WRITE_FAILED;
        }
        return status;
    }

    if (move_mode) {
        ferr = fat_delete_compat(&usb->fat, full_path_buf);
        if (ferr != FAT_SUCCESS) {
            set_err_detail("Src delete err", (int)ferr);
            return COPY_ERR_WRITE_FAILED;
        }
    }

    return COPY_OK;
}