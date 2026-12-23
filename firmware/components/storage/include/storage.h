#ifndef EPAPER_STORAGE_H
#define EPAPER_STORAGE_H

#include <stdbool.h>
#include <stddef.h>
#include "news_models.h"
#include "layout_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

#define STORAGE_DEFAULT_MOUNT_POINT "/sdcard"
#define STORAGE_DIGEST_FILENAME     "digest_latest.json"
#define STORAGE_STATE_FILENAME      "device_state.json"

/* Waveshare ESP32-S3-ePaper-3.97 / ESPresso SDSPI on SPI3_HOST */
#define STORAGE_SDSPI_MISO_GPIO     15
#define STORAGE_SDSPI_CLK_GPIO      16
#define STORAGE_SDSPI_MOSI_GPIO     17
#define STORAGE_SDSPI_CS_GPIO       18

/**
 * Mount local persistent storage (FAT32 SD card via SDSPI on SPI3_HOST under ESP_PLATFORM).
 * If `mount_point` is NULL or empty, defaults to STORAGE_DEFAULT_MOUNT_POINT ("/sdcard").
 * On host Linux, returns true immediately.
 */
bool storage_mount(const char *mount_point);

/**
 * Unmount the FAT32 SD card and free SPI3_HOST (under ESP_PLATFORM).
 * Safe to call if not mounted; no-op on host Linux.
 */
void storage_unmount(void);

/**
 * Parse `digest_latest.json` buffer into `out`.
 * On success, invalidates `cache_to_invalidate` (if non-NULL) so stale pagination
 * from a previous edition/revision is never rendered.
 */
bool storage_parse_digest_json(const char *json,
                               size_t len,
                               digest_doc_t *out,
                               layout_cache_t *cache_to_invalidate);

/**
 * Parse `device_state.json` buffer into `out`.
 */
bool storage_parse_device_state_json(const char *json,
                                     size_t len,
                                     device_state_t *out);

/**
 * Serialize `device_state_t` into `out_buf` conforming strictly to
 * `schemas/device_state.schema.json` (additionalProperties: false).
 * Returns number of bytes written (excluding NUL), or 0 on error/truncation.
 */
size_t storage_serialize_device_state_json(const device_state_t *st,
                                           char *out_buf,
                                           size_t out_cap);

/**
 * Load `digest_latest.json` from filesystem path and invalidate `cache_to_invalidate`.
 */
bool storage_load_digest_file(const char *path,
                              digest_doc_t *out,
                              layout_cache_t *cache_to_invalidate);

/**
 * Load `device_state.json` from filesystem path.
 */
bool storage_load_state_file(const char *path, device_state_t *out);

/**
 * Save `device_state.json` atomically (write + rename) to filesystem path.
 */
bool storage_save_state_file(const char *path, const device_state_t *st);

#ifdef __cplusplus
}
#endif

#endif /* EPAPER_STORAGE_H */
