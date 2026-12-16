#ifndef TI_FORMAT_H
#define TI_FORMAT_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TI_BASE_HEADER_SIZE    72U
#define TI_VAR_PREFIX_SIZE      2U
#define TI_FULL_HEADER_SIZE    (TI_BASE_HEADER_SIZE + TI_VAR_PREFIX_SIZE) /* 74 bytes */
#define TI_FILE_CHECKSUM_SIZE   2U
#define TI_FILE_MIN_OVERHEAD   (TI_BASE_HEADER_SIZE + TI_FILE_CHECKSUM_SIZE)
#define TI_DATA_HDR_OFFSET     55U

typedef struct {
    bool     is_ti_file;       /* True if valid **TI83F* container; false = raw file */
    char     var_name[9];      /* 1..8 char TI-OS variable name */
    uint8_t  var_type;         /* OS_TYPE_PRGM, OS_TYPE_APPVAR, etc. */
    uint16_t payload_size;     /* Exact fileioc ti_Read/ti_Write byte count */
    size_t   data_offset;      /* Byte offset in file where payload starts (74, 72, or 0) */
    bool     archived;         /* Archive flag from .8x* header (0x80) */
} ti_file_meta_t;

const char *ti_format_extension_for_type(uint8_t var_type);

void ti_format_build_usb_filename(const char *display_name, uint8_t var_type, char out_name[13]);

/**
 * Returns 74 for size-prefixed types (PRGM, APPVAR, STR, LIST, MATRIX, etc.)
 * and 72 for fixed-size scalar types (REAL, CPLX).
 */
size_t ti_format_header_size_for_type(uint8_t var_type);

/**
 * Serializes the 72- or 74-byte TI-83F/CE header into `out_hdr` (must be >= 74 bytes),
 * writes the initial checksum (covering bytes 55..hdr_size-1) to `*out_crc`,
 * and returns the exact header size in bytes.
 */
size_t ti_format_write_header(
    uint8_t out_hdr[TI_FULL_HEADER_SIZE],
    const char *raw_name,
    uint8_t var_type,
    uint16_t payload_size,
    bool archived,
    uint16_t *out_crc
);

uint16_t ti_format_checksum_update(uint16_t crc, const uint8_t *data, size_t len);

bool ti_format_inspect_usb_file(
    const uint8_t *first_block,
    size_t valid_bytes,
    uint32_t total_file_size,
    const char *usb_filename,
    ti_file_meta_t *meta
);

#ifdef __cplusplus
}
#endif

#endif /* TI_FORMAT_H */