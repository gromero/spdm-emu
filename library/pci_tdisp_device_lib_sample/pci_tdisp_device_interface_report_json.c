/**
 *  Copyright Notice:
 *  Copyright 2021-2022 DMTF. All rights reserved.
 *  License: BSD 3-Clause License. For full text see link: https://github.com/DMTF/spdm-emu/blob/main/LICENSE.md
 **/

#include "hal/base.h"
#include "hal/library/memlib.h"
#include "hal/library/debuglib.h"
#include "library/pci_tdisp_device_lib.h"

#include <stdlib.h>
#include <string.h>
#include <jansson.h>

#include "pci_tdisp_device_interface_report_json.h"

/*
 * Default location of the JSON file describing a DEVICE_INTERFACE_REPORT. It
 * can be overridden at runtime through the TDISP_DEVICE_INTERFACE_REPORT env
 * variable.
 */
#define TDISP_DEVICE_INTERFACE_REPORT_JSON_FILE "tdisp_device_interface_report.json"

/**
 *  Resolve the path of the DEVICE_INTERFACE_REPORT JSON file.
 **/
static const char *get_device_interface_report_json_path (void)
{
    const char *path;

    path = getenv("TDISP_DEVICE_INTERFACE_REPORT");
    if (path == NULL) {
        path = TDISP_DEVICE_INTERFACE_REPORT_JSON_FILE;
    }
    return path;
}

/**
 *  Fetch an unsigned integer field from a JSON object, validating its kind.
 *
 *  @param object  the JSON object to read from.
 *  @param key     the member name to read.
 *  @param value   on success, receives the unsigned integer value.
 *
 *  @retval true   the member exists and could be converted to an unsigned
 *                 integer.
 *  @retval false  the member is missing or could not be converted to an
 *                 unsigned integer.
 **/
static bool json_get_uint (const json_t *object, const char *key, uint64_t *value)
{
    json_t *field;

    field = json_object_get(object, key);
    if (!json_is_integer(field)) {
        LIBSPDM_DEBUG((LIBSPDM_DEBUG_ERROR, "JSON field '%s' is missing or not an integer\n", key));
        return false;
    }
    *value = json_integer_value(field);
    return true;
}

/**
 *  Load a TDISP DEVICE_INTERFACE_REPORT from a JSON file and serialize it, in
 *  TDISP wire format, into the supplied byte buffer.
 *
 *  The number of MMIO ranges is inferred from the size of the "mmio_ranges"
 *  array found in the file.  Each scalar field is validated with the jansson
 *  is_* helpers before it is consumed.
 *
 *  Expected JSON layout:
 *  {
 *      "interface_info": 3,
 *      "msi_x_message_control": 0,
 *      "lnr_control": 0,
 *      "tph_control": 0,
 *      "mmio_ranges": [
 *          { "first_page": 0, "number_of_pages": 1,
 *            "range_attributes": 4, "range_id": 1 },
 *          ...
 *      ],
 *      "device_specific_info": "tdisp_dev_emu"
 *  }
 **/
bool pci_tdisp_device_load_interface_report_from_json (uint8_t *buffer,
                                                       size_t buffer_size,
                                                       uint16_t *report_size)
{
    const char *file_name;
    json_t *root;
    json_t *ranges;
    json_t *info;
    json_error_t error;
    pci_tdisp_device_interface_report_struct_t header;
    const char *info_str;
    uint8_t *cursor;
    size_t mmio_range_count;
    size_t info_len;
    size_t total_size;
    size_t index;
    uint64_t scalar;
    uint32_t info_len32;
    bool success;

    file_name = get_device_interface_report_json_path();

    root = json_load_file(file_name, 0, &error);
    if (root == NULL) {
        LIBSPDM_DEBUG((LIBSPDM_DEBUG_ERROR, "tdisp: cannot load report JSON '%s': %s (line %d)\n",
                      file_name, error.text, error.line));
        return false;
    }

    success = false;

    if (!json_is_object(root)) {
        LIBSPDM_DEBUG((LIBSPDM_DEBUG_ERROR, "tdisp: report JSON root is not an object\n"));
        goto cleanup;
    }

    /* The MMIO range count is inferred from the array length. */
    ranges = json_object_get(root, "mmio_ranges");
    if (!json_is_array(ranges)) {
        LIBSPDM_DEBUG((LIBSPDM_DEBUG_ERROR, "tdisp: 'mmio_ranges' is missing or not an array\n"));
        goto cleanup;
    }
    mmio_range_count = json_array_size(ranges);

    info = json_object_get(root, "device_specific_info");
    if (!json_is_string(info)) {
        LIBSPDM_DEBUG((LIBSPDM_DEBUG_ERROR, "tdisp: 'device_specific_info' is missing or not a string\n"));
        goto cleanup;
    }
    info_str = json_string_value(info);
    info_len = strlen(info_str);

    /* fixed header + mmio_range[count] + device_specific_info_len + info bytes */
    total_size = sizeof(header) +
                 mmio_range_count * sizeof(pci_tdisp_mmio_range_t) +
                 sizeof(uint32_t) + info_len;
    if (total_size > buffer_size) {
        LIBSPDM_DEBUG((LIBSPDM_DEBUG_ERROR, "tdisp: report (%zu bytes) exceeds buffer (%zu bytes)\n",
                      total_size, buffer_size));
        goto cleanup;
    }

    libspdm_zero_mem(buffer, buffer_size);

    /* Build the fixed header in a local copy, then serialize it.  Going through a
     * local avoids any unaligned access into the byte buffer. */
    libspdm_zero_mem(&header, sizeof(header));
    if (!json_get_uint(root, "interface_info", &scalar)) {
        goto cleanup;
    }
    header.interface_info = (uint16_t)scalar;
    if (!json_get_uint(root, "msi_x_message_control", &scalar)) {
        goto cleanup;
    }
    header.msi_x_message_control = (uint16_t)scalar;
    if (!json_get_uint(root, "lnr_control", &scalar)) {
        goto cleanup;
    }
    header.lnr_control = (uint16_t)scalar;
    if (!json_get_uint(root, "tph_control", &scalar)) {
        goto cleanup;
    }
    header.tph_control = (uint32_t)scalar;
    header.mmio_range_count = (uint32_t)mmio_range_count;

    cursor = buffer;
    libspdm_copy_mem(cursor, buffer_size, &header, sizeof(header));
    cursor += sizeof(header);

    for (index = 0; index < mmio_range_count; index++) {
        json_t *element = json_array_get(ranges, index);
        pci_tdisp_mmio_range_t range;

        if (!json_is_object(element)) {
            LIBSPDM_DEBUG((LIBSPDM_DEBUG_ERROR, "tdisp: mmio_ranges[%zu] is not an object\n", index));
            goto cleanup;
        }
        libspdm_zero_mem(&range, sizeof(range));
        if (!json_get_uint(element, "first_page", &scalar)) {
            goto cleanup;
        }
        range.first_page = (uint64_t)scalar;
        if (!json_get_uint(element, "number_of_pages", &scalar)) {
            goto cleanup;
        }
        range.number_of_pages = (uint32_t)scalar;
        if (!json_get_uint(element, "range_attributes", &scalar)) {
            goto cleanup;
        }
        range.range_attributes = (uint16_t)scalar;
        if (!json_get_uint(element, "range_id", &scalar)) {
            goto cleanup;
        }
        range.range_id = (uint16_t)scalar;

        libspdm_copy_mem(cursor, (size_t)(buffer + buffer_size - cursor),
                         &range, sizeof(range));
        cursor += sizeof(range);
    }

    info_len32 = (uint32_t)info_len;
    libspdm_copy_mem(cursor, (size_t)(buffer + buffer_size - cursor),
                     &info_len32, sizeof(info_len32));
    cursor += sizeof(info_len32);
    libspdm_copy_mem(cursor, (size_t)(buffer + buffer_size - cursor),
                     info_str, info_len);
    cursor += info_len;

    *report_size = (uint16_t)total_size;
    LIBSPDM_DEBUG((LIBSPDM_DEBUG_INFO, "tdisp: loaded interface report from '%s' (%zu mmio ranges, %zu bytes)\n",
                  file_name, mmio_range_count, total_size));
    success = true;

cleanup:
    json_decref(root);
    return success;
}
