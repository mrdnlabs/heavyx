/**
 * PTZ.c — see PTZ.h. Control law ported from steerx v0.4.0 (live-validated on
 * a Q6355 loaner; constants deliberately identical — do not retune casually):
 *
 *   per tick (1 Hz), at most ONE command, precedence:
 *     1. edge-touch  : RAW box within EDGE_PX of a video-frame edge means the
 *                      object is clipped and its box center is a lie ("half a
 *                      bulldozer") -> immediate rzoom -2500
 *     2. centering   : EMA error beyond deadband -> VAPIX `center` at
 *                      0.5 + APPROACH_FRAC * err (camera does pixel->angle)
 *     3. margin zoom : keep max(box w,h) inside the center marginPercent of
 *                      the frame, hysteresis band, sqrt step in log-zoom
 *   loss for lossZoomoutSeconds -> single rzoom -2500.
 *
 * Fork changes vs steerx: detections arrive in-process (PTZ_Feed) in MODEL
 * pixel space and are mapped to VIDEO space via MAP.h (letterbox-correct);
 * priority comes from the live settings array ptz.priority; VAPIX goes
 * through ACAP_VAPIX_Get; stats go to the burned-in overlay footer.
 */
#include <errno.h>
#include <glib.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>

#include "ACAP.h"
#include "MAP.h"
#include "OVERLAY.h"
#include "PTZ.h"

#define MAX_DETS        32
#define EMA_ALPHA_DEFAULT 0.35   /* overridable via settings ptz.emaAlpha */
/* The old fixed edge/loss zoom-out. Replaced in 1.0.3 by the
 * configurable, rate-limited steps (edgeZoomStep / lossZoomoutStep):
 * -2500 bottomed the lens out in one shot. */
#define ZOOM_HI         1.15
#define ZOOM_LO         0.55
#define ZOOM_STEP_MAX   1.6
#define ZOOM_STEP_MIN   0.6
#define SNAPSHOT_MAX_AGE 2.0    /* s — stale detections count as none */
/* localdata/ is the app-writable dir (html/ is root-owned package content);
 * served via the "tracking" FastCGI endpoint, not as a static file */
#define LOG_PATH        "localdata/tracking.log"
#define LOG_PATH_OLD    "localdata/tracking.log.1"

typedef struct {
    char label[64];
    int conf;
    double x, y, w, h;        /* MODEL pixel space (raw) */
} det_t;

static det_t latest[MAX_DETS];
static int latest_n = 0;
static gint64 latest_ts = 0;
static int feed_model_w = 640, feed_model_h = 640;

static volatile int ptz_supported = 0;   /* set by the sender thread if the first probe fails */
static guint tick_source = 0;
static cJSON *g_settings = NULL;  /* main.c's settings object (not owned) */

static char sticky[64] = "";
/* All in seconds on the monotonic clock. They were wall-clock times, so when
 * NTP stepped the clock back the camera stopped zooming until it caught up,
 * and a step forward looked like a long loss and parked it. */
static double sticky_since = 0, last_seen = 0;
static int tracking_state = 0;
/* Gradual loss widening: how many steps we have taken and when the last one
 * went out, so each step gets a full lossZoomoutSeconds to recover first. */
static int    zoomout_steps = 0;
static double last_zoomout_at = -1e9;
static double last_edge_zoom_at = -1e9;
static double last_zoom_at = -1e9;
static char   last_cmd_str[64] = "none";
/* Serialised copy of the priority list as last published to status, so the
 * tick can skip republishing (and allocating) when nothing has changed. */
static char   prio_published[512] = "";
/* One park move per loss, cleared the moment a target is reacquired. */
static int    park_done = 0;
static double ema_cx, ema_cy, ema_w, ema_h;
static int ema_init = 0;
static long tick_count = 0;

/* ---------------------------------------------------------------- helpers */
static cJSON *ptz_cfg(void) {
    return g_settings ? cJSON_GetObjectItem(g_settings, "ptz") : NULL;
}

static double cfg_num(const char *name, double fallback) {
    cJSON *p = ptz_cfg();
    cJSON *j = p ? cJSON_GetObjectItem(p, name) : NULL;
    return j && cJSON_IsNumber(j) ? j->valuedouble : fallback;
}

static int cfg_bool(const char *name, int fallback) {
    cJSON *p = ptz_cfg();
    cJSON *j = p ? cJSON_GetObjectItem(p, name) : NULL;
    return j ? cJSON_IsTrue(j) : fallback;
}

/* priority rank from the live settings array: index = precedence,
 * absence = never follow. Returns -1 when not followable. */
static int priority_rank(const char *label) {
    cJSON *p = ptz_cfg();
    cJSON *arr = p ? cJSON_GetObjectItem(p, "priority") : NULL;
    if (!arr || !cJSON_IsArray(arr)) return -1;
    int i = 0;
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, arr) {
        if (cJSON_IsString(item) && item->valuestring &&
            strcmp(item->valuestring, label) == 0)
            return i;
        i++;
    }
    return -1;
}

/* ------------------------------------------------- async VAPIX sender
 * Steering used to issue its VAPIX call inline, which meant a blocking HTTP
 * round trip on the GLib main thread on every tick. That was tolerable at
 * 1 Hz and is not at the higher tick rates this version runs, so commands go
 * to this thread instead.
 *
 * The mailbox holds exactly one command and the newest overwrites whatever
 * is waiting: if a tick is still in flight, the right thing to send next is
 * the latest aim point, never a backlog of stale ones. ACAP_VAPIX_Get is
 * called only from here (the PTZ support probe runs before this starts), so
 * it still only ever runs on one thread. */
static pthread_mutex_t cmd_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  cmd_cond;     /* monotonic, set up in ptz_sender_start */
static char            cmd_pending[256];
static int             cmd_has = 0;
static pthread_t       cmd_thread;
static volatile int    cmd_run = 0;

/* ------------------------------------------------------- manual override
 * HeavyX steps aside when a person moves the camera. The PTZ control queue
 * cannot do this for us: an ACAP's VAPIX service account is admin-level, so
 * in the queue it outranks every Operator and ties with -- and, commanding
 * several times a second, permanently outlasts -- a human Administrator.
 * So we detect it instead: we know when we last commanded the head, and we
 * read where it actually is twice a second. Movement we did not ask for is
 * someone else, and we hold off until they have been quiet for a while.
 *
 * All of this state is main-thread only, except the request/publish pair
 * under hold_lock, which is how the HTTP thread asks for a pause. */
static gint64 last_cmd_us = 0, last_zoom_cmd_us = 0;
static int    last_cmd_spd = 30;
static gint64 manual_until_us = 0;
static int    manual_was = 0;
static char   manual_reason[48] = "";
static pthread_mutex_t hold_lock = PTHREAD_MUTEX_INITIALIZER;
static int    hold_req_pending = 0;
static double hold_req_seconds = 0;
static double hold_pub_remaining = 0;
static char   hold_pub_reason[48] = "";

/* Where the head is actually pointing, refreshed by the sender thread.
 * The work zone is defined in absolute degrees, so steering has to know the
 * real position -- but querying it is an HTTP round trip, which must not
 * happen on the main loop. The sender thread is already here and idle between
 * commands, so it polls on its timed wait and caches the result. */
static pthread_mutex_t pos_lock = PTHREAD_MUTEX_INITIALIZER;
static double  pos_pan = 0, pos_tilt = 0, pos_zoom = 0;
static int     pos_valid = 0;
#define POS_MAX_AGE_US (3 * G_USEC_PER_SEC)   /* polled at ~2 Hz */
#define WIDE_ZOOM 50                          /* 1 is full wide, out of 9999 */
static gint64  pos_ts = 0;
static unsigned pos_seq = 0;   /* bumps per sample; manual-move detection */

static void ptz_poll_position(void) {
    char *r = ACAP_VAPIX_Get("com/ptz.cgi?query=position&camera=1");
    if (!r) return;
    double p = 0, t = 0, z = 0;
    int got = 0;
    for (char *line = r; line && *line; ) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        if      (sscanf(line, "pan=%lf",  &p) == 1) got |= 1;
        else if (sscanf(line, "tilt=%lf", &t) == 1) got |= 2;
        else if (sscanf(line, "zoom=%lf", &z) == 1) got |= 4;
        line = nl ? nl + 1 : NULL;
    }
    if ((got & 3) == 3) {            /* pan and tilt are the ones we steer on */
        pthread_mutex_lock(&pos_lock);
        pos_pan = p; pos_tilt = t; pos_zoom = z;
        pos_valid = 1;
        pos_ts = g_get_monotonic_time();
        pos_seq++;
        pthread_mutex_unlock(&pos_lock);
    }
    free(r);
}

/* The newest position, or 0 when there is none recent enough to act on. */
static int position(double *pan, double *tilt, double *zoom) {
    pthread_mutex_lock(&pos_lock);
    int ok = pos_valid && g_get_monotonic_time() - pos_ts < POS_MAX_AGE_US;
    *pan = pos_pan; *tilt = pos_tilt; *zoom = pos_zoom;
    pthread_mutex_unlock(&pos_lock);
    return ok;
}

/* mechanical-PTZ probe, verified against real devices:
 *   P3408-VE fixed dome:  PTZ=yes, DigitalPTZ=yes  -> NOT supported
 *   Q6355-LE real PTZ:    PTZ=yes, DigitalPTZ=no   -> supported
 * DigitalPTZ=yes means the "PTZ" is digital crop emulation.
 * Returns 0 if the camera did not answer, which happens when the app starts
 * before the web server at boot. */
static int ptz_probe(void) {
    char *r = ACAP_VAPIX_Get("param.cgi?action=list&group=Properties.PTZ");
    if (!r) return 0;
    static int tries = 0;
    int answered = strstr(r, ".PTZ.PTZ=") != NULL || ++tries > 20;
    ptz_supported = strstr(r, ".PTZ.PTZ=yes") != NULL &&
                    strstr(r, ".DigitalPTZ=yes") == NULL;
    free(r);
    if (!answered) return 0;         /* parameters not loaded yet */
    ACAP_STATUS_SetBool("ptz", "supported", ptz_supported);
    return 1;
}
static int probed = 0;

static void *ptz_sender_main(void *arg) {
    (void)arg;
    gint64 next_probe = 0;
    for (;;) {
        char local[256];
        int have_cmd = 0;
        pthread_mutex_lock(&cmd_lock);
        while (cmd_run && !cmd_has) {
            /* Timed, so an idle sender still refreshes the position cache
             * roughly once a second instead of sleeping until a command. */
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ts.tv_nsec += 500L * 1000 * 1000;   /* ~2 Hz idle position poll */
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
            if (pthread_cond_timedwait(&cmd_cond, &cmd_lock, &ts) == ETIMEDOUT)
                break;
        }
        if (!cmd_run && !cmd_has) {
            pthread_mutex_unlock(&cmd_lock);
            break;
        }
        if (cmd_has) {
            snprintf(local, sizeof(local), "%s", cmd_pending);
            cmd_has = 0;
            have_cmd = 1;
        }
        pthread_mutex_unlock(&cmd_lock);

        if (have_cmd) {
            char url[320];
            snprintf(url, sizeof(url), "com/ptz.cgi?%s&camera=1", local);
            char *r = ACAP_VAPIX_Get(url);
            free(r);
        }
        if (!probed && g_get_monotonic_time() >= next_probe) {
            next_probe = g_get_monotonic_time() + 15 * G_USEC_PER_SEC;
            probed = ptz_probe();
            if (probed)
                syslog(LOG_INFO, "ptz: camera answered, supported=%d", ptz_supported);
        }
        /* After a move, and on every idle timeout, refresh where we are. */
        if (ptz_supported)
            ptz_poll_position();
    }
    return NULL;
}

static void ptz_sender_start(void) {
    if (cmd_run) return;
    if (probed && !ptz_supported) return;   /* fixed camera: nothing to send */
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&cmd_cond, &attr);
    pthread_condattr_destroy(&attr);
    cmd_run = 1;
    if (pthread_create(&cmd_thread, NULL, ptz_sender_main, NULL) != 0) {
        cmd_run = 0;
        syslog(LOG_ERR, "ptz: failed to start command thread - steering disabled");
    }
}

static void ptz_sender_stop(void) {
    if (!cmd_run) return;
    pthread_mutex_lock(&cmd_lock);
    cmd_run = 0;
    pthread_cond_broadcast(&cmd_cond);
    pthread_mutex_unlock(&cmd_lock);
    pthread_join(cmd_thread, NULL);
}

/* Speed for a correction, given how far off centre the target is.
 *
 * One speed cannot serve both jobs. Slow enough to look smooth while nudging
 * a centred machine is far too slow to haul the lens back after a target
 * reappears across the frame -- at speed 30 (~2 deg/s) a 20 degree slew takes
 * ten seconds. So speed scales with the error: gentle in the middle where
 * most of the work happens, quick out at the edges where the alternative is
 * losing the target.
 *
 * The zone speeds are percentages of moveSpeed, not absolute values, so the
 * single slider still raises or lowers the whole response together and the
 * percentages only change its shape.
 *
 * err is hypot(ex, ey) in normalised frame units, so 0.5 is a corner. */
static int speed_for_error(double err) {
    int base = (int)cfg_num("moveSpeed", 30);
    if (base < 1)   base = 1;
    if (base > 100) base = 100;

    double near_edge = cfg_num("zoneNearEdge", 0.10);
    double mid_edge  = cfg_num("zoneMidEdge",  0.25);
    double pct;
    if (err < near_edge)      pct = cfg_num("zoneNearPct", 35);
    else if (err < mid_edge)  pct = cfg_num("zoneMidPct",  65);
    else                      pct = cfg_num("zoneFarPct", 100);

    int spd = (int)(base * pct / 100.0 + 0.5);
    if (spd < 1)   spd = 1;
    if (spd > 100) spd = 100;
    return spd;
}

static void vapix_ptz_spd(const char *params, int spd) {
    if (!cmd_run) return;
    /* Belt and braces: the tick already stops before steering while a person
     * has the camera, but nothing may slip a command out underneath them. */
    if (manual_until_us && g_get_monotonic_time() < manual_until_us) return;
    if (spd < 1)   spd = 1;
    if (spd > 100) spd = 100;
    /* Our own command history is what makes other people's movement visible:
     * motion soon after one of these is ours, motion long after is not.
     * "zoom" covers areazoom, rzoom and the park move. */
    last_cmd_us = g_get_monotonic_time();
    last_cmd_spd = spd;
    if (strstr(params, "zoom")) last_zoom_cmd_us = last_cmd_us;
    /* Appended on the main thread, where reading the settings cJSON is safe.
     * The camera defaults to speed=0 (unset) = full rate: measured ~6.9 deg/s,
     * against ~0.56 deg/s at speed=10. */
    pthread_mutex_lock(&cmd_lock);
    snprintf(cmd_pending, sizeof(cmd_pending), "%s&speed=%d", params, spd);
    cmd_has = 1;
    pthread_cond_signal(&cmd_cond);
    pthread_mutex_unlock(&cmd_lock);
}

/* Default speed, for commands with no meaningful error (zoom, park, widen). */
static void vapix_ptz(const char *params) {
    vapix_ptz_spd(params, (int)cfg_num("moveSpeed", 30));
}

/* Keeps the log handle open across ticks. The old version did a stat, an
 * fopen and an fclose on every tick, which is three syscalls per tick wasted
 * on the main thread -- affordable at 1 Hz, not at the rate this version
 * ticks. The size check now runs occasionally rather than every time. */
static FILE *log_fp = NULL;
static int   log_since_check = 0;

/* ------------------------------------------------------- work zone (AOI)
 * The zone is an arc of pan plus a range of tilt, in the camera's own
 * absolute degrees -- not a box on the image. A box drawn on the video is in
 * pixels, and pixels point somewhere else the moment the head turns, so it
 * cannot express "only watch this part of the site".
 *
 * Pan is circular and this site sits near the +/-180 seam (observed around
 * -175), so every pan comparison goes through wrap-safe helpers. Tilt is a
 * plain bounded range and needs none of that. */
static cJSON *zone_cfg(void) {
    cJSON *s = ACAP_Get_Config("settings");
    return s ? cJSON_GetObjectItem(s, "ptz_zone") : NULL;
}

static double zcfg_num(const char *name, double fallback) {
    cJSON *z = zone_cfg();
    cJSON *i = z ? cJSON_GetObjectItem(z, name) : NULL;
    return i ? i->valuedouble : fallback;
}

static int zone_enabled(void) {
    cJSON *z = zone_cfg();
    return z && cJSON_IsTrue(cJSON_GetObjectItem(z, "enabled"));
}

static double ang_wrap360(double a) {
    a = fmod(a, 360.0);
    if (a < 0) a += 360.0;
    return a;
}

/* Degrees travelled going clockwise (increasing pan) from a to b. */
static double ang_cw(double a, double b) { return ang_wrap360(b - a); }

/* Is pan x inside the arc that runs clockwise from lo to hi? */
static int pan_in_zone(double x, double lo, double hi) {
    if (hi - lo >= 359.9)          /* configured full circle: no restriction */
        return 1;
    return ang_cw(lo, x) <= ang_cw(lo, hi);
}

/* Would panning in direction ex (> 0 = clockwise) leave the zone? Inside it,
 * that is being within marg of the edge ahead. Outside it -- the head coasted
 * over the line, or someone left it there -- only the way back in is open.
 * Testing the distance to the edge alone let go again the moment it was
 * crossed, because measured clockwise the edge was then ~360 degrees away. */
static int pan_blocked(double ex, double pan, double lo, double hi, double marg) {
    if (hi - lo >= 359.9 || ex == 0) return 0;
    if (pan_in_zone(pan, lo, hi))
        return ex > 0 ? ang_cw(pan, hi) <= marg : ang_cw(lo, pan) <= marg;
    int past_hi = ang_cw(hi, pan) <= ang_cw(pan, lo);
    return past_hi ? ex > 0 : ex < 0;
}

static void log_tick(const char *fmt, ...) {
    int max_kb = (int)cfg_num("logMaxKB", 1024);
    if (max_kb <= 0) return;

    char path[512], old[512];
    snprintf(path, sizeof(path), "%s%s", ACAP_FILE_AppPath(), LOG_PATH);
    snprintf(old, sizeof(old), "%s%s", ACAP_FILE_AppPath(), LOG_PATH_OLD);

    if (log_fp && ++log_since_check >= 200) {
        log_since_check = 0;
        long sz = ftell(log_fp);
        if (sz > (long)max_kb * 1024) {
            fclose(log_fp);
            log_fp = NULL;
            rename(path, old);
        }
    }
    if (!log_fp) {
        log_fp = fopen(path, "a");
        if (!log_fp) return;
    }

    fprintf(log_fp, "{\"t\":%ld,", (long)time(NULL));
    va_list ap;
    va_start(ap, fmt);
    vfprintf(log_fp, fmt, ap);
    va_end(ap);
    fputs("}\n", log_fp);
    /* Flushed, not closed: the tracking endpoint reads this file live. */
    fflush(log_fp);
}

/* The log lives on the camera's flash and is flushed per line, so the routine
 * lines are limited: once a second while tracking, every 10 s while idle.
 * At the 5 Hz tick rate it was over 20 MB a day, most of it "no target", and
 * the size cap then left only minutes of history. */
static int log_due(double now, double every) {
    static double last = -1e9;
    if (now - last < every) return 0;
    last = now;
    return 1;
}

/* GET /local/heavyx/tracking[?old=1] — stream the JSONL tick log.
 * Read-only (GET side-effect-free per the ACAP standards). */
static void HTTP_ENDPOINT_tracking(ACAP_HTTP_Response response,
                                   const ACAP_HTTP_Request request) {
    const char *method = ACAP_HTTP_Get_Method(request);
    if (method && strcmp(method, "GET") != 0) {
        ACAP_HTTP_Respond_Error(response, 405, "GET only");
        return;
    }
    char *old = (char *)ACAP_HTTP_Request_Param(request, "old");
    char path[512];
    snprintf(path, sizeof(path), "%s%s", ACAP_FILE_AppPath(),
             (old && old[0] == '1') ? LOG_PATH_OLD : LOG_PATH);
    free(old);
    FILE *f = fopen(path, "rb");
    if (!f) {
        ACAP_HTTP_Respond_Error(response, 404, "no tracking log yet");
        return;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    /* The log is append-only and the recent ticks are what matter, so serve
     * the tail. */
    const long TAIL_MAX = 192 * 1024;
    long off = (sz > TAIL_MAX) ? (sz - TAIL_MAX) : 0;
    fseek(f, off, SEEK_SET);
    if (off > 0) {
        int ch;   /* resync to the next line start so we never emit a partial record */
        while ((ch = fgetc(f)) != EOF && ch != '\n') { }
        off = ftell(f);
    }
    sz -= off;
    if (sz <= 0) { fclose(f); ACAP_HTTP_Respond_Text(response, ""); return; }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); ACAP_HTTP_Respond_Error(response, 500, "oom"); return; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = 0;
    ACAP_HTTP_Respond_Text(response, buf);
    free(buf);
}

static void set_tracking(int on, const char *label) {
    if (on != tracking_state) {
        tracking_state = on;
        ACAP_EVENTS_Fire_State("tracking", on);
    }
    ACAP_STATUS_SetString("ptz", "state",
                          !ptz_supported ? "unsupported" :
                          !cfg_bool("enabled", 0) ? "disabled" :
                          on ? "tracking" : "searching");
    ACAP_STATUS_SetString("ptz", "target", on && label ? label : "");
}

static int    det_seq = -1, det_hits = 0;
static double det_pan = 0, det_tilt = 0, det_zoom = 0;
static gint64 det_ts = 0;
static int    coasting = 0;          /* the head is still finishing our last move */
static int    last_pan_up = -1;      /* which way that was; -1 = no pan asked for */
static double began_pan = 0, began_tilt = 0;   /* first unexplained step, see below */
/* Parking is one command for a long way home. Until the head has stopped (or
 * had ample time) movement is ours as long as it gets nearer. */
static gint64 parking_until_us = 0;
static int    parking_still = 0;
static double parking_left = 0, parking_zoom_left = 0;

static void enter_manual(gint64 now_us, const char *why, double hold_s) {
    if (hold_s <= 0) return;
    gint64 until = now_us + (gint64)(hold_s * G_USEC_PER_SEC);
    if (until > manual_until_us) manual_until_us = until;   /* extend, never shorten */
    snprintf(manual_reason, sizeof(manual_reason), "%s", why);
    if (!manual_was) {
        manual_was = 1;
        /* A steering command may still be sitting in the mailbox; drop it so
         * it cannot fire after the person has taken over. */
        pthread_mutex_lock(&cmd_lock);
        cmd_has = 0;
        pthread_mutex_unlock(&cmd_lock);
        syslog(LOG_INFO, "ptz: manual control (%s) - steering held %.0fs", why, hold_s);
        log_tick("\"event\":\"manual_hold\",\"reason\":\"%s\"", why);
    }
}

/* When we last asked for movement along each axis (pan, tilt), by direction
 * (0 = decreasing, 1 = increasing). */
static gint64 aimed_us[2][2];
/* Whether the head really turns the way we expect a correction to turn it:
 * goes up each time it does and down when it does not. A camera mounted upside
 * down turns the other way, and there the direction rules must not apply. */
static int aim_trust[2];
#define AIM_TRUST_MAX 10
#define AIM_TRUST_MIN 3
#define AIM_WINDOW_US ((gint64)(1.5 * G_USEC_PER_SEC))

/* Correcting towards the target ends any parking move. */
static void note_aim(double ex, double ey) {
    gint64 now = g_get_monotonic_time();
    parking_until_us = 0;
    last_pan_up = ex == 0 ? -1 : ex > 0;
    if (ex != 0) aimed_us[0][ex > 0] = now;
    if (ey != 0) aimed_us[1][ey < 0] = now;      /* target low -> tilt decreases */
    /* Looking steeply down, a correction along one axis moves the other one a
     * little as well, in either direction: say nothing about the smaller. */
    if (fabs(ex) < fabs(ey)) aimed_us[0][0] = aimed_us[0][1] = now;
    if (fabs(ey) < fabs(ex)) aimed_us[1][0] = aimed_us[1][1] = now;
}

static int aimed(int axis, int up, gint64 now_us) {
    return now_us - aimed_us[axis][up] <= AIM_WINDOW_US;
}

/* Did the head move against everything we asked of this axis recently? That is
 * what a person panning away from the target looks like: we keep correcting
 * towards it, so "did we command anything lately" always said the movement was
 * ours, and we pulled against the joystick for as long as the target was in
 * view. Also learns, from our own moves, which way this camera turns. */
static int against_us(int axis, double moved, gint64 now_us) {
    if (fabs(moved) <= 0.15) return 0;
    int up = moved > 0;
    int same = aimed(axis, up, now_us), opposite = aimed(axis, !up, now_us);
    if (same == opposite) return 0;              /* both ways, or neither: no telling */
    if (same) {
        if (aim_trust[axis] < AIM_TRUST_MAX) aim_trust[axis]++;
        return 0;
    }
    int trusted = aim_trust[axis] >= AIM_TRUST_MIN && fabs(moved) > 0.3;
    if (aim_trust[axis] > -AIM_TRUST_MAX) aim_trust[axis]--;
    return trusted;
}

/* A preset recall or a fast joystick covers more between two samples than any
 * correction of ours: 100 is about 7 deg/s. One sample is then enough, and has
 * to be, because the head may already have stopped by the next. */
static int jumped(int axis, double moved, double dt, gint64 now_us) {
    return fabs(moved) > fmax(4, 9 * dt) && aim_trust[axis] > -AIM_TRUST_MIN &&
           !(aimed(axis, moved > 0, now_us) && !aimed(axis, moved < 0, now_us));
}

static double home_distance(double pan, double tilt) {
    double d = ang_cw(pan, zcfg_num("homePan", 0));
    if (d > 180) d = 360 - d;
    return hypot(d, tilt - zcfg_num("homeTilt", -10));
}

/* Compare the newest position sample with the previous one:
 *   zoom changed, and we have not zoomed recently       -> a person (we zoom
 *                                                          rarely and rate-limited)
 *   pan/tilt moved, and we have not commanded recently  -> a person, unless the
 *                                                          head is still finishing
 *                                                          our last move
 *   pan/tilt moved against what we asked for            -> a person
 *   pan/tilt jumped                                     -> a person
 * All but the first and last need two samples running. "Recently" stretches
 * at low speeds, where our own moves take longer. */
static void detect_manual(gint64 now_us) {
    pthread_mutex_lock(&pos_lock);
    int pv = pos_valid;
    int seq = (int)pos_seq;
    double cp = pos_pan, ct = pos_tilt, cz = pos_zoom;
    gint64 ts = pos_ts;
    pthread_mutex_unlock(&pos_lock);
    if (!pv || seq == det_seq) return;

    if (det_seq >= 0 && cfg_bool("manualDetect", 1)) {
        double dt = fmax(0.02, (ts - det_ts) / 1e6);
        double dpan = ang_cw(det_pan, cp);           /* wrap-safe, this site is at +/-180 */
        if (dpan > 180.0) dpan -= 360.0;
        double dtilt = ct - det_tilt, dzoom = cz - det_zoom;
        int moved_pt = fabs(dpan) > 0.2 || fabs(dtilt) > 0.2;
        int moved_z  = fabs(dzoom) > 20.0;
        double hold_s = cfg_num("manualHoldSeconds", 60);

        double base  = cfg_num("manualQuietSeconds", 2.5);
        double scale = (last_cmd_spd > 0 && last_cmd_spd < 20) ? 20.0 / last_cmd_spd : 1.0;
        gint64 quiet_us   = (gint64)(base * scale * G_USEC_PER_SEC);
        gint64 z_quiet_us = quiet_us + 2 * G_USEC_PER_SEC;
        gint64 since = now_us - last_cmd_us;

        if (parking_until_us) {
            double left = home_distance(cp, ct);
            double zoom_left = fabs(cz - fmax(1, zcfg_num("homeZoom", 1)));
            int away = left > parking_left + 0.3 || zoom_left > parking_zoom_left + 20;
            parking_left = left;
            parking_zoom_left = zoom_left;
            det_hits = away ? det_hits + 1 : 0;
            parking_still = (moved_pt || moved_z) ? 0 : parking_still + 1;
            if (det_hits >= 2) {
                parking_until_us = 0;
                enter_manual(now_us, "moved while parking", hold_s);
            } else if ((now_us > parking_until_us && parking_still) ||
                       now_us > parking_until_us + 60 * G_USEC_PER_SEC ||
                       (parking_still >= 4 && since > quiet_us)) {
                parking_until_us = 0;
                coasting = 0;
                if (left > 2) {                      /* did not get there: try again later */
                    park_done = 0;
                    last_seen = now_us / 1e6;
                }
            }
        } else {
            /* Our own move can outlast the window: steeply down, a small
             * correction is a long way round. It is still ours while it goes
             * on without a pause, the way we asked, no faster than we asked. */
            int like_ours = hypot(dpan, dtilt) <= 0.1 * last_cmd_spd * dt + 0.3 &&
                            (fabs(dpan) <= 0.2 || last_pan_up < 0 || (dpan > 0) == last_pan_up ||
                             aim_trust[0] < AIM_TRUST_MIN);
            if (since <= quiet_us) coasting = 1;
            else if (!moved_pt || !like_ours || since > 45 * G_USEC_PER_SEC) coasting = 0;

            int against = against_us(0, dpan, now_us) | against_us(1, dtilt, now_us);
            if (moved_z && now_us - last_zoom_cmd_us > z_quiet_us) {
                enter_manual(now_us, "zoom changed", hold_s);
                det_hits = 0;
            } else if (jumped(0, dpan, dt, now_us) || jumped(1, dtilt, dt, now_us)) {
                enter_manual(now_us, "pan/tilt moved", hold_s);
                det_hits = 0;
            } else if (moved_pt && (!coasting || against ||
                                    /* It began while we were idle and goes on the same
                                     * way. That we have started to correct since does
                                     * not make it ours. */
                                    (dpan * began_pan > 0.04 && !aimed(0, dpan > 0, now_us)) ||
                                    (dtilt * began_tilt > 0.04 && !aimed(1, dtilt > 0, now_us)))) {
                began_pan = began_tilt = 0;
                if (++det_hits >= 2) enter_manual(now_us, "pan/tilt moved", hold_s);
                else if (!coasting) { began_pan = dpan; began_tilt = dtilt; }
            } else {
                det_hits = 0;
                began_pan = began_tilt = 0;
            }
        }
    }
    det_seq = seq;
    det_ts = ts;
    det_pan = cp; det_tilt = ct; det_zoom = cz;
}

/* POST /local/heavyx/ptzhold?seconds=N  -- hold steering N s (0 = resume now).
 * GET  /local/heavyx/ptzhold            -- current hold state, side-effect free.
 * For a VMS button or an Axis event rule that wants a deterministic pause
 * instead of relying on detection. Runs on the HTTP thread, so it only posts
 * a request; the tick applies it on the main thread. */
static void HTTP_ENDPOINT_ptzhold(ACAP_HTTP_Response response,
                                  const ACAP_HTTP_Request request) {
    const char *method = ACAP_HTTP_Get_Method(request);
    if (method && strcmp(method, "POST") == 0) {
        char *sec = (char *)ACAP_HTTP_Request_Param(request, "seconds");
        double v = sec ? atof(sec) : 300.0;
        free(sec);
        if (!(v >= 0)) v = 0;            /* also catches "nan" */
        if (v < 0) v = 0;
        if (v > 86400) v = 86400;
        pthread_mutex_lock(&hold_lock);
        hold_req_pending = 1;
        hold_req_seconds = v;
        pthread_mutex_unlock(&hold_lock);
    } else if (method && strcmp(method, "GET") != 0) {
        ACAP_HTTP_Respond_Error(response, 405, "GET or POST");
        return;
    }
    cJSON *o = cJSON_CreateObject();
    pthread_mutex_lock(&hold_lock);
    cJSON_AddBoolToObject(o, "held", hold_pub_remaining > 0);
    cJSON_AddNumberToObject(o, "remaining", hold_pub_remaining);
    cJSON_AddStringToObject(o, "reason", hold_pub_reason);
    cJSON_AddBoolToObject(o, "requested", hold_req_pending);
    pthread_mutex_unlock(&hold_lock);
    ACAP_HTTP_Respond_JSON(response, o);
    cJSON_Delete(o);   /* Respond_JSON prints but does not take ownership */
}

static void publish_hold(double remaining, const char *reason) {
    pthread_mutex_lock(&hold_lock);
    hold_pub_remaining = remaining;
    snprintf(hold_pub_reason, sizeof(hold_pub_reason), "%s", reason ? reason : "");
    pthread_mutex_unlock(&hold_lock);
}

/* ------------------------------------------------------------------ tick */
static gboolean ptz_tick(gpointer data) {
    (void)data;
    tick_count++;
    ACAP_STATUS_SetNumber("ptz", "ticks", tick_count);

    /* Publish where the head is pointing. The UI's "set this edge" buttons
     * read these, so the installer aims the camera and captures the bearing
     * instead of working out degrees by hand. */
    {
        pthread_mutex_lock(&pos_lock);
        int pv = pos_valid; double cp = pos_pan, ct = pos_tilt, cz = pos_zoom;
        pthread_mutex_unlock(&pos_lock);
        if (pv) {
            ACAP_STATUS_SetNumber("ptz", "pan", cp);
            ACAP_STATUS_SetNumber("ptz", "tilt", ct);
            ACAP_STATUS_SetNumber("ptz", "zoom", cz);
            ACAP_STATUS_SetBool("ptz", "inZone",
                zone_enabled()
                    ? (pan_in_zone(cp, zcfg_num("panMin", -180), zcfg_num("panMax", 180)) &&
                       ct >= zcfg_num("tiltMin", -90) && ct <= zcfg_num("tiltMax", 20))
                    : 1);
        }
    }

    /* Keep the published priority list in sync with live settings (the UI
     * edits it at runtime; a stale init-time snapshot misleads monitoring),
     * but only republish when it actually changes.
     *
     * This was a leak of ~1.5 KB per tick. ACAP_STATUS_SetObject duplicates
     * whatever it is handed and never takes ownership, so the duplicate built
     * here was dropped on the floor every single tick. At the original 1 Hz it
     * was slow enough to go unnoticed; raising the tick rate scaled it to
     * ~18 MB/hour -- measured over a 2.5 h watch, heap 3 MB -> 49 MB, dead
     * linear. The list only changes when someone edits it, so comparing is
     * far cheaper than republishing, and the common path allocates nothing
     * that is not freed. */
    cJSON *pcfg = ptz_cfg();
    cJSON *prio_now = pcfg ? cJSON_GetObjectItem(pcfg, "priority") : NULL;
    {
        char *prio_str = prio_now ? cJSON_PrintUnformatted(prio_now) : NULL;
        const char *cmp = prio_str ? prio_str : "[]";
        if (strcmp(cmp, prio_published) != 0) {
            snprintf(prio_published, sizeof(prio_published), "%s", cmp);
            cJSON *pub = prio_now ? cJSON_Duplicate(prio_now, 1)
                                  : cJSON_CreateArray();
            ACAP_STATUS_SetObject("ptz", "priority", pub);
            cJSON_Delete(pub);   /* SetObject stored its own copy */
        }
        free(prio_str);
    }

    /* ---- manual override: requests first, then detection, then the hold.
     * Requests are taken even while steering is off; left pending, one would
     * take effect whenever steering was next switched on. */
    gint64 now_us = g_get_monotonic_time();
    {
        int pend; double secs;
        pthread_mutex_lock(&hold_lock);
        pend = hold_req_pending; secs = hold_req_seconds; hold_req_pending = 0;
        pthread_mutex_unlock(&hold_lock);
        if (pend) {
            if (secs <= 0) {
                manual_until_us = 0;            /* resume now */
            } else {
                manual_until_us = 0;            /* an explicit pause sets, not extends */
                enter_manual(now_us, "paused by request", secs);
            }
        }
    }

    if (!ptz_supported || !cfg_bool("enabled", 0)) {
        set_tracking(0, NULL);
        det_seq = -1;   /* re-baseline: the head may be moved while we are off */
        parking_until_us = 0;
        last_seen = 0;
        double left = manual_until_us > now_us ? (manual_until_us - now_us) / 1e6 : 0;
        publish_hold(left, left > 0 ? manual_reason : "");
        return G_SOURCE_CONTINUE;
    }
    /* The clock for "lost" starts when steering does. It used to start with
     * the first target, so after a restart on an empty scene the camera stayed
     * zoomed in on nothing for good. */
    if (!last_seen) last_seen = now_us / 1e6;
    detect_manual(now_us);
    if (manual_until_us && now_us < manual_until_us) {
        double rem = (manual_until_us - now_us) / 1e6;
        set_tracking(0, NULL);
        ACAP_STATUS_SetString("ptz", "state", "manual");
        ACAP_STATUS_SetNumber("ptz", "manualRemaining", rem);
        ACAP_STATUS_SetString("ptz", "manualReason", manual_reason);
        ACAP_STATUS_SetString("ptz", "lastCmd", "none (manual hold)");
        char line[96];
        snprintf(line, sizeof(line), "HeavyX: MANUAL - resumes in %.0fs", rem);
        OVERLAY_SetStats(line);
        publish_hold(rem, manual_reason);
        return G_SOURCE_CONTINUE;
    }
    if (manual_was) {
        /* Resume from wherever the person left the camera. Treat the target
         * as just seen, so the loss logic does not immediately widen or park
         * over a framing someone chose on purpose. */
        manual_was = 0;
        manual_until_us = 0;
        det_seq = -1; det_hits = 0;
        last_seen = now_us / 1e6;
        ema_init = 0;
        zoomout_steps = 0;
        park_done = 0;
        ACAP_STATUS_SetNumber("ptz", "manualRemaining", 0);
        ACAP_STATUS_SetString("ptz", "manualReason", "");
        publish_hold(0, "");
        syslog(LOG_INFO, "ptz: manual hold over - steering resumed");
        log_tick("\"event\":\"manual_resume\"");
    }

    /* snapshot freshness */
    double age = (g_get_monotonic_time() - latest_ts) / 1e6;
    int n = age <= SNAPSHOT_MAX_AGE ? latest_n : 0;

    int min_conf = (int)cfg_num("minConfidence", 40);
    double now = now_us / 1e6;
    double sticky_s = cfg_num("stickySeconds", 5);

    /* Selection: best by priority rank (tie-break on area), with the sticky
     * target preferred only while nothing better-ranked is in view.
     *
     * The previous version let the sticky pass win outright, which inverted
     * priority whenever the current target blinked: one frame without the
     * excavator handed the lock to a rank-4 "truck", and the excavator then
     * had to wait out stickySeconds to get it back. The camera visibly
     * alternated between the two every few seconds, and because every switch
     * resets the EMA it threw away the smoothing each time. Holding the
     * sticky only against equal-or-worse ranks keeps its real job -- damping
     * churn between comparable targets -- without letting it override
     * priority. */
    det_t *best = NULL;
    int best_rank = 9999;
    int keep_sticky = sticky[0] && (now - sticky_since) < sticky_s;
    det_t *stick_det = NULL;
    int stick_rank = 9999;

    for (int i = 0; i < n; i++) {
        if (latest[i].conf < min_conf) continue;
        int r = priority_rank(latest[i].label);
        if (r < 0) continue;
        double area = latest[i].w * latest[i].h;
        if (!best || r < best_rank ||
            (r == best_rank && area > best->w * best->h)) {
            best = &latest[i];
            best_rank = r;
        }
        if (keep_sticky && strcmp(latest[i].label, sticky) == 0 &&
            (!stick_det || area > stick_det->w * stick_det->h)) {
            stick_det = &latest[i];
            stick_rank = r;
        }
    }
    if (stick_det && stick_rank <= best_rank) {
        best = stick_det;
        best_rank = stick_rank;
    }

    if (!best) {
        /* Widen gradually instead of slamming to full wide. The old code sent
         * a single fixed rzoom=-2500, which bottomed the lens out: the target
         * then filled ~16% of frame, got harder to detect, and the next
         * dropout lasted longer than the one before -- the view pumped in and
         * out because the response to losing the target was making it worse.
         * Several small steps also give detection a chance to recover after
         * the first one, so most losses never widen far at all. */
        double loss_s  = cfg_num("lossZoomoutSeconds", 25);
        int    step    = (int)cfg_num("lossZoomoutStep", -700);
        int    max_st  = (int)cfg_num("lossZoomoutMaxSteps", 4);
        if (!park_done && now - last_seen > loss_s &&
            now - last_zoomout_at >= loss_s && zoomout_steps < max_st) {
            char p[64];
            snprintf(p, sizeof(p), "rzoom=%d", step);
            vapix_ptz(p);
            zoomout_steps++;
            last_zoomout_at = now;
            syslog(LOG_INFO, "ptz: target lost %lds — widening (step %d/%d)",
                   (long)(now - last_seen), zoomout_steps, max_st);
            log_tick("\"event\":\"lost_zoomout\",\"dets\":%d,\"step\":%d", n, zoomout_steps);
            snprintf(last_cmd_str, sizeof(last_cmd_str), "rzoom %d (lost)", step);
        } else {
            if (log_due(now, 10)) log_tick("\"event\":\"no_target\",\"dets\":%d", n);
            snprintf(last_cmd_str, sizeof(last_cmd_str), "none (no target)");
        }

        /* Park. Once a loss has gone on long enough, widening further is
         * pointless -- it just leaves the head pointing wherever the target
         * was last seen, at full wide. With a work zone configured there is a
         * known good place to wait instead, so go there once and sit still.
         * park_done keeps it to a single move per loss, not one per tick. */
        if (zone_enabled() && cJSON_IsTrue(cJSON_GetObjectItem(zone_cfg(), "parkEnabled"))) {
            double park_after = zcfg_num("returnSeconds", 120);
            if (!park_done && now - last_seen > park_after) {
                char p[160];
                snprintf(p, sizeof(p), "pan=%.2f&tilt=%.2f&zoom=%d",
                         zcfg_num("homePan", 0), zcfg_num("homeTilt", -10),
                         (int)zcfg_num("homeZoom", 1));
                double cp, ct, cz, dist = 180;
                if (position(&cp, &ct, &cz)) {
                    double dp = ang_cw(cp, zcfg_num("homePan", 0));
                    if (dp > 180) dp = 360 - dp;
                    dist = fmax(dp, fabs(ct - zcfg_num("homeTilt", -10)));
                }
                double spd = fmax(1, fmin(100, cfg_num("moveSpeed", 30)));
                vapix_ptz(p);
                /* ~0.06 deg/s per unit of speed, measured; 0.05 to be generous */
                parking_until_us = now_us + (gint64)((dist / (0.05 * spd) + 5) * G_USEC_PER_SEC);
                parking_still = 0;
                parking_left = parking_zoom_left = 1e9;
                det_hits = 0;
                park_done = 1;
                syslog(LOG_INFO, "ptz: no target for %lds — parking at home",
                       (long)(now - last_seen));
                log_tick("\"event\":\"park\",\"dets\":%d", n);
                snprintf(last_cmd_str, sizeof(last_cmd_str), "park at home");
            }
        }
        /* Publish on this path too. It used to return without touching these,
         * so conf/sizePercent sat frozen at their last good values and the
         * status read "tracking, 92%" through an outage -- which is exactly
         * what made this bug so hard to see from the outside. */
        set_tracking(0, NULL);
        ACAP_STATUS_SetString("ptz", "lastCmd", last_cmd_str);
        ACAP_STATUS_SetNumber("ptz", "conf", 0);
        ACAP_STATUS_SetNumber("ptz", "sizePercent", 0);
        OVERLAY_SetStats("HeavyX: searching");
        ema_init = 0;
        return G_SOURCE_CONTINUE;
    }

    /* The target blinked: something it outranks is in view, but it was there
     * a moment ago. Single missed frames are routine, and turning to a lower
     * priority machine for each one swung the camera back and forth. */
    if (sticky[0] && strcmp(best->label, sticky) != 0 && now - last_seen < 1.0) {
        int rank = priority_rank(sticky);
        if (rank >= 0 && rank < best_rank) {
            ACAP_STATUS_SetString("ptz", "lastCmd", "none (waiting for target)");
            return G_SOURCE_CONTINUE;
        }
    }

    if (strcmp(best->label, sticky) != 0) {
        snprintf(sticky, sizeof(sticky), "%s", best->label);
        sticky_since = now;
        ema_init = 0;
        syslog(LOG_INFO, "ptz: tracking %s (%d%%)", best->label, best->conf);
    }
    last_seen = now;
    zoomout_steps = 0;   /* reacquired: the widening ladder starts over */
    park_done = 0;
    set_tracking(1, best->label);

    /* map RAW model-space box to video space */
    cJSON *modelCfg = ACAP_Get_Config("model");
    int vw = feed_model_w, vh = feed_model_h;
    const char *smode = "stretch";
    if (modelCfg) {
        cJSON *j;
        if ((j = cJSON_GetObjectItem(modelCfg, "videoWidth"))) vw = j->valueint;
        if ((j = cJSON_GetObjectItem(modelCfg, "videoHeight"))) vh = j->valueint;
        if ((j = cJSON_GetObjectItem(modelCfg, "scaleModeName")) && j->valuestring)
            smode = j->valuestring;
    }
    MAP_Transform map = MAP_Make(feed_model_w, feed_model_h, vw, vh, smode);
    double bx = MAP_X(&map, best->x), by = MAP_Y(&map, best->y);
    double bw = MAP_W(&map, best->w), bh = MAP_H(&map, best->h);

    /* EMA on normalized (video-space) center + size */
    double cx = (bx + bw / 2.0) / vw, cy = (by + bh / 2.0) / vh;
    double nw = bw / vw, nh = bh / vh;
    double alpha = cfg_num("emaAlpha", EMA_ALPHA_DEFAULT);
    if (alpha < 0.05) alpha = 0.05;
    if (alpha > 1.0) alpha = 1.0;
    if (!ema_init) {
        ema_cx = cx; ema_cy = cy; ema_w = nw; ema_h = nh;
        ema_init = 1;
    } else {
        ema_cx = alpha * cx + (1 - alpha) * ema_cx;
        ema_cy = alpha * cy + (1 - alpha) * ema_cy;
        ema_w  = alpha * nw + (1 - alpha) * ema_w;
        ema_h  = alpha * nh + (1 - alpha) * ema_h;
    }

    double margin = cfg_num("marginPercent", 33) / 100.0;
    if (margin < 0.10) margin = 0.10;
    if (margin > 0.90) margin = 0.90;
    double deadband = cfg_num("deadband", 0.07);
    double approach = cfg_num("approach", 0.33);

    double edge_px = 3 > 0.005 * vw ? 3 : 0.005 * vw;
    int edge = bx <= edge_px || by <= edge_px ||
               bx + bw >= vw - edge_px || by + bh >= vh - edge_px;

    double ex = ema_cx - 0.5, ey = ema_cy - 0.5;
    /* Kept before the soft wall can zero an axis, so speed banding still sees
     * the true distance from centre. */
    double ex_raw = ex, ey_raw = ey;
    double maxdim = ema_w > ema_h ? ema_w : ema_h;
    char cmd[64] = "none";
    int wall_x = 0, wall_y = 0;
    double cp, ct, cz;
    int pv = position(&cp, &ct, &cz);
    int at_wide = pv && cz <= WIDE_ZOOM;

    /* Soft wall. Verified on the camera: a target right of centre (ex > 0)
     * drives pan UP, and a target below centre (ey > 0) drives tilt DOWN.
     * At a boundary we zero only the offending axis and let the other keep
     * working, so the head slides along the edge instead of stopping dead.
     *
     * Deliberately a wall and not a snap-back: yanking the camera to the
     * nearest in-zone point would fight the target every tick and pump the
     * view exactly the way the old fixed zoom-out did. Here it simply stops,
     * the target walks out of frame, and the normal loss path takes over. */
    if (zone_enabled()) {
        if (pv) {
            double pmin = zcfg_num("panMin", -180), pmax = zcfg_num("panMax", 180);
            double tmin = zcfg_num("tiltMin", -90), tmax = zcfg_num("tiltMax", 20);
            if (tmin > tmax) { double t = tmin; tmin = tmax; tmax = t; }
            /* In a zone narrower than two margins both walls would hold */
            double marg = zcfg_num("edgeMargin", 2);
            double marg_t = fmin(marg, (tmax - tmin) / 4);
            if (pmax - pmin < 359.9) marg = fmin(marg, ang_cw(pmin, pmax) / 4);
            wall_x = pan_blocked(ex, cp, pmin, pmax, marg);
            wall_y = (ey > 0 && ct - tmin <= marg_t) || (ey < 0 && tmax - ct <= marg_t);
        } else {
            /* Cannot tell where the zone is relative to us: stay put. */
            wall_x = wall_y = 1;
        }
        if (wall_x) ex = 0;
        if (wall_y) ey = 0;
    }
    int walled = wall_x || wall_y;

    /* Some lenses report more than 1 at their widest: if the last zoom-out
     * changed nothing, this is it. */
    static double zoom_before_edge = -1;
    if (!edge) zoom_before_edge = -1;
    else if (pv && zoom_before_edge >= 0 && now - last_edge_zoom_at >= 1.5 &&
             cz > zoom_before_edge - 5)
        at_wide = 1;
    if (edge && !at_wide) {
        /* At full wide there is nothing left to zoom out, and what helps is
         * turning towards the target: this branch used to repeat a zoom-out
         * that did nothing while a machine sat half out of view.
         *
         * Rate-limited: the box can sit against an edge for many ticks, and
         * at the tick rates this version runs that would fire a burst of
         * zoom-outs for what is one event. One step, then wait and look. */
        int    estep     = (int)cfg_num("edgeZoomStep", -500);
        double edge_wait = cfg_num("edgeZoomSeconds", 2);
        if (now - last_edge_zoom_at >= edge_wait) {
            char p[64];
            snprintf(p, sizeof(p), "rzoom=%d", estep);
            vapix_ptz(p);
            last_edge_zoom_at = now;
            zoom_before_edge = pv ? cz : -1;
            snprintf(cmd, sizeof(cmd), "rzoom %d (edge)", estep);
        } else {
            snprintf(cmd, sizeof(cmd), "edge (waiting)");
        }
    } else if (hypot(ex, ey) > deadband) {
        int px = (int)((0.5 + approach * ex) * vw);
        int py = (int)((0.5 + approach * ey) * vh);
        char params[128];
        snprintf(params, sizeof(params),
                 "center=%d,%d&imagewidth=%d&imageheight=%d", px, py, vw, vh);
        /* Speed from how far off centre we are, not a fixed rate -- see
         * speed_for_error. The error used here is the pre-wall one, so a
         * target pulling against a zone edge does not quietly drop to the
         * slowest band just because its pan component was zeroed. */
        int spd = speed_for_error(hypot(ex_raw, ey_raw));
        vapix_ptz_spd(params, spd);
        note_aim(ex, ey);
        snprintf(cmd, sizeof(cmd), "center %d,%d @%d%s", px, py, spd,
                 walled ? " (zone edge)" : "");
    } else if (maxdim > margin * ZOOM_HI || maxdim < margin * ZOOM_LO) {
        /* Centering wants to run every tick; zoom does not. A zoom takes
         * real time on the lens, so issuing one per tick at the current rate
         * would stack commands and read as lurching. Pan often, zoom rarely. */
        double zoom_wait = cfg_num("zoomSeconds", 1.5);
        if (now - last_zoom_at >= zoom_wait) {
            double factor = sqrt(margin / (maxdim > 0.001 ? maxdim : 0.001));
            if (factor > ZOOM_STEP_MAX) factor = ZOOM_STEP_MAX;
            if (factor < ZOOM_STEP_MIN) factor = ZOOM_STEP_MIN;
            /* areazoom also centres on the point it is given, which walked the
             * head straight through the wall. On a walled axis zoom about the
             * middle of the picture instead, and only as far in as keeps the
             * off-centre target in view: losing it would start the widening. */
            if (wall_x) factor = fmin(factor, 0.47 / (fabs(ex_raw) + ema_w / 2 + 0.001));
            if (wall_y) factor = fmin(factor, 0.47 / (fabs(ey_raw) + ema_h / 2 + 0.001));
            int zoom_in = maxdim < margin * ZOOM_LO;
            if (zoom_in ? factor < 1.05 : at_wide) {
                snprintf(cmd, sizeof(cmd), zoom_in ? "none (zone edge)" : "none (full wide)");
            } else {
                char params[128];
                snprintf(params, sizeof(params),
                         "areazoom=%d,%d,%d&imagewidth=%d&imageheight=%d",
                         (int)((wall_x ? 0.5 : ema_cx) * vw), (int)((wall_y ? 0.5 : ema_cy) * vh),
                         (int)(factor * 100), vw, vh);
                vapix_ptz(params);
                note_aim(ex, ey);
                last_zoom_at = now;
                snprintf(cmd, sizeof(cmd), "areazoom %.2f%s", factor, walled ? " (zone edge)" : "");
            }
        } else {
            snprintf(cmd, sizeof(cmd), "zoom (waiting)");
        }
    }

    char stats[192];
    snprintf(stats, sizeof(stats), "HeavyX: %s %d%% size %.0f%%%s",
             best->label, best->conf, maxdim * 100, edge ? " CLIPPED" : "");
    OVERLAY_SetStats(stats);
    ACAP_STATUS_SetNumber("ptz", "conf", best->conf);
    ACAP_STATUS_SetNumber("ptz", "sizePercent", maxdim * 100);
    ACAP_STATUS_SetString("ptz", "lastCmd", cmd);

    if (log_due(now, 1)) log_tick("\"target\":\"%s\",\"conf\":%d,\"dets\":%d,"
             "\"raw\":[%.0f,%.0f,%.0f,%.0f],\"ema\":[%.3f,%.3f,%.3f,%.3f],"
             "\"err\":[%.3f,%.3f],\"maxdim\":%.3f,\"margin\":%.2f,"
             "\"edge\":%d,\"cmd\":\"%s\"",
             best->label, best->conf, n, bx, by, bw, bh,
             ema_cx, ema_cy, ema_w, ema_h, ex, ey, maxdim, margin, edge, cmd);
    return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------ api */
void PTZ_Feed(cJSON *detections, int modelWidth, int modelHeight) {
    feed_model_w = modelWidth;
    feed_model_h = modelHeight;
    int n = 0;
    /* B4: on fixed cameras (or steering disabled) the tick never runs the
     * stats path — publish a detection summary here so the burned-in footer
     * is alive everywhere. OVERLAY_SetStats dedups, so per-frame is cheap. */
    if (!ptz_supported || !cfg_bool("enabled", 0)) {
        int cnt = detections ? cJSON_GetArraySize(detections) : 0;
        char line[96];
        if (cnt == 0) {
            line[0] = 0;   /* clean frame: no footer */
        } else {
            cJSON *first = cJSON_GetArrayItem(detections, 0);
            cJSON *lbl = first ? cJSON_GetObjectItem(first, "label") : NULL;
            snprintf(line, sizeof(line), "HeavyX: %d object%s%s%s", cnt,
                     cnt == 1 ? "" : "s",
                     lbl && lbl->valuestring ? " · " : "",
                     lbl && lbl->valuestring ? lbl->valuestring : "");
        }
        OVERLAY_SetStats(line);
    }
    cJSON *d = detections ? detections->child : NULL;
    for (; d && n < MAX_DETS; d = d->next) {
        cJSON *label = cJSON_GetObjectItem(d, "label");
        cJSON *c = cJSON_GetObjectItem(d, "c");
        cJSON *x = cJSON_GetObjectItem(d, "x");
        cJSON *y = cJSON_GetObjectItem(d, "y");
        cJSON *w = cJSON_GetObjectItem(d, "w");
        cJSON *h = cJSON_GetObjectItem(d, "h");
        if (!label || !label->valuestring || !x || !y || !w || !h) continue;
        det_t *o = &latest[n++];
        snprintf(o->label, sizeof(o->label), "%s", label->valuestring);
        o->conf = c ? c->valueint : 0;
        o->x = x->valuedouble;
        o->y = y->valuedouble;
        o->w = w->valuedouble;
        o->h = h->valuedouble;
    }
    latest_n = n;
    latest_ts = g_get_monotonic_time();
}

int PTZ_Init(cJSON *settings) {
    g_settings = settings;

    /* If the camera does not answer yet, the sender thread keeps asking. */
    probed = ptz_probe();
    ACAP_STATUS_SetBool("ptz", "supported", ptz_supported);
    ACAP_STATUS_SetString("ptz", "state",
                          ptz_supported ? "disabled" : "unsupported");
    ACAP_STATUS_SetString("ptz", "target", "");
    ACAP_STATUS_SetString("ptz", "lastCmd", "none");

    /* expose the effective priority list */
    cJSON *p = ptz_cfg();
    cJSON *prio = p ? cJSON_GetObjectItem(p, "priority") : NULL;
    cJSON *prio_pub = prio ? cJSON_Duplicate(prio, 1) : cJSON_CreateArray();
    ACAP_STATUS_SetObject("ptz", "priority", prio_pub);
    cJSON_Delete(prio_pub);   /* SetObject does not take ownership */

    ACAP_EVENTS_Add_Event("tracking", "HeavyX: Tracking", 1);
    ACAP_HTTP_Node("tracking", HTTP_ENDPOINT_tracking);
    ACAP_HTTP_Node("ptzhold", HTTP_ENDPOINT_ptzhold);

    /* Inference runs at ~15 fps while steering used to correct once a second,
     * so 14 of every 15 position updates were thrown away and each correction
     * had to cover a second's worth of drift in one move -- which is what made
     * the motion look like a lurch and a wait. Ticking faster means each move
     * is a smaller fraction of a smaller error. Safe to do only because the
     * VAPIX call no longer blocks this thread; zoom stays rate-limited above,
     * since it is panning that benefits from the higher rate. */
    last_cmd_us = g_get_monotonic_time();   /* the head may still be finishing a move
                                             * from before a restart */
    double hz = cfg_num("tickHz", 5);
    if (hz < 1)  hz = 1;
    if (hz > 10) hz = 10;      /* beyond this we outrun the lens, not the math */
    ptz_sender_start();
    tick_source = g_timeout_add((guint)(1000.0 / hz), ptz_tick, NULL);
    syslog(LOG_INFO, "ptz init: supported=%d enabled=%d",
           ptz_supported, cfg_bool("enabled", 0));
    return 0;
}

void PTZ_Cleanup(void) {
    if (tick_source) {
        g_source_remove(tick_source);
        tick_source = 0;
    }
    ptz_sender_stop();   /* after the tick is gone, so nothing re-queues */
    if (log_fp) { fclose(log_fp); log_fp = NULL; }
    if (tracking_state) ACAP_EVENTS_Fire_State("tracking", 0);
}
