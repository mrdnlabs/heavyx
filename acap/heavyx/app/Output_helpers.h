/**
 * @file output_helpers.h
 * @brief Helper functions for Output subsystem (filesystem, strings, base64 encoding).
 */

#ifndef OUTPUT_HELPERS_H
#define OUTPUT_HELPERS_H

#include <stddef.h>  // for size_t
#include "cJSON.h"
#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Replace all spaces in a string with underscores (in-place).
 *
 * @param str String to modify.
 */
void replace_spaces(char *str);

/**
 * @brief Ensures the SD output directory exists. Creates it if necessary.
 *        You may define SD_FOLDER elsewhere if needed.
 *
 * @return 1 if directory exists or was created, 0 on error.
 */
int ensure_sd_directory(void);

/**
 * @brief Write a JPEG buffer to disk.
 *
 * @param path Filename (including full path) to write to.
 * @param jpeg Pointer to JPEG buffer.
 * @param size Length of buffer in bytes.
 * @return 1 on success, 0 on failure.
 */
int save_jpeg_to_file(const char* path, const unsigned char* jpeg, unsigned size);

/**
 * @brief Write label/class and bounding box coordinates to a text file in YOLOv5 format.
 *
 * @param path  Target path.
 * @param label Label string.
 * @param x     X coordinate (top left).
 * @param y     Y coordinate (top left).
 * @param w     Width.
 * @param h     Height.
 * @return 1 on success, 0 on failure.
 */
int save_label_to_file(const char* path, const char* label, int x, int y, int w, int h);

/**
 * @brief Encode a binary buffer in base64.
 *
 * @param src Pointer to input buffer.
 * @param len Input length in bytes.
 * @return New malloc'ed NUL-terminated string, or NULL on allocation error.
 *         Caller is responsible for freeing the returned pointer.
 */
char* base64_encode(const unsigned char *src, size_t len);

/**
 * @brief Ensure SD_FOLDER/images/ directory exists. Creates it if necessary.
 * @return 1 on success, 0 on error.
 */
int ensure_sd_images_directory(void);

/**
 * @brief Ensure SD_FOLDER/labels/ directory exists. Creates it if necessary.
 * @return 1 on success, 0 on error.
 */
int ensure_sd_labels_directory(void);

/**
 * @brief Write all detections from a cJSON array to a YOLO-format label file.
 *
 * Format per line: class_id cx cy w h  (all normalized 0-1 relative to model dimensions)
 *
 * @param path        Target file path.
 * @param detections  cJSON array of detection objects (must contain label, x, y, w, h fields).
 * @param modelWidth  Model input width (pixels).
 * @param modelHeight Model input height (pixels).
 * @return 1 on success, 0 on failure.
 */
int save_yolo_labels_to_file(const char* path, const cJSON* detections, int modelWidth, int modelHeight);

/**
 * @brief Count JPEG files in SD_FOLDER/images/.
 * @return number of files, or -1 if directory not readable.
 */
int sd_count_images(void);

/**
 * @brief Delete all files in SD_FOLDER/images/ and SD_FOLDER/labels/.
 * @return 1 on success, 0 on error.
 */
int sd_clear_directories(void);

/**
 * @brief Streamed tar export of the SD captures (images/ + labels/).
 *
 * Nothing is staged in /tmp or buffered whole -- see Output_helpers.c for why
 * that mattered. Create a plan, send sd_tar_plan_bytes() as Content-Length,
 * then sd_tar_plan_write() pushes the archive through @p write in 64 KB chunks.
 *
 * @param after      Cursor: export only images whose name sorts after this
 *                   stem (the previous batch's sd_tar_plan_last()); NULL or ""
 *                   starts from the oldest.
 * @param count      Max images in this batch; <= 0 means all remaining.
 * @param total      Out: images on the card.
 * @param remaining  Out: images after this batch.
 */
typedef int (*sd_tar_write_fn)(void* ctx, const void* buf, size_t len);  /* 1 ok, 0 abort */
typedef struct sd_tar_plan sd_tar_plan;
sd_tar_plan*       sd_tar_plan_create(const char* after, int count, int* total, int* remaining);
int                sd_tar_plan_images(const sd_tar_plan* p);
unsigned long long sd_tar_plan_bytes(const sd_tar_plan* p);
const char*        sd_tar_plan_last(const sd_tar_plan* p);
int                sd_tar_plan_write(const sd_tar_plan* p, sd_tar_write_fn write, void* ctx);
void               sd_tar_plan_free(sd_tar_plan* p);

/**
 * @brief Prevent or allow SD card captures (used during download/clear).
 */
void sd_set_busy(int busy);
int  sd_is_busy(void);

/**
 * @brief Render detections as YOLO label text into a malloc'd string.
 *
 * Must run on the main thread: the detections cJSON is freed as soon as the
 * inference hook returns, so the text has to be produced before the capture
 * is handed to the writer thread. Returns "" when there are no detections,
 * which is a valid negative sample rather than an error.
 */
/* Geometry comes from the caller (the model config) rather than being read
 * here: this file must not include ACAP.h, whose fcgi_stdio.h silently
 * remaps fopen/fwrite to FastCGI wrappers -- including the SD writer's. */
char* render_yolo_labels(const cJSON* detections, int modelWidth, int modelHeight,
                         int videoWidth, int videoHeight, const char* scaleModeName);

/**
 * @brief Start/stop the background SD capture writer thread.
 *
 * Encoding and writing a capture inline in the inference loop stalled the
 * whole GLib main thread for 12-20 s on a live camera (see Output_helpers.c).
 * All of that now happens on this thread instead.
 */
int  sd_writer_start(void);
void sd_writer_stop(void);

/**
 * @brief Hand a captured frame to the writer thread.
 *
 * Takes ownership of @p rgb and @p labels unconditionally -- including when
 * the queue is full and the capture is dropped -- so the caller never frees
 * them. Dropping is deliberate: losing a training frame beats stalling
 * detection.
 *
 * @param rgb     malloc'd RGB24 frame (from Model_CopyFullFrameRGB).
 * @param labels  malloc'd YOLO label text; "" is a valid negative sample.
 * @return 1 if queued, 0 if dropped.
 */
int  sd_enqueue_capture(unsigned char* rgb, int w, int h, char* labels, double ts);

/** @brief Image count maintained by the writer (avoids a readdir per capture). */
int  sd_image_count_cached(void);
void sd_image_count_reset(void);
int  sd_dropped_count(void);

/** Why the last capture was not saved, or "" while capture works. */
const char* sd_last_error(void);

#ifdef __cplusplus
}
#endif

#endif // OUTPUT_HELPERS_H
