#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t interval;
    uint32_t audio_remaining;
    uint32_t metadata_remaining;
    bool length_pending;
} solar_os_streamrec_icy_t;

typedef int (*solar_os_streamrec_icy_sink_fn)(const uint8_t *data,
                                               size_t length,
                                               void *user);

void solar_os_streamrec_icy_init(solar_os_streamrec_icy_t *icy,
                                 uint32_t interval);
int solar_os_streamrec_icy_process(solar_os_streamrec_icy_t *icy,
                                   const uint8_t *data,
                                   size_t length,
                                   solar_os_streamrec_icy_sink_fn sink,
                                   void *user);
