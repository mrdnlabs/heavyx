/**
 * @file output_helpers.c
 * @brief Implementation of general-purpose helper functions used in Output subsystem.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include "Output_helpers.h"
#include "Model.h"
#include "cJSON.h"
#include "MAP.h"   /* header-only maths; deliberately no ACAP.h here */

#define SD_FOLDER "/var/spool/storage/SD_DISK/heavyx"   ///< Directory for SD card crops

// --- base64 encoder table ---
static const char base64_table[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/**
 * @brief Encode a memory buffer to base64. Allocates a new string.
 */
char* base64_encode(const unsigned char *src, size_t len)
{
    if (!src || len == 0) return NULL;

    size_t olen = 4 * ((len + 2) / 3);     // Output is always a multiple of 4
    char *out = (char*)malloc(olen + 1);
    if (!out) return NULL;
    char *pos = out;

    int val = 0, valb = -6;
    for (size_t i = 0; i < len; ++i) {
        val = (val << 8) + src[i];
        valb += 8;
        while (valb >= 0) {
            *pos++ = base64_table[(val >> valb) & 0x3F];
            valb -= 6;
        }
    }
    if (valb > -6) *pos++ = base64_table[((val << 8) >> (valb + 8)) & 0x3F];
    while ((pos - out) % 4) *pos++ = '=';
    *pos = '\0';

    return out;
}

/**
 * @brief Replace all spaces in a null-terminated string with underscores (modifies in-place).
 */
void replace_spaces(char *str)
{
    if (!str) return;
    while (*str) {
        if (*str == ' ')
            *str = '_';
        ++str;
    }
}

/**
 * @brief Ensure the SD_FOLDER path exists; create if not present.
 * Returns 0 silently if the SD card is not mounted (base path absent).
 * Returns 0 with a warning if the card is mounted but mkdir fails.
 */
int ensure_sd_directory(void)
{
    // Check SD card mount point exists — if not, card is simply not inserted
    struct stat sd_root = {0};
    if (stat("/var/spool/storage/SD_DISK", &sd_root) == -1) {
        return 0;  // SD card not mounted; no warning, caller silently disables
    }

    struct stat st = {0};
    if (stat(SD_FOLDER, &st) == -1) {
        if (mkdir(SD_FOLDER, 0755) == -1) {
            syslog(LOG_WARNING, "Failed to create SD directory %s: %s\n", SD_FOLDER, strerror(errno));
            return 0;
        }
    }
    return 1;
}

int ensure_sd_images_directory(void)
{
    if (!ensure_sd_directory()) return 0;
    char path[256];
    snprintf(path, sizeof(path), "%s/images", SD_FOLDER);
    struct stat st = {0};
    if (stat(path, &st) == -1) {
        if (mkdir(path, 0755) == -1) {
            syslog(LOG_WARNING, "Failed to create SD images directory %s: %s\n", path, strerror(errno));
            return 0;
        }
    }
    return 1;
}

int ensure_sd_labels_directory(void)
{
    if (!ensure_sd_directory()) return 0;
    char path[256];
    snprintf(path, sizeof(path), "%s/labels", SD_FOLDER);
    struct stat st = {0};
    if (stat(path, &st) == -1) {
        if (mkdir(path, 0755) == -1) {
            syslog(LOG_WARNING, "Failed to create SD labels directory %s: %s\n", path, strerror(errno));
            return 0;
        }
    }
    return 1;
}

/**
 * @brief Write binary JPEG data to a given path.
 */
int save_jpeg_to_file(const char* path, const unsigned char* jpeg, unsigned size)
{
    FILE* f = fopen(path, "wb");
    if (!f) {
        syslog(LOG_WARNING, "Failed to open %s for writing JPEG: %s\n", path, strerror(errno));
        return 0;
    }
    size_t written = fwrite(jpeg, 1, size, f);
    fclose(f);
    return (written == size) ? 1 : 0;
}

/**
 * @brief Write label and bounding box data to a plain text file.
 */
int save_label_to_file(const char* path, const char* label, int x, int y, int w, int h)
{
    FILE* f = fopen(path, "w");
    if (!f) {
        syslog(LOG_WARNING, "Failed to open %s for writing label: %s\n", path, strerror(errno));
        return 0;
    }
    fprintf(f, "%s %d %d %d %d\n", label, x, y, w, h);
    fclose(f);
    return 1;
}

int save_yolo_labels_to_file(const char* path, const cJSON* detections, int modelWidth, int modelHeight)
{
    if (!path || !detections || modelWidth <= 0 || modelHeight <= 0) return 0;
    FILE* f = fopen(path, "w");
    if (!f) {
        syslog(LOG_WARNING, "Failed to open %s for writing YOLO labels: %s\n", path, strerror(errno));
        return 0;
    }
    const cJSON* det = detections->child;
    while (det) {
        const cJSON* labelObj = cJSON_GetObjectItem(det, "label");
        const cJSON* xObj    = cJSON_GetObjectItem(det, "x");
        const cJSON* yObj    = cJSON_GetObjectItem(det, "y");
        const cJSON* wObj    = cJSON_GetObjectItem(det, "w");
        const cJSON* hObj    = cJSON_GetObjectItem(det, "h");
        if (labelObj && cJSON_IsString(labelObj) &&
            xObj && cJSON_IsNumber(xObj) &&
            yObj && cJSON_IsNumber(yObj) &&
            wObj && cJSON_IsNumber(wObj) &&
            hObj && cJSON_IsNumber(hObj)) {
            int class_id = Model_GetLabelIndex(labelObj->valuestring);
            double x = xObj->valuedouble;
            double y = yObj->valuedouble;
            double w = wObj->valuedouble;
            double h = hObj->valuedouble;
            double cx = (x + w * 0.5) / modelWidth;
            double cy = (y + h * 0.5) / modelHeight;
            double nw = w / modelWidth;
            double nh = h / modelHeight;
            fprintf(f, "%d %.6f %.6f %.6f %.6f\n", class_id, cx, cy, nw, nh);
        }
        det = det->next;
    }
    fclose(f);
    return 1;
}

char* render_yolo_labels(const cJSON* detections, int modelWidth, int modelHeight,
                         int videoWidth, int videoHeight, const char* scaleModeName)
{
    size_t cap = 256, len = 0;
    char* out = (char*)malloc(cap);
    if (!out) return NULL;
    out[0] = '\0';
    /* No detections is not a failure: an empty label file is a valid YOLO
     * negative sample, and those are exactly what the idle capture is for. */
    if (!detections || modelWidth <= 0 || modelHeight <= 0)
        return out;

    /* Labels describe the SAVED image, which is the full video frame -- so
     * map model coordinates through MAP, the same as the overlay and PTZ.
     * Normalising by the model size was only correct while preprocessing was
     * a plain stretch; with real letterboxing it would offset every training
     * label by the padding and silently poison the dataset. */
    int vw = videoWidth  > 0 ? videoWidth  : modelWidth;
    int vh = videoHeight > 0 ? videoHeight : modelHeight;
    const char* smode = scaleModeName ? scaleModeName : "stretch";
    MAP_Transform map = MAP_Make(modelWidth, modelHeight, vw, vh, smode);

    const cJSON* det = detections->child;
    while (det) {
        const cJSON* labelObj = cJSON_GetObjectItem(det, "label");
        const cJSON* xObj = cJSON_GetObjectItem(det, "x");
        const cJSON* yObj = cJSON_GetObjectItem(det, "y");
        const cJSON* wObj = cJSON_GetObjectItem(det, "w");
        const cJSON* hObj = cJSON_GetObjectItem(det, "h");
        if (labelObj && cJSON_IsString(labelObj) &&
            xObj && cJSON_IsNumber(xObj) && yObj && cJSON_IsNumber(yObj) &&
            wObj && cJSON_IsNumber(wObj) && hObj && cJSON_IsNumber(hObj)) {
            /* to frame pixels, clipped to the frame (a box can reach into
             * the padding at the top or bottom edge) */
            double x0 = MAP_X(&map, xObj->valuedouble);
            double y0 = MAP_Y(&map, yObj->valuedouble);
            double x1 = x0 + MAP_W(&map, wObj->valuedouble);
            double y1 = y0 + MAP_H(&map, hObj->valuedouble);
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > vw) x1 = vw;
            if (y1 > vh) y1 = vh;
            if (x1 - x0 < 1 || y1 - y0 < 1) { det = det->next; continue; }
            char line[128];
            int n = snprintf(line, sizeof(line), "%d %.6f %.6f %.6f %.6f\n",
                             Model_GetLabelIndex(labelObj->valuestring),
                             (x0 + x1) * 0.5 / vw, (y0 + y1) * 0.5 / vh,
                             (x1 - x0) / vw, (y1 - y0) / vh);
            if (n > 0 && n < (int)sizeof(line)) {
                if (len + (size_t)n + 1 > cap) {
                    size_t ncap = (len + (size_t)n + 1) * 2;
                    char* t = (char*)realloc(out, ncap);
                    if (!t) { free(out); return NULL; }
                    out = t;
                    cap = ncap;
                }
                memcpy(out + len, line, (size_t)n);
                len += (size_t)n;
                out[len] = '\0';
            }
        }
        det = det->next;
    }
    return out;
}

/* ---------------------------------------------------------------
 * SD Capture helpers: count, clear, zip, busy flag
 * --------------------------------------------------------------- */
static volatile int sd_busy_flag = 0;

void sd_set_busy(int busy) { sd_busy_flag = busy ? 1 : 0; }
int  sd_is_busy(void)      { return sd_busy_flag; }

/* ---------------------------------------------------------------
 * Async SD writer (HeavyX 1.0.3)
 *
 * Capture used to JPEG-encode and write to the SD card inline in the
 * inference loop. On a live camera that froze the whole GLib main thread --
 * inference, PTZ tick and overlay together -- for 12-20 s at a time. The
 * PTZ tick then woke to a 20 s gap, declared the target lost and slammed
 * the lens to full wide, which is what made the view pump in and out.
 *
 * So the main thread now only copies the frame and hands it over; encoding
 * and all file I/O happen here. If the card cannot keep up the queue fills
 * and we drop the capture -- losing a training frame is acceptable, stalling
 * the detector is not.
 * --------------------------------------------------------------- */
#define SD_QUEUE_DEPTH 2

typedef struct {
    unsigned char* rgb;     /* owned */
    int            w, h;
    char*          labels;  /* owned; empty string = valid YOLO negative */
    double         ts;
} sd_job_t;

static sd_job_t        sd_queue[SD_QUEUE_DEPTH];
static int             sd_q_head = 0, sd_q_count = 0;
static pthread_mutex_t sd_q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  sd_q_cond = PTHREAD_COND_INITIALIZER;
static pthread_t       sd_thread;
static volatile int    sd_thread_run = 0;
static volatile int    sd_on_disk    = -1;   /* -1 = not counted yet */
static volatile int    sd_dropped    = 0;

static void sd_job_free(sd_job_t* j)
{
    if (!j) return;
    free(j->rgb);
    free(j->labels);
    j->rgb = NULL;
    j->labels = NULL;
}

static void* sd_writer_main(void* arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&sd_q_lock);
        while (sd_thread_run && sd_q_count == 0)
            pthread_cond_wait(&sd_q_cond, &sd_q_lock);
        if (!sd_thread_run && sd_q_count == 0) {
            pthread_mutex_unlock(&sd_q_lock);
            break;
        }
        sd_job_t job = sd_queue[sd_q_head];
        /* Clear the slot as we take it. We free through our own copy below,
         * and a slot left holding the same pointers is a double free waiting
         * for anything that later walks the queue (the drain in
         * sd_writer_stop). Cheap to clear, so never leave them behind. */
        sd_queue[sd_q_head].rgb    = NULL;
        sd_queue[sd_q_head].labels = NULL;
        sd_q_head = (sd_q_head + 1) % SD_QUEUE_DEPTH;
        sd_q_count--;
        pthread_mutex_unlock(&sd_q_lock);

        /* Everything from here down is slow and deliberately off the main loop. */
        if (sd_on_disk < 0)
            sd_on_disk = sd_count_images();

        if (ensure_sd_images_directory() && ensure_sd_labels_directory()) {
            unsigned jpeg_size = 0;
            unsigned char* jpeg = Model_EncodeRGBToJPEG(job.rgb, job.w, job.h, &jpeg_size);
            if (jpeg && jpeg_size) {
                char fimg[320], flbl[320];
                snprintf(fimg, sizeof(fimg), "%s/images/%.0f.jpg", SD_FOLDER, job.ts);
                snprintf(flbl, sizeof(flbl), "%s/labels/%.0f.txt", SD_FOLDER, job.ts);
                if (save_jpeg_to_file(fimg, jpeg, jpeg_size)) {
                    FILE* f = fopen(flbl, "w");
                    if (f) {
                        if (job.labels) fputs(job.labels, f);
                        fclose(f);
                    } else {
                        syslog(LOG_WARNING, "sd_writer: cannot write labels %s: %s\n",
                               flbl, strerror(errno));
                    }
                    if (sd_on_disk >= 0) sd_on_disk++;
                } else {
                    syslog(LOG_WARNING, "sd_writer: failed to save %s\n", fimg);
                }
                free(jpeg);
            } else {
                free(jpeg);   /* non-NULL with zero length still owns memory */
                syslog(LOG_WARNING, "sd_writer: JPEG encode failed (%dx%d)\n", job.w, job.h);
            }
        }
        sd_job_free(&job);
    }
    return NULL;
}

int sd_writer_start(void)
{
    if (sd_thread_run) return 1;
    /* One readdir at startup so the maxImages check is right from the first
     * capture; after this the writer keeps the count incrementally. */
    if (sd_on_disk < 0)
        sd_on_disk = sd_count_images();
    sd_thread_run = 1;
    if (pthread_create(&sd_thread, NULL, sd_writer_main, NULL) != 0) {
        sd_thread_run = 0;
        syslog(LOG_ERR, "sd_writer: failed to start thread: %s\n", strerror(errno));
        return 0;
    }
    return 1;
}

void sd_writer_stop(void)
{
    if (!sd_thread_run) return;
    pthread_mutex_lock(&sd_q_lock);
    sd_thread_run = 0;
    pthread_cond_broadcast(&sd_q_cond);
    pthread_mutex_unlock(&sd_q_lock);
    pthread_join(sd_thread, NULL);
    /* drain anything still queued */
    while (sd_q_count > 0) {
        sd_job_free(&sd_queue[sd_q_head]);
        sd_q_head = (sd_q_head + 1) % SD_QUEUE_DEPTH;
        sd_q_count--;
    }
}

int sd_enqueue_capture(unsigned char* rgb, int w, int h, char* labels, double ts)
{
    /* Takes ownership of rgb and labels in every case, including a drop,
     * so the caller never has to know which happened. */
    if (!rgb || w <= 0 || h <= 0 || !sd_thread_run) {
        free(rgb);
        free(labels);
        return 0;
    }
    pthread_mutex_lock(&sd_q_lock);
    if (sd_q_count >= SD_QUEUE_DEPTH) {
        pthread_mutex_unlock(&sd_q_lock);
        sd_dropped++;
        if (sd_dropped == 1 || sd_dropped % 20 == 0)
            syslog(LOG_WARNING, "sd_writer: queue full, dropped %d capture(s) "
                                "-- SD card cannot keep up\n", sd_dropped);
        free(rgb);
        free(labels);
        return 0;
    }
    int tail = (sd_q_head + sd_q_count) % SD_QUEUE_DEPTH;
    sd_queue[tail].rgb    = rgb;
    sd_queue[tail].w      = w;
    sd_queue[tail].h      = h;
    sd_queue[tail].labels = labels;
    sd_queue[tail].ts     = ts;
    sd_q_count++;
    pthread_cond_signal(&sd_q_cond);
    pthread_mutex_unlock(&sd_q_lock);
    return 1;
}

int sd_image_count_cached(void)
{
    return sd_on_disk < 0 ? 0 : sd_on_disk;
}

void sd_image_count_reset(void)
{
    sd_on_disk = 0;
}

int sd_dropped_count(void) { return sd_dropped; }

int sd_count_images(void)
{
    char path[256];
    snprintf(path, sizeof(path), "%s/images", SD_FOLDER);
    DIR* d = opendir(path);
    if (!d) return 0;
    int count = 0;
    struct dirent* entry;
    while ((entry = readdir(d)) != NULL) {
        if (entry->d_name[0] != '.')
            count++;
    }
    closedir(d);
    return count;
}

static int delete_dir_contents(const char* dirpath)
{
    DIR* d = opendir(dirpath);
    if (!d) return 1;  /* not an error if dir doesn't exist */
    struct dirent* entry;
    char fpath[512];
    while ((entry = readdir(d)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        snprintf(fpath, sizeof(fpath), "%s/%s", dirpath, entry->d_name);
        if (remove(fpath) != 0)
            syslog(LOG_WARNING, "sd_clear: failed to remove %s: %s\n", fpath, strerror(errno));
    }
    closedir(d);
    return 1;
}

int sd_clear_directories(void)
{
    char path[256];
    snprintf(path, sizeof(path), "%s/images", SD_FOLDER);
    delete_dir_contents(path);
    snprintf(path, sizeof(path), "%s/labels", SD_FOLDER);
    delete_dir_contents(path);
    return 1;
}

/* ------------------------------------------------------------------
 * SD export: a tar streamed straight off the card.
 *
 * The old export zipped everything into /tmp -- which is RAM on the camera --
 * then malloc'd a second full copy to send it. At a few thousand captures that
 * is twice the 2 GB device's free memory. This writes a plain ustar archive in
 * 64 KB chunks through the caller's writer, so memory use is the name list
 * plus one buffer however large the batch. The exact archive size is known
 * before the first byte, so the caller can send a real Content-Length.
 * ------------------------------------------------------------------ */

#define SD_STEM_MAX 48

typedef struct {
    char stem[SD_STEM_MAX];
    unsigned long long jpg_size;
    long long txt_size;            /* -1: the image has no label file */
    time_t jpg_mtime, txt_mtime;
} sd_tar_entry;

struct sd_tar_plan {
    sd_tar_entry* e;
    int n;
    unsigned long long bytes;
};

static int cmp_stem(const void* a, const void* b)
{
    return strcmp((const char*)a, (const char*)b);
}

static unsigned long long tar_padded(unsigned long long size)
{
    return (size + 511) & ~511ULL;
}

sd_tar_plan* sd_tar_plan_create(const char* after, int count, int* total, int* remaining)
{
    if (total) *total = 0;
    if (remaining) *remaining = 0;
    char path[512];
    snprintf(path, sizeof(path), "%s/images", SD_FOLDER);
    DIR* d = opendir(path);

    /* Every image name, then sort: capture names are fixed-width timestamps,
     * so name order is capture order and "after" is a stable cursor even
     * while the writer keeps adding files. */
    char (*stems)[SD_STEM_MAX] = NULL;
    int n = 0, cap = 0;
    struct dirent* de;
    while (d && (de = readdir(d)) != NULL) {
        size_t len = strlen(de->d_name);
        if (de->d_name[0] == '.' || len < 5 || len - 4 >= SD_STEM_MAX ||
            strcmp(de->d_name + len - 4, ".jpg") != 0)
            continue;
        if (n == cap) {
            int ncap = cap ? cap * 2 : 1024;
            void* p = realloc(stems, (size_t)ncap * SD_STEM_MAX);
            if (!p) break;
            stems = p;
            cap = ncap;
        }
        memcpy(stems[n], de->d_name, len - 4);
        stems[n][len - 4] = '\0';
        n++;
    }
    if (d) closedir(d);
    if (n > 1)
        qsort(stems, (size_t)n, SD_STEM_MAX, cmp_stem);

    int first = 0;
    if (after && after[0])
        while (first < n && strcmp(stems[first], after) <= 0)
            first++;
    int take = n - first;
    if (count > 0 && count < take)
        take = count;
    if (total) *total = n;
    if (remaining) *remaining = n - first - take;

    sd_tar_plan* plan = calloc(1, sizeof(*plan));
    if (!plan) {
        free(stems);
        return NULL;
    }
    plan->e = take > 0 ? calloc((size_t)take, sizeof(sd_tar_entry)) : NULL;
    if (take > 0 && !plan->e) {
        free(stems);
        free(plan);
        return NULL;
    }
    for (int i = 0; i < take; i++) {
        const char* stem = stems[first + i];
        struct stat st;
        snprintf(path, sizeof(path), "%s/images/%s.jpg", SD_FOLDER, stem);
        if (stat(path, &st) != 0)
            continue;              /* vanished since the listing */
        sd_tar_entry* e = &plan->e[plan->n++];
        snprintf(e->stem, sizeof(e->stem), "%s", stem);
        e->jpg_size = (unsigned long long)st.st_size;
        e->jpg_mtime = st.st_mtime;
        plan->bytes += 512 + tar_padded(e->jpg_size);
        snprintf(path, sizeof(path), "%s/labels/%s.txt", SD_FOLDER, stem);
        if (stat(path, &st) == 0) {
            e->txt_size = (long long)st.st_size;
            e->txt_mtime = st.st_mtime;
            plan->bytes += 512 + tar_padded((unsigned long long)e->txt_size);
        } else {
            e->txt_size = -1;
        }
    }
    plan->bytes += 1024;           /* two zero blocks end the archive */
    free(stems);
    return plan;
}

int sd_tar_plan_images(const sd_tar_plan* p)              { return p ? p->n : 0; }
unsigned long long sd_tar_plan_bytes(const sd_tar_plan* p) { return p ? p->bytes : 0; }
const char* sd_tar_plan_last(const sd_tar_plan* p)        { return p && p->n ? p->e[p->n - 1].stem : ""; }

void sd_tar_plan_free(sd_tar_plan* p)
{
    if (!p) return;
    free(p->e);
    free(p);
}

static void tar_header(unsigned char h[512], const char* name,
                       unsigned long long size, time_t mtime)
{
    memset(h, 0, 512);
    snprintf((char*)h, 100, "%s", name);
    memcpy(h + 100, "0000644", 8);
    memcpy(h + 108, "0000000", 8);
    memcpy(h + 116, "0000000", 8);
    snprintf((char*)h + 124, 12, "%011llo", size);
    snprintf((char*)h + 136, 12, "%011llo", (unsigned long long)mtime);
    h[156] = '0';                  /* regular file */
    memcpy(h + 257, "ustar", 6);
    memcpy(h + 263, "00", 2);
    memset(h + 148, ' ', 8);       /* checksum is summed over spaces */
    unsigned sum = 0;
    for (int i = 0; i < 512; i++)
        sum += h[i];
    snprintf((char*)h + 148, 8, "%06o", sum);
    h[155] = ' ';
}

/* Writes exactly the size the plan promised: a file that shrank or vanished
 * since it was stat'ed is zero-filled, so Content-Length stays true. */
static int tar_put_file(sd_tar_write_fn write, void* ctx, unsigned char* buf,
                        size_t bufsz, const char* name, const char* path,
                        unsigned long long size, time_t mtime)
{
    tar_header(buf, name, size, mtime);
    if (!write(ctx, buf, 512))
        return 0;
    FILE* f = fopen(path, "rb");
    unsigned long long left = tar_padded(size);
    unsigned long long data = size;
    while (left > 0) {
        size_t want = left < bufsz ? (size_t)left : bufsz;
        size_t from_file = data < want ? (size_t)data : want;
        size_t got = (f && from_file) ? fread(buf, 1, from_file, f) : 0;
        memset(buf + got, 0, want - got);
        data -= from_file;
        left -= want;
        if (!write(ctx, buf, want)) {
            if (f) fclose(f);
            return 0;
        }
    }
    if (f) fclose(f);
    return 1;
}

int sd_tar_plan_write(const sd_tar_plan* p, sd_tar_write_fn write, void* ctx)
{
    if (!p || !write) return 0;
    const size_t bufsz = 64 * 1024;
    unsigned char* buf = malloc(bufsz);
    if (!buf) return 0;
    int ok = 1;
    char name[100], path[512];
    for (int i = 0; ok && i < p->n; i++) {
        const sd_tar_entry* e = &p->e[i];
        snprintf(name, sizeof(name), "images/%s.jpg", e->stem);
        snprintf(path, sizeof(path), "%s/%s", SD_FOLDER, name);
        ok = tar_put_file(write, ctx, buf, bufsz, name, path, e->jpg_size, e->jpg_mtime);
        if (ok && e->txt_size >= 0) {
            snprintf(name, sizeof(name), "labels/%s.txt", e->stem);
            snprintf(path, sizeof(path), "%s/%s", SD_FOLDER, name);
            ok = tar_put_file(write, ctx, buf, bufsz, name, path,
                              (unsigned long long)e->txt_size, e->txt_mtime);
        }
    }
    if (ok) {
        memset(buf, 0, 1024);
        ok = write(ctx, buf, 1024);
    }
    free(buf);
    return ok;
}
