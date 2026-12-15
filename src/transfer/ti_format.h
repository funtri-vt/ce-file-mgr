#ifndef TI_FORMAT_H
#define TI_FORMAT_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TI_FILE_HEADER_SIZE   72U
#define TI_FILE_CHECKSUM_SIZE  2U
#define TI_FILE_OVERHEAD      (TI_FILE_HEADER_SIZE + TI_FILE_CHECKSUM_SIZE)
#define TI_DATA_HDR_OFFSET    55U

typedef struct {
    bool     is_ti_file;       /* True if valid **TI83F* container; false = raw file */
    char     var_name[9];      /* 1..8 char TI-OS variable name */
    uint8_t  var_type;         /* OS_TYPE_PRGM, OS_TYPE_APPVAR, etc. */
    uint16_t payload_size;     /* Exact on-calc variable payload size */
    bool     archived;         /* Archive flag from .8x* header (0x80) */
} ti_file_meta_t;

/**
 * Returns the standard 3-letter extension (without dot) for a TI-OS variable type.
 */
const char *ti_format_extension_for_type(uint8_t var_type);

/**
 * Builds a FAT 8.3 filename (e.g., "MYPRGM.8XP") from a calculator variable.
 * Replaces TI-OS theta (0x5B) with 'T' so the filename is legal on FAT32.
 */
void ti_format_build_usb_filename(const char *display_name, uint8_t var_type, char out_name[13]);

/**
 * Serializes a 72-byte TI-83F/CE file header into `out_hdr` and returns the
 * initial 16-bit checksum covering bytes 55..71.
 */
uint16_t ti_format_write_header(
    uint8_t out_hdr[TI_FILE_HEADER_SIZE],
    const char *raw_name,
    uint8_t var_type,
    uint16_t payload_size,
    bool archived
);

/**
 * Updates a running 16-bit TI file checksum over `len` bytes.
 */
uint16_t ti_format_checksum_update(uint16_t crc, const uint8_t *data, size_t len);

/**
 * Inspects the first block of a USB file. If it contains a valid **TI83F* header,
 * populates `meta` with is_ti_file = true. Otherwise derives a valid AppVar name
 * from `usb_filename` and sets is_ti_file = false (raw import).
 * Returns false if the file exceeds the 65,535-byte TI-OS variable size ceiling.
 */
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