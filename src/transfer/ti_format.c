#include "ti_format.h"
#include <string.h>
#include <ti/vars.h>

static const uint8_t TI_SIGNATURE[11] = {
    '*', '*', 'T', 'I', '8', '3', 'F', '*', 0x1A, 0x0A, 0x00
};

static uint16_t read_u16_le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static void write_u16_le(uint8_t *p, uint16_t val) {
    p[0] = (uint8_t)(val & 0xFFU);
    p[1] = (uint8_t)((val >> 8) & 0xFFU);
}

static bool type_has_size_prefix(uint8_t var_type) {
    /* Only scalar Real and Complex lack the 2-byte variable size prefix */
    return (var_type != OS_TYPE_REAL && var_type != OS_TYPE_CPLX);
}

size_t ti_format_header_size_for_type(uint8_t var_type) {
    return type_has_size_prefix(var_type) ? TI_FULL_HEADER_SIZE : TI_BASE_HEADER_SIZE;
}

const char *ti_format_extension_for_type(uint8_t var_type) {
    switch (var_type) {
        case OS_TYPE_PRGM:
        case OS_TYPE_PROT_PRGM: return "8XP";
        case OS_TYPE_APPVAR:    return "8XV";
        case OS_TYPE_REAL:      return "8XN";
        case OS_TYPE_CPLX:      return "8XC";
        case OS_TYPE_REAL_LIST:
        case OS_TYPE_CPLX_LIST: return "8XL";
        case OS_TYPE_MATRIX:    return "8XM";
        case OS_TYPE_STR:       return "8XS";
        case OS_TYPE_EQU:       return "8XY";
        case OS_TYPE_PIC:       return "8XI";
        case OS_TYPE_GDB:       return "8XD";
        default:                return "8X0";
    }
}

void ti_format_build_usb_filename(const char *display_name, uint8_t var_type, char out_name[13]) {
    size_t out_idx = 0;

    for (size_t i = 0; i < 8 && display_name[i] != '\0'; i++) {
        uint8_t c = (uint8_t)display_name[i];
        if (c == 0x5B) {
            out_name[out_idx++] = 'T';
        } else if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            out_name[out_idx++] = (char)c;
        } else if (c >= 'a' && c <= 'z') {
            out_name[out_idx++] = (char)(c - 32);
        } else {
            out_name[out_idx++] = '_';
        }
    }

    if (out_idx == 0) {
        strcpy(out_name, "VAR");
        out_idx = 3;
    }

    out_name[out_idx++] = '.';
    const char *ext = ti_format_extension_for_type(var_type);
    memcpy(&out_name[out_idx], ext, 3);
    out_name[out_idx + 3] = '\0';
}

size_t ti_format_write_header(
    uint8_t out_hdr[TI_FULL_HEADER_SIZE],
    const char *raw_name,
    uint8_t var_type,
    uint16_t payload_size,
    bool archived,
    uint16_t *out_crc
) {
    memset(out_hdr, 0, TI_FULL_HEADER_SIZE);

    bool has_prefix = type_has_size_prefix(var_type);
    uint16_t var_data_len = has_prefix ? (uint16_t)(payload_size + TI_VAR_PREFIX_SIZE) : payload_size;
    size_t hdr_size = has_prefix ? TI_FULL_HEADER_SIZE : TI_BASE_HEADER_SIZE;

    /* Bytes 0..10: "**TI83F*" + 0x1A 0x0A 0x00 */
    memcpy(out_hdr, TI_SIGNATURE, sizeof(TI_SIGNATURE));

    /* Bytes 11..52: 42-byte comment */
    const char *comment = "TI-84 Plus CE File Manager";
    memcpy(&out_hdr[11], comment, strlen(comment));

    /* Bytes 53..54: Data section byte length (17-byte entry header + var_data_len) */
    write_u16_le(&out_hdr[53], (uint16_t)(17U + var_data_len));

    /* Bytes 55..56: Variable entry header length (0x000D = 13 bytes following) */
    write_u16_le(&out_hdr[55], 0x000DU);

    /* Bytes 57..58: Total variable data length (includes 2-byte size word) */
    write_u16_le(&out_hdr[57], var_data_len);

    /* Byte 59: Variable type */
    out_hdr[59] = var_type;

    /* Bytes 60..67: 8-byte null-padded variable name */
    for (size_t i = 0; i < 8 && raw_name[i] != '\0'; i++) {
        out_hdr[60 + i] = (uint8_t)raw_name[i];
    }

    /* Byte 68: Version (0x00) */
    out_hdr[68] = 0x00;

    /* Byte 69: Flag (0x80 = archived, 0x00 = RAM) */
    out_hdr[69] = archived ? 0x80 : 0x00;

    /* Bytes 70..71: Variable data length repeated */
    write_u16_le(&out_hdr[70], var_data_len);

    /* Bytes 72..73: TI-OS 2-byte variable size prefix */
    if (has_prefix) {
        write_u16_le(&out_hdr[72], payload_size);
    }

    if (out_crc != NULL) {
        *out_crc = ti_format_checksum_update(0, &out_hdr[TI_DATA_HDR_OFFSET], hdr_size - TI_DATA_HDR_OFFSET);
    }

    return hdr_size;
}

uint16_t ti_format_checksum_update(uint16_t crc, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        crc = (uint16_t)(crc + data[i]);
    }
    return crc;
}

static void derive_appvar_name(const char *usb_filename, char out_name[9]) {
    memset(out_name, 0, 9);
    size_t len = 0;

    for (size_t i = 0; usb_filename[i] != '\0' && usb_filename[i] != '.' && len < 8; i++) {
        uint8_t c = (uint8_t)usb_filename[i];
        if (c >= 'a' && c <= 'z') {
            c -= 32;
        }
        if ((c >= 'A' && c <= 'Z') || c == 0x5B || (len > 0 && c >= '0' && c <= '9')) {
            out_name[len++] = (char)c;
        } else if (len == 0 && c >= '0' && c <= '9') {
            out_name[len++] = 'V';
            if (len < 8) {
                out_name[len++] = (char)c;
            }
        }
    }

    if (len == 0) {
        strcpy(out_name, "USBFILE");
    }
}

bool ti_format_inspect_usb_file(
    const uint8_t *first_block,
    size_t valid_bytes,
    uint32_t total_file_size,
    const char *usb_filename,
    ti_file_meta_t *meta
) {
    memset(meta, 0, sizeof(*meta));

    if (valid_bytes >= 70U &&
        total_file_size >= 72U &&
        memcmp(first_block, TI_SIGNATURE, sizeof(TI_SIGNATURE)) == 0) {

        uint16_t entry_hdr_len = read_u16_le(&first_block[55]);
        uint16_t var_data_len  = read_u16_le(&first_block[57]);
        uint8_t  var_type      = first_block[59];
        bool     has_prefix    = type_has_size_prefix(var_type);

        if (entry_hdr_len == 0x000D || entry_hdr_len == 0x000B) {
            size_t base_hdr    = (entry_hdr_len == 0x000D) ? TI_BASE_HEADER_SIZE : 70U;
            size_t data_offset = has_prefix ? (base_hdr + TI_VAR_PREFIX_SIZE) : base_hdr;

            if (valid_bytes >= data_offset &&
                (!has_prefix || var_data_len >= TI_VAR_PREFIX_SIZE) &&
                (uint32_t)var_data_len + base_hdr + TI_FILE_CHECKSUM_SIZE <= total_file_size) {

                uint16_t payload_size = has_prefix
                    ? (uint16_t)(var_data_len - TI_VAR_PREFIX_SIZE)
                    : var_data_len;

                meta->is_ti_file   = true;
                meta->var_type     = var_type;
                meta->payload_size = payload_size;
                meta->data_offset  = data_offset;
                meta->archived     = (entry_hdr_len == 0x000D) && ((first_block[69] & 0x80) != 0);

                memcpy(meta->var_name, &first_block[60], 8);
                meta->var_name[8] = '\0';
                /* Strip trailing space-padding if written by third-party PC tools */
                for (int i = 7; i >= 0; i--) {
                    if (meta->var_name[i] == ' ' || meta->var_name[i] == '\0') {
                        meta->var_name[i] = '\0';
                    } else {
                        break;
                    }
                }
                if (meta->var_name[0] == '\0') {
                    derive_appvar_name(usb_filename, meta->var_name);
                }
                return true;
            }
        }
    }

    /* Raw binary/text file -> wrap as AppVar (max 65,535 bytes) */
    if (total_file_size == 0 || total_file_size > 65535UL) {
        return false;
    }

    meta->is_ti_file   = false;
    meta->var_type     = OS_TYPE_APPVAR;
    meta->payload_size = (uint16_t)total_file_size;
    meta->data_offset  = 0;
    meta->archived     = false;
    derive_appvar_name(usb_filename, meta->var_name);
    return true;
}