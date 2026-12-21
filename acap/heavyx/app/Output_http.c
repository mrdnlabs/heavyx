/**
 * @file output_http.c
 * @brief HTTP POST export for detection JSON payloads.
 *
 * Posts run on their own thread. They used to run inside the inference loop
 * with no timeout, so a receiver that stopped answering froze detection, PTZ
 * and overlay for minutes per crop. One post waits at most: while the receiver
 * is slow, newer crops are dropped rather than queued up.
 */

#include <curl/curl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include "ACAP.h"
#include "Output_http.h"

typedef struct {
    char *url, *auth, *user, *password, *token, *body;
} http_job;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static pthread_t thread;
static int running = 0;
static int stopping = 0;
static http_job* pending = NULL;

static char* copy_text(const char* text)
{
    return text ? strdup(text) : NULL;
}

static void job_free(http_job* job)
{
    if (!job) return;
    free(job->url);
    free(job->auth);
    free(job->user);
    free(job->password);
    free(job->token);
    free(job->body);
    free(job);
}

static int http_post(const http_job* job)
{
    CURL* curl = curl_easy_init();
    if (!curl) return 0;
    int ok = 0;
    char* bearer = NULL;
    struct curl_slist* headers = curl_slist_append(NULL, "Content-Type: application/json");

    if (job->auth && (strcmp(job->auth, "basic") == 0 || strcmp(job->auth, "digest") == 0) &&
        job->user && job->password) {
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH,
                         strcmp(job->auth, "basic") == 0 ? CURLAUTH_BASIC : CURLAUTH_DIGEST);
        curl_easy_setopt(curl, CURLOPT_USERNAME, job->user);
        curl_easy_setopt(curl, CURLOPT_PASSWORD, job->password);
    } else if (job->auth && strcmp(job->auth, "bearer") == 0 && job->token) {
        /* Sized to fit: tokens run to thousands of characters */
        size_t size = strlen(job->token) + sizeof("Authorization: Bearer ");
        bearer = malloc(size);
        if (bearer) {
            snprintf(bearer, size, "Authorization: Bearer %s", job->token);
            headers = curl_slist_append(headers, bearer);
        }
    }

    curl_easy_setopt(curl, CURLOPT_URL, job->url);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, job->body);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        syslog(LOG_WARNING, "HTTP export to %s failed: %s", job->url, curl_easy_strerror(res));
    } else {
        long code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
        ok = code >= 200 && code < 300;
        if (!ok) syslog(LOG_WARNING, "HTTP export to %s returned status %ld", job->url, code);
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(bearer);
    return ok;
}

static void* worker(void* arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&lock);
        while (!pending && !stopping)
            pthread_cond_wait(&wake, &lock);
        if (stopping) {
            pthread_mutex_unlock(&lock);
            return NULL;
        }
        http_job* job = pending;
        pending = NULL;
        pthread_mutex_unlock(&lock);

        if (http_post(job)) {
            ACAP_STATUS_SetNull("output", "httpCropError");
        } else {
            ACAP_STATUS_SetString("output", "httpCropError", "HTTP POST failed");
            ACAP_STATUS_SetString("output", "httpCropErrorUrl", job->url);
            ACAP_STATUS_SetNumber("output", "httpCropErrorTime", ACAP_DEVICE_Timestamp());
        }
        job_free(job);
    }
}

int output_http_post_json(
    const char* url,
    cJSON* payload,
    const char* authentication,
    const char* username,
    const char* password,
    const char* token
)
{
    if (!url || !payload)
        return 0;

    pthread_mutex_lock(&lock);
    int busy = pending != NULL || stopping;
    pthread_mutex_unlock(&lock);
    if (busy)
        return 0;

    http_job* job = calloc(1, sizeof(*job));
    if (!job) return 0;
    job->url = copy_text(url);
    job->auth = copy_text(authentication);
    job->user = copy_text(username);
    job->password = copy_text(password);
    job->token = copy_text(token);
    job->body = cJSON_PrintUnformatted(payload);
    if (!job->url || !job->body) {
        job_free(job);
        return 0;
    }

    pthread_mutex_lock(&lock);
    if (!running && !stopping)
        running = pthread_create(&thread, NULL, worker, NULL) == 0;
    int accepted = running && !stopping && !pending;
    if (accepted) {
        pending = job;
        pthread_cond_signal(&wake);
    }
    pthread_mutex_unlock(&lock);
    if (!accepted) job_free(job);
    return accepted;
}

void output_http_stop(void)
{
    pthread_mutex_lock(&lock);
    stopping = 1;
    int join = running;
    running = 0;
    pthread_cond_signal(&wake);
    pthread_mutex_unlock(&lock);
    if (join) pthread_join(thread, NULL);
    job_free(pending);
    pending = NULL;
}
