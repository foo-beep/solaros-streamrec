#include "solar_os_streamrec.h"

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/task.h"
#include "solar_os_board_caps.h"
#include "solar_os_http_client.h"
#include "solar_os_keys.h"
#include "solar_os_memory.h"
#include "solar_os_streamrec_icy.h"
#include "solar_os_storage.h"
#include "solar_os_task.h"
#include "solar_os_tui.h"
#include "solar_os_tui_widgets.h"

#define STREAMREC_TASK_STACK 12288U
#define STREAMREC_TASK_PRIORITY (tskIDLE_PRIORITY + 2U)
#define STREAMREC_TICK_MS 250U
#define STREAMREC_TICK_DEADLINE_MS 20U
#define STREAMREC_HTTP_TIMEOUT_MS 15000U
#define STREAMREC_HTTP_READ_POLL_MS 100U
#define STREAMREC_HTTP_RX_BYTES 1024U
#define STREAMREC_HTTP_TX_BYTES 256U
#define STREAMREC_URL_MAX 512U
#define STREAMREC_CONTENT_TYPE_MAX 64U
#define STREAMREC_MESSAGE_MAX 96U
#define STREAMREC_DIRECTORY_NAME "streamrec"
#define STREAMREC_MAX_SUFFIX 100U
#define STREAMREC_MAX_ICY_INTERVAL (1024U * 1024U)

SOLAR_OS_TASK_REQUIRE_FOREGROUND_STACK(STREAMREC_TASK_STACK);

typedef enum {
    STREAMREC_OPERATION_IDLE = 0,
    STREAMREC_OPERATION_CONNECTING,
    STREAMREC_OPERATION_RECORDING,
    STREAMREC_OPERATION_ERROR,
} streamrec_operation_t;

typedef struct {
    solar_os_tui_t tui;
    TaskHandle_t task;
    volatile bool stop_requested;
    volatile bool task_done;
    volatile bool redraw;
    volatile bool suspended;
    volatile streamrec_operation_t operation;
    volatile uint64_t bytes_written;
    volatile uint32_t started_ms;
    uint32_t timer_minutes;
    uint64_t timer_duration_ms;
    uint64_t timer_started_ms;
    bool timer_enabled;
    volatile esp_err_t worker_error;
    bool ui_started;
    bool editing_url;
    solar_os_tui_input_state_t edit_state;
    char url[STREAMREC_URL_MAX];
    char edit_url[STREAMREC_URL_MAX];
    char directory[SOLAR_OS_STORAGE_PATH_MAX];
    char base_path[SOLAR_OS_STORAGE_PATH_MAX];
    char part_path[SOLAR_OS_STORAGE_PATH_MAX];
    char final_path[SOLAR_OS_STORAGE_PATH_MAX];
    char message[STREAMREC_MESSAGE_MAX];
    uint32_t last_render_ms;
} streamrec_state_t;

typedef struct {
    streamrec_state_t *app;
    FILE *file;
    solar_os_streamrec_icy_t icy;
    char content_type[STREAMREC_CONTENT_TYPE_MAX];
    bool data_started;
    esp_err_t write_error;
} streamrec_worker_t;

typedef struct {
    streamrec_operation_t operation;
    uint64_t bytes_written;
    uint32_t started_ms;
    char message[STREAMREC_MESSAGE_MAX];
    char final_path[SOLAR_OS_STORAGE_PATH_MAX];
} streamrec_snapshot_t;

static streamrec_state_t *streamrec_state;
#define streamrec (*streamrec_state)
SOLAR_OS_APP_STATIC_SRAM_EXCEPTION("streamrec state lock")
static portMUX_TYPE streamrec_lock = portMUX_INITIALIZER_UNLOCKED;

static uint32_t streamrec_now_ms(void)
{
    return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

static uint64_t streamrec_timer_now_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000);
}

static void streamrec_set_message(const char *message)
{
    portENTER_CRITICAL(&streamrec_lock);
    strlcpy(streamrec.message, message != NULL ? message : "",
            sizeof(streamrec.message));
    streamrec.redraw = true;
    portEXIT_CRITICAL(&streamrec_lock);
}

static void streamrec_add_bytes(streamrec_state_t *app, size_t count)
{
    portENTER_CRITICAL(&streamrec_lock);
    app->bytes_written += count;
    app->redraw = true;
    portEXIT_CRITICAL(&streamrec_lock);
}

static void streamrec_snapshot(streamrec_snapshot_t *snapshot)
{
    portENTER_CRITICAL(&streamrec_lock);
    snapshot->operation = streamrec.operation;
    snapshot->bytes_written = streamrec.bytes_written;
    snapshot->started_ms = streamrec.started_ms;
    strlcpy(snapshot->message, streamrec.message, sizeof(snapshot->message));
    strlcpy(snapshot->final_path, streamrec.final_path,
            sizeof(snapshot->final_path));
    portEXIT_CRITICAL(&streamrec_lock);
}

static const char *streamrec_operation_name(streamrec_operation_t operation)
{
    switch (operation) {
    case STREAMREC_OPERATION_CONNECTING: return "connecting";
    case STREAMREC_OPERATION_RECORDING: return "recording";
    case STREAMREC_OPERATION_ERROR: return "error";
    case STREAMREC_OPERATION_IDLE:
    default: return "stopped";
    }
}

static bool streamrec_operation_active(streamrec_operation_t operation)
{
    return operation == STREAMREC_OPERATION_CONNECTING ||
        operation == STREAMREC_OPERATION_RECORDING;
}

static const char *streamrec_basename(const char *path)
{
    const char *slash = path != NULL ? strrchr(path, '/') : NULL;
    return slash != NULL ? slash + 1U : (path != NULL ? path : "");
}

static bool streamrec_url_valid(const char *url)
{
    if (url == NULL || url[0] == '\0' || strchr(url, ' ') != NULL) {
        return false;
    }
    if (strncasecmp(url, "http://", 7U) == 0) {
        return url[7] != '\0';
    }
    if (strncasecmp(url, "https://", 8U) == 0) {
        return url[8] != '\0';
    }
    return false;
}

static bool streamrec_content_type_allowed(const char *content_type)
{
    if (content_type == NULL || content_type[0] == '\0') {
        return true;
    }
    return strncasecmp(content_type, "audio/", 6U) == 0 ||
        strncasecmp(content_type, "application/ogg", 15U) == 0 ||
        strncasecmp(content_type, "application/octet-stream", 24U) == 0;
}

static const char *streamrec_content_extension(const char *content_type)
{
    if (content_type == NULL) {
        return ".mp3";
    }
    if (strncasecmp(content_type, "audio/mpeg", 10U) == 0 ||
        strncasecmp(content_type, "audio/mp3", 9U) == 0) {
        return ".mp3";
    }
    if (strncasecmp(content_type, "audio/aac", 9U) == 0 ||
        strncasecmp(content_type, "audio/x-hx-aac", 14U) == 0) {
        return ".aac";
    }
    if (strncasecmp(content_type, "audio/ogg", 9U) == 0 ||
        strncasecmp(content_type, "application/ogg", 15U) == 0) {
        return ".ogg";
    }
    if (strncasecmp(content_type, "audio/mp4", 9U) == 0) {
        return ".m4a";
    }
    return ".audio";
}

static esp_err_t streamrec_prepare_directory(streamrec_state_t *app)
{
    if (!solar_os_storage_sd_is_mounted()) {
        return ESP_ERR_INVALID_STATE;
    }
    const char *root = solar_os_storage_sd_mount_point();
    if (root == NULL || root[0] == '\0') {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = solar_os_storage_join_path(root, STREAMREC_DIRECTORY_NAME,
                                                app->directory,
                                                sizeof(app->directory));
    if (err != ESP_OK) {
        return err;
    }
    return solar_os_storage_makedirs(app->directory, true);
}

static bool streamrec_output_exists(const char *base_path)
{
    static const char *extensions[] = {
        ".mp3", ".aac", ".ogg", ".m4a", ".audio",
    };
    char path[SOLAR_OS_STORAGE_PATH_MAX];
    for (size_t i = 0U; i < sizeof(extensions) / sizeof(extensions[0]); i++) {
        const int written = snprintf(path, sizeof(path), "%s%s", base_path,
                                     extensions[i]);
        struct stat info;
        if (written > 0 && (size_t)written < sizeof(path) &&
            stat(path, &info) == 0) {
            return true;
        }
    }
    struct stat info;
    return stat(base_path, &info) == 0;
}

static esp_err_t streamrec_build_paths(streamrec_state_t *app)
{
    const time_t now = time(NULL);
    struct tm local;
    const bool have_time = localtime_r(&now, &local) != NULL;
    for (unsigned suffix = 0U; suffix < STREAMREC_MAX_SUFFIX; suffix++) {
        char name[64];
        int written;
        if (have_time) {
            written = suffix == 0U ?
                snprintf(name, sizeof(name), "radio-%02d%02d%02d-%02d%02d%02d",
                         (local.tm_year + 1900) % 100, local.tm_mon + 1,
                         local.tm_mday, local.tm_hour, local.tm_min,
                         local.tm_sec) :
                snprintf(name, sizeof(name),
                         "radio-%02d%02d%02d-%02d%02d%02d-%u",
                         (local.tm_year + 1900) % 100, local.tm_mon + 1,
                         local.tm_mday, local.tm_hour, local.tm_min,
                         local.tm_sec, suffix);
        } else {
            written = suffix == 0U ?
                snprintf(name, sizeof(name), "radio-%llu",
                         (unsigned long long)now) :
                snprintf(name, sizeof(name), "radio-%llu-%u",
                         (unsigned long long)now, suffix);
        }
        if (written <= 0 || (size_t)written >= sizeof(name)) {
            return ESP_ERR_INVALID_SIZE;
        }
        char base[SOLAR_OS_STORAGE_PATH_MAX];
        esp_err_t err = solar_os_storage_join_path(app->directory, name, base,
                                                    sizeof(base));
        if (err != ESP_OK) {
            return err;
        }
        if (streamrec_output_exists(base)) {
            continue;
        }
        char part[SOLAR_OS_STORAGE_PATH_MAX];
        char final[SOLAR_OS_STORAGE_PATH_MAX];
        written = snprintf(part, sizeof(part), "%s.part", base);
        if (written <= 0 || (size_t)written >= sizeof(part)) {
            return ESP_ERR_INVALID_SIZE;
        }
        struct stat info;
        if (stat(part, &info) == 0) {
            continue;
        }
        written = snprintf(final, sizeof(final), "%s.mp3", base);
        if (written <= 0 || (size_t)written >= sizeof(final)) {
            return ESP_ERR_INVALID_SIZE;
        }
        strlcpy(app->base_path, base, sizeof(app->base_path));
        strlcpy(app->part_path, part, sizeof(app->part_path));
        strlcpy(app->final_path, final, sizeof(app->final_path));
        return ESP_OK;
    }
    return ESP_ERR_INVALID_STATE;
}

static int streamrec_worker_sink(const uint8_t *data, size_t length, void *user)
{
    streamrec_worker_t *worker = user;
    if (length == 0U) {
        return 0;
    }
    if (worker->file == NULL ||
        fwrite(data, 1U, length, worker->file) != length) {
        worker->write_error = ESP_FAIL;
        return -1;
    }
    worker->data_started = true;
    streamrec_add_bytes(worker->app, length);
    return 0;
}

static esp_err_t streamrec_worker_header(streamrec_worker_t *worker,
                                         const solar_os_http_event_t *event)
{
    if (event->header_name == NULL || event->header_value == NULL) {
        return ESP_OK;
    }
    if (event->status_code < 200 || event->status_code >= 300) {
        return ESP_OK;
    }
    if (strcasecmp(event->header_name, "Content-Type") == 0) {
        strlcpy(worker->content_type, event->header_value,
                sizeof(worker->content_type));
        if (!streamrec_content_type_allowed(worker->content_type)) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        if (!worker->data_started) {
            char final_path[SOLAR_OS_STORAGE_PATH_MAX];
            const int written = snprintf(final_path, sizeof(final_path), "%s%s",
                                         worker->app->base_path,
                                         streamrec_content_extension(
                                             worker->content_type));
            if (written <= 0 || (size_t)written >= sizeof(final_path)) {
                return ESP_ERR_INVALID_SIZE;
            }
            portENTER_CRITICAL(&streamrec_lock);
            strlcpy(worker->app->final_path, final_path,
                    sizeof(worker->app->final_path));
            worker->app->redraw = true;
            portEXIT_CRITICAL(&streamrec_lock);
        }
        return ESP_OK;
    }
    if (strcasecmp(event->header_name, "icy-metaint") == 0) {
        char *end = NULL;
        const unsigned long interval = strtoul(event->header_value, &end, 10);
        if (end == event->header_value || interval == 0UL ||
            interval > STREAMREC_MAX_ICY_INTERVAL) {
            return ESP_ERR_INVALID_RESPONSE;
        }
        solar_os_streamrec_icy_init(&worker->icy, (uint32_t)interval);
    }
    return ESP_OK;
}

static esp_err_t streamrec_worker_event(const solar_os_http_event_t *event,
                                        void *user_data)
{
    streamrec_worker_t *worker = user_data;
    if (event == NULL || worker == NULL || worker->app->stop_requested) {
        return ESP_ERR_INVALID_STATE;
    }
    if (event->type == SOLAR_OS_HTTP_EVENT_HEADER) {
        return streamrec_worker_header(worker, event);
    }
    if (event->type != SOLAR_OS_HTTP_EVENT_DATA) {
        return ESP_OK;
    }
    if (event->status_code < 200 || event->status_code >= 300) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (!streamrec_content_type_allowed(worker->content_type)) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (worker->file == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const int result = solar_os_streamrec_icy_process(
        &worker->icy, event->data, event->data_len,
        streamrec_worker_sink, worker);
    return result == 0 ? ESP_OK : worker->write_error;
}

static esp_err_t streamrec_finish_output(streamrec_worker_t *worker,
                                         bool save)
{
    esp_err_t result = ESP_OK;
    if (worker->file != NULL) {
        if (fflush(worker->file) != 0) {
            result = ESP_FAIL;
        }
        if (fsync(fileno(worker->file)) != 0 && result == ESP_OK) {
            result = ESP_FAIL;
        }
        if (fclose(worker->file) != 0 && result == ESP_OK) {
            result = ESP_FAIL;
        }
        worker->file = NULL;
    }
    if (!save) {
        (void)solar_os_storage_remove(worker->app->part_path);
        solar_os_storage_notify_changed();
        return result;
    }
    if (result != ESP_OK) {
        return result;
    }
    result = solar_os_storage_rename(worker->app->part_path,
                                     worker->app->final_path);
    solar_os_storage_notify_changed();
    return result;
}

static void streamrec_publish_done(streamrec_state_t *app,
                                   streamrec_operation_t operation,
                                   esp_err_t error,
                                   const char *message)
{
    portENTER_CRITICAL(&streamrec_lock);
    app->operation = operation;
    app->worker_error = error;
    strlcpy(app->message, message, sizeof(app->message));
    app->task_done = true;
    app->redraw = true;
    portEXIT_CRITICAL(&streamrec_lock);
}

static void streamrec_worker(void *arg)
{
    streamrec_state_t *app = arg;
    streamrec_worker_t worker = {.app = app, .write_error = ESP_OK};
    esp_err_t err = ESP_OK;
    solar_os_http_response_t response = {
        .status_code = -1,
        .content_length = -1,
    };
    bool finalized = false;

    solar_os_streamrec_icy_init(&worker.icy, 0U);
    worker.file = fopen(app->part_path, "wb");
    if (worker.file == NULL) {
        err = ESP_FAIL;
    } else {
        const solar_os_http_header_t headers[] = {
            {"Accept", "audio/*, application/ogg, application/octet-stream"},
            {"Icy-MetaData", "0"},
        };
        const solar_os_http_request_options_t options = {
            .url = app->url,
            .method = SOLAR_OS_HTTP_METHOD_GET,
            .headers = headers,
            .header_count = sizeof(headers) / sizeof(headers[0]),
            .user_agent = "SolarOS-StreamRec/1.0",
            .follow_redirects = true,
            .max_redirects = 3U,
            .timeout_ms = STREAMREC_HTTP_TIMEOUT_MS,
            .read_poll_ms = STREAMREC_HTTP_READ_POLL_MS,
            .cancel_flag = &app->stop_requested,
            .receive_buffer_size = STREAMREC_HTTP_RX_BYTES,
            .transmit_buffer_size = STREAMREC_HTTP_TX_BYTES,
            .event_handler = streamrec_worker_event,
            .user_data = &worker,
        };
        solar_os_http_request_t *request = NULL;
        err = solar_os_http_request_create(&options, &request);
        if (err == ESP_OK) {
            err = solar_os_http_request_perform(request, &response);
            const esp_err_t destroy_err = solar_os_http_request_destroy(request);
            if (err == ESP_OK) {
                err = destroy_err;
            }
        }

        uint64_t bytes = 0U;
        portENTER_CRITICAL(&streamrec_lock);
        bytes = app->bytes_written;
        portEXIT_CRITICAL(&streamrec_lock);
        const bool save = bytes > 0U && worker.write_error == ESP_OK;
        const esp_err_t finish_err = streamrec_finish_output(&worker, save);
        finalized = true;
        if (err == ESP_OK && finish_err != ESP_OK) {
            err = finish_err;
        }

        const bool cancelled = app->stop_requested;
        const bool http_error = response.status_code >= 0 &&
            (response.status_code < 200 || response.status_code >= 300);
        if (cancelled) {
            if (save && finish_err == ESP_OK) {
                streamrec_publish_done(app, STREAMREC_OPERATION_IDLE, err,
                                       "Recording saved");
            } else if (save) {
                streamrec_publish_done(app, STREAMREC_OPERATION_ERROR, err,
                                       "Could not finalize recording");
            } else {
                streamrec_publish_done(app, STREAMREC_OPERATION_IDLE, err,
                                       "Stopped; no audio received");
            }
        } else if (save && finish_err == ESP_OK && err == ESP_OK && !http_error) {
            streamrec_publish_done(app, STREAMREC_OPERATION_IDLE, err,
                                   "Recording saved");
        } else if (save && finish_err == ESP_OK) {
            streamrec_publish_done(app, STREAMREC_OPERATION_ERROR, err,
                                   "Partial recording saved");
        } else if (worker.write_error != ESP_OK) {
            streamrec_publish_done(app, STREAMREC_OPERATION_ERROR, err,
                                   "SD write failed");
        } else if (err == ESP_ERR_NOT_SUPPORTED) {
            streamrec_publish_done(app, STREAMREC_OPERATION_ERROR, err,
                                   "URL is not an audio stream");
        } else if (http_error) {
            char message[STREAMREC_MESSAGE_MAX];
            snprintf(message, sizeof(message), "HTTP status %d; no audio saved",
                     response.status_code);
            streamrec_publish_done(app, STREAMREC_OPERATION_ERROR, err, message);
        } else if (!save && err != ESP_OK) {
            char message[STREAMREC_MESSAGE_MAX];
            snprintf(message, sizeof(message), "Recording failed: %s",
                     esp_err_to_name(err));
            streamrec_publish_done(app, STREAMREC_OPERATION_ERROR, err, message);
        } else if (!save) {
            streamrec_publish_done(app, STREAMREC_OPERATION_ERROR, err,
                                   "No audio received");
        } else {
            streamrec_publish_done(app, STREAMREC_OPERATION_ERROR, err,
                                   "Could not finalize recording");
        }
    }

    if (!finalized) {
        if (worker.file != NULL) {
            (void)fclose(worker.file);
            worker.file = NULL;
        }
        (void)solar_os_storage_remove(app->part_path);
        solar_os_storage_notify_changed();
        streamrec_publish_done(app, STREAMREC_OPERATION_ERROR, err,
                               "Cannot create SD file");
    }

    portENTER_CRITICAL(&streamrec_lock);
    app->task_done = true;
    app->redraw = true;
    portEXIT_CRITICAL(&streamrec_lock);
    for (;;) {
        vTaskSuspend(NULL);
    }
}

static void streamrec_delete_task(streamrec_state_t *app)
{
    if (app->task != NULL) {
        solar_os_task_delete_internal(app->task);
        app->task = NULL;
    }
    app->task_done = true;
    app->stop_requested = false;
}

static void streamrec_stop_worker(streamrec_state_t *app)
{
    if (app->task == NULL) {
        return;
    }
    app->stop_requested = true;
    TaskHandle_t task = app->task;
    if (!solar_os_task_wait_done(task, &app->task_done,
                                 SOLAR_OS_TASK_STOP_WAIT_MS)) {
        while (!app->task_done) {
            vTaskDelay(pdMS_TO_TICKS(20U));
        }
    }
    streamrec_delete_task(app);
    portENTER_CRITICAL(&streamrec_lock);
    app->redraw = true;
    portEXIT_CRITICAL(&streamrec_lock);
}

static void streamrec_reap_finished(streamrec_state_t *app)
{
    if (app->task != NULL && app->task_done) {
        streamrec_delete_task(app);
        portENTER_CRITICAL(&streamrec_lock);
        app->redraw = true;
        portEXIT_CRITICAL(&streamrec_lock);
    }
}

static esp_err_t streamrec_start_recording(streamrec_state_t *app)
{
    if (app->task != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!streamrec_url_valid(app->url)) {
        streamrec_set_message("Enter a valid HTTP(S) stream URL");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = streamrec_prepare_directory(app);
    if (err == ESP_OK) {
        err = streamrec_build_paths(app);
    }
    if (err != ESP_OK) {
        streamrec_set_message(err == ESP_ERR_INVALID_STATE ?
                              "Insert a FAT32 SD card" :
                              "Cannot prepare SD recording folder");
        return err;
    }

    app->timer_started_ms = streamrec_timer_now_ms();
    app->timer_duration_ms = (uint64_t)app->timer_minutes * 60000ULL;
    app->timer_enabled = app->timer_minutes > 0U;

    portENTER_CRITICAL(&streamrec_lock);
    app->bytes_written = 0U;
    app->started_ms = streamrec_now_ms();
    app->worker_error = ESP_OK;
    app->stop_requested = false;
    app->task_done = false;
    app->operation = STREAMREC_OPERATION_CONNECTING;
    app->message[0] = '\0';
    app->redraw = true;
    portEXIT_CRITICAL(&streamrec_lock);

    const BaseType_t created = solar_os_task_create_pinned_internal(
        streamrec_worker, "streamrec_net", STREAMREC_TASK_STACK, app,
        STREAMREC_TASK_PRIORITY, &app->task, tskNO_AFFINITY,
        SOLAR_OS_TASK_ROLE_FOREGROUND);
    if (created != pdPASS) {
        app->task = NULL;
        app->task_done = true;
        streamrec_publish_done(app, STREAMREC_OPERATION_ERROR, ESP_ERR_NO_MEM,
                               "Cannot start network worker");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static void streamrec_format_elapsed(uint32_t elapsed_ms, char *text,
                                     size_t text_len)
{
    const uint32_t seconds = elapsed_ms / 1000U;
    if (seconds >= 3600U) {
        snprintf(text, text_len, "%02" PRIu32 ":%02" PRIu32 ":%02" PRIu32,
                 seconds / 3600U, (seconds / 60U) % 60U, seconds % 60U);
    } else {
        snprintf(text, text_len, "%02" PRIu32 ":%02" PRIu32,
                 seconds / 60U, seconds % 60U);
    }
}

static void streamrec_format_bytes(uint64_t bytes, char *text, size_t text_len)
{
    if (bytes >= 1024U * 1024U) {
        const uint64_t whole = bytes / (1024U * 1024U);
        const uint64_t fraction =
            ((bytes % (1024U * 1024U)) * 10U) / (1024U * 1024U);
        snprintf(text, text_len, "%llu.%llu MiB",
                 (unsigned long long)whole, (unsigned long long)fraction);
    } else if (bytes >= 1024U) {
        snprintf(text, text_len, "%llu KiB",
                 (unsigned long long)(bytes / 1024U));
    } else {
        snprintf(text, text_len, "%llu B", (unsigned long long)bytes);
    }
}

static void streamrec_render(streamrec_state_t *app,
                             solar_os_context_t *ctx)
{
    (void)ctx;
    if (!app->ui_started || app->suspended) {
        return;
    }
    const size_t rows = solar_os_tui_rows(&app->tui);
    const size_t cols = solar_os_tui_cols(&app->tui);
    if (rows < 7U || cols < 24U) {
        solar_os_tui_draw_too_small(&app->tui, "streamrec");
        solar_os_tui_refresh(&app->tui);
        return;
    }

    streamrec_snapshot_t snapshot;
    streamrec_snapshot(&snapshot);
    const uint32_t now = streamrec_now_ms();
    char elapsed[16];
    char bytes[32];
    char status[192];
    streamrec_format_elapsed(now - snapshot.started_ms, elapsed,
                             sizeof(elapsed));
    streamrec_format_bytes(snapshot.bytes_written, bytes, sizeof(bytes));
    snprintf(status, sizeof(status), "%s  %s  %s",
             streamrec_operation_name(snapshot.operation), elapsed, bytes);

    solar_os_tui_clear(&app->tui);
    solar_os_tui_draw_title(&app->tui, "StreamRec - SD only", NULL);
    solar_os_tui_write_cell(&app->tui, 1U, 1U, cols - 2U, status,
                            SOLAR_OS_TUI_ATTR_BOLD);
    solar_os_tui_write_cell(&app->tui, 2U, 1U, cols - 2U,
                            app->url[0] != '\0' ? app->url : "No stream URL",
                            SOLAR_OS_TUI_ATTR_NORMAL);
    const char *filename = streamrec_basename(snapshot.final_path);
    solar_os_tui_write_cell(&app->tui, 3U, 1U, cols - 2U,
                            filename[0] != '\0' ? filename : "No file yet",
                            SOLAR_OS_TUI_ATTR_NORMAL);
    if (snapshot.message[0] != '\0') {
        solar_os_tui_write_cell(&app->tui, 4U, 1U, cols - 2U,
                                snapshot.message, SOLAR_OS_TUI_ATTR_NORMAL);
    }
    if (app->timer_minutes > 0U && !app->editing_url) {
        char timer[32];
        snprintf(timer, sizeof(timer), "Timer: %u min", app->timer_minutes);
        solar_os_tui_write_cell(&app->tui, 5U, 1U, cols - 2U, timer,
                                SOLAR_OS_TUI_ATTR_NORMAL);
    }

    if (app->editing_url) {
        solar_os_tui_draw_input(&app->tui, rows - 2U, 1U, cols - 2U,
                                "URL: ", app->edit_url, &app->edit_state,
                                SOLAR_OS_TUI_ATTR_INVERSE);
    } else {
        solar_os_tui_set_cursor_visible(&app->tui, false);
    }
    solar_os_tui_draw_help(&app->tui,
        streamrec_operation_active(snapshot.operation) ?
            "R/S stop  U URL  Q quit" : "R record  U URL  Q quit");
    solar_os_tui_refresh(&app->tui);
    app->last_render_ms = now;
    app->redraw = false;
}

static bool streamrec_check_timer(solar_os_context_t *ctx)
{
    streamrec_state_t *app = streamrec_state;
    if (app == NULL || !app->timer_enabled || app->task == NULL) {
        return false;
    }

    streamrec_snapshot_t snapshot;
    streamrec_snapshot(&snapshot);
    if (!streamrec_operation_active(snapshot.operation) ||
        streamrec_timer_now_ms() - app->timer_started_ms <
            app->timer_duration_ms) {
        return false;
    }

    app->timer_enabled = false;
    streamrec_stop_worker(app);
    streamrec_snapshot(&snapshot);
    if (snapshot.operation == STREAMREC_OPERATION_IDLE &&
        snapshot.bytes_written > 0U) {
        streamrec_set_message("Timer finished; sleep requested");
        streamrec_render(app, ctx);
        solar_os_context_request_sleep(ctx);
    } else {
        streamrec_render(app, ctx);
    }
    return true;
}

static void streamrec_begin_url_edit(streamrec_state_t *app)
{
    if (app->task != NULL) {
        streamrec_set_message("Stop recording before changing URL");
        return;
    }
    strlcpy(app->edit_url, app->url, sizeof(app->edit_url));
    app->edit_state = (solar_os_tui_input_state_t){
        .cursor = strlen(app->edit_url),
    };
    app->editing_url = true;
    app->redraw = true;
}

static bool streamrec_handle_url_key(streamrec_state_t *app, uint8_t key)
{
    const solar_os_tui_input_action_t action = solar_os_tui_input_key(
        app->edit_url, sizeof(app->edit_url), &app->edit_state, key, SIZE_MAX);
    if (action == SOLAR_OS_TUI_INPUT_CANCEL) {
        app->editing_url = false;
    } else if (action == SOLAR_OS_TUI_INPUT_SUBMIT) {
        if (!streamrec_url_valid(app->edit_url)) {
            streamrec_set_message("Enter a valid HTTP(S) stream URL");
        } else {
            strlcpy(app->url, app->edit_url, sizeof(app->url));
            app->editing_url = false;
            streamrec_set_message(NULL);
        }
    }
    app->redraw = true;
    return true;
}

static bool streamrec_handle_key(streamrec_state_t *app,
                                 solar_os_context_t *ctx, uint8_t key)
{
    if (app->editing_url) {
        streamrec_handle_url_key(app, key);
        streamrec_render(app, ctx);
        return true;
    }
    if (key == SOLAR_OS_KEY_APP_EXIT || key == SOLAR_OS_KEY_ESCAPE ||
        key == 'q' || key == 'Q') {
        streamrec_stop_worker(app);
        solar_os_context_finish(ctx, 0, NULL);
        return true;
    }
    if (key == 'u' || key == 'U') {
        streamrec_begin_url_edit(app);
    } else if (key == 'r' || key == 'R' || key == '\r' || key == '\n') {
        if (app->task != NULL) {
            streamrec_stop_worker(app);
        } else if (!streamrec_url_valid(app->url)) {
            streamrec_begin_url_edit(app);
        } else {
            (void)streamrec_start_recording(app);
        }
    } else if (key == 's' || key == 'S' || key == ' ') {
        streamrec_stop_worker(app);
    }
    app->redraw = true;
    streamrec_render(app, ctx);
    return true;
}

static esp_err_t streamrec_parse_minutes(const char *text, uint32_t *minutes)
{
    if (text == NULL || minutes == NULL || text[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    char *end = NULL;
    errno = 0;
    const unsigned long long value = strtoull(text, &end, 10);
    if (errno == ERANGE || end == text || *end != '\0' ||
        value == 0U || value > UINT32_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    *minutes = (uint32_t)value;
    return ESP_OK;
}

static esp_err_t streamrec_start(solar_os_context_t *ctx)
{
    const int argc = solar_os_context_argc(ctx);
    const char *url = NULL;
    uint32_t timer_minutes = 0U;
    bool timer_option_seen = false;
    for (int i = 1; i < argc; i++) {
        const char *arg = solar_os_context_argv(ctx, i);
        if (strcmp(arg, "--tui") == 0) {
            continue;
        }
        if (strcmp(arg, "--minutes") == 0) {
            if (timer_option_seen || i + 1 >= argc) {
                return ESP_ERR_INVALID_ARG;
            }
            const char *value = solar_os_context_argv(ctx, ++i);
            if (streamrec_parse_minutes(value, &timer_minutes) != ESP_OK) {
                return ESP_ERR_INVALID_ARG;
            }
            timer_option_seen = true;
            continue;
        }
        if (url != NULL) {
            return ESP_ERR_INVALID_ARG;
        }
        url = arg;
    }
    if (!solar_os_storage_sd_is_mounted() || streamrec_state != NULL) {
        return ESP_ERR_INVALID_STATE;
    }

#if SOLAR_OS_BOARD_HAS_PSRAM
    const solar_os_memory_class_t memory_class =
        SOLAR_OS_MEMORY_EXTERNAL_REQUIRED;
#else
    const solar_os_memory_class_t memory_class =
        SOLAR_OS_MEMORY_EXTERNAL_PREFERRED;
#endif
    streamrec_state = solar_os_memory_calloc(1U, sizeof(*streamrec_state),
                                              memory_class, "streamrec.state");
    if (streamrec_state == NULL) {
        return ESP_ERR_NO_MEM;
    }
    streamrec_state->timer_minutes = timer_minutes;
    streamrec_state->task_done = true;
    streamrec_state->operation = STREAMREC_OPERATION_IDLE;
    streamrec_state->redraw = true;
    if (url != NULL) {
        strlcpy(streamrec_state->url, url, sizeof(streamrec_state->url));
    }
    esp_err_t err = streamrec_prepare_directory(streamrec_state);
    if (err != ESP_OK) {
        solar_os_memory_free(streamrec_state);
        streamrec_state = NULL;
        return err;
    }
    solar_os_context_set_app_class(ctx, SOLAR_OS_APP_CLASS_TUI);
    err = solar_os_tui_screen_begin(&streamrec_state->tui, ctx);
    if (err != ESP_OK) {
        solar_os_memory_free(streamrec_state);
        streamrec_state = NULL;
        return err;
    }
    streamrec_state->ui_started = true;
    if (url != NULL && streamrec_url_valid(url)) {
        (void)streamrec_start_recording(streamrec_state);
    } else if (url != NULL) {
        streamrec_set_message("Invalid URL; press U to edit");
    } else {
        streamrec_begin_url_edit(streamrec_state);
    }
    streamrec_render(streamrec_state, ctx);
    return ESP_OK;
}

static void streamrec_stop(solar_os_context_t *ctx)
{
    if (streamrec_state == NULL) {
        return;
    }
    streamrec_stop_worker(streamrec_state);
    if (streamrec_state->ui_started) {
        solar_os_tui_set_cursor_visible(&streamrec_state->tui, true);
        solar_os_tui_refresh(&streamrec_state->tui);
        solar_os_tui_end(&streamrec_state->tui);
        streamrec_state->ui_started = false;
    }
    solar_os_memory_free(streamrec_state);
    streamrec_state = NULL;
    (void)ctx;
}

static void streamrec_suspend(solar_os_context_t *ctx)
{
    (void)ctx;
    if (streamrec_state != NULL) {
        streamrec_state->suspended = true;
    }
}

static void streamrec_resume(solar_os_context_t *ctx)
{
    if (streamrec_state == NULL) {
        return;
    }
    streamrec_state->suspended = false;
    streamrec_state->redraw = true;
    streamrec_render(streamrec_state, ctx);
}

static bool streamrec_event(solar_os_context_t *ctx,
                            const solar_os_event_t *event)
{
    if (event == NULL || streamrec_state == NULL) {
        return false;
    }
    if (event->type == SOLAR_OS_EVENT_TEXT) {
        if (streamrec_state->editing_url) {
            (void)solar_os_tui_input_text(
                streamrec_state->edit_url,
                sizeof(streamrec_state->edit_url),
                &streamrec_state->edit_state, event->data.text,
                strlen(event->data.text), SIZE_MAX);
            streamrec_state->redraw = true;
            streamrec_render(streamrec_state, ctx);
            return true;
        }
        if ((unsigned char)event->data.text[0] < 0x20U ||
            (unsigned char)event->data.text[0] >= 0x7fU ||
            event->data.text[1]) {
            return false;
        }
        solar_os_event_t shortcut = {
            .type = SOLAR_OS_EVENT_CHAR,
            .data.ch = event->data.text[0],
        };
        event = &shortcut;
    }
    if (event->type == SOLAR_OS_EVENT_RESUME) {
        streamrec_resume(ctx);
        return true;
    }
    if (event->type == SOLAR_OS_EVENT_TICK) {
        streamrec_reap_finished(streamrec_state);
        if (!streamrec_state->suspended) {
            if (streamrec_check_timer(ctx)) {
                return true;
            }
            streamrec_snapshot_t snapshot;
            streamrec_snapshot(&snapshot);
            const bool active = streamrec_operation_active(snapshot.operation);
            if (streamrec_state->redraw || active ||
                event->data.tick_ms - streamrec_state->last_render_ms >=
                    STREAMREC_TICK_MS) {
                streamrec_render(streamrec_state, ctx);
            }
        }
        return true;
    }
    if (event->type == SOLAR_OS_EVENT_CHAR) {
        return streamrec_handle_key(streamrec_state, ctx,
                                    (uint8_t)event->data.ch);
    }
    return false;
}

static void streamrec_title(solar_os_context_t *ctx, char *buffer,
                            size_t buffer_len)
{
    (void)ctx;
    if (buffer == NULL || buffer_len == 0U) {
        return;
    }
    if (streamrec_state == NULL || streamrec_state->final_path[0] == '\0') {
        strlcpy(buffer, "streamrec", buffer_len);
        return;
    }
    snprintf(buffer, buffer_len, "streamrec: %s",
             streamrec_basename(streamrec_state->final_path));
}

const solar_os_app_t solar_os_streamrec_app = {
    .name = "streamrec",
    .summary = "SD-only streaming radio recorder",
    .app_class = SOLAR_OS_APP_CLASS_TUI,
    .flags = SOLAR_OS_APP_FLAG_RESUMABLE | SOLAR_OS_APP_FLAG_TEXT_EVENTS,
    .start = streamrec_start,
    .suspend = streamrec_suspend,
    .resume = streamrec_resume,
    .stop = streamrec_stop,
    .event = streamrec_event,
    .title = streamrec_title,
    .tick_interval_ms = STREAMREC_TICK_MS,
    .tick_deadline_ms = STREAMREC_TICK_DEADLINE_MS,
    .worker_stack_bytes = STREAMREC_TASK_STACK,
    .worker_stack_external = false,
};
