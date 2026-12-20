#include "solar_os_streamrec_icy.h"

void solar_os_streamrec_icy_init(solar_os_streamrec_icy_t *icy,
                                 uint32_t interval)
{
    icy->interval = interval;
    icy->audio_remaining = interval;
    icy->metadata_remaining = 0U;
    icy->length_pending = false;
}

int solar_os_streamrec_icy_process(solar_os_streamrec_icy_t *icy,
                                   const uint8_t *data,
                                   size_t length,
                                   solar_os_streamrec_icy_sink_fn sink,
                                   void *user)
{
    if (icy->interval == 0U) {
        return length == 0U ? 0 : sink(data, length, user);
    }

    while (length > 0U) {
        if (icy->metadata_remaining > 0U) {
            const size_t count = length < icy->metadata_remaining ?
                length : (size_t)icy->metadata_remaining;
            data += count;
            length -= count;
            icy->metadata_remaining -= (uint32_t)count;
            if (icy->metadata_remaining == 0U) {
                icy->audio_remaining = icy->interval;
            }
            continue;
        }

        if (icy->length_pending) {
            const uint8_t metadata_length = *data++;
            length--;
            icy->length_pending = false;
            icy->metadata_remaining = (uint32_t)metadata_length * 16U;
            if (icy->metadata_remaining == 0U) {
                icy->audio_remaining = icy->interval;
            }
            continue;
        }

        if (icy->audio_remaining == 0U) {
            icy->length_pending = true;
            continue;
        }

        const size_t count = length < icy->audio_remaining ?
            length : (size_t)icy->audio_remaining;
        const int result = sink(data, count, user);
        if (result != 0) {
            return result;
        }
        data += count;
        length -= count;
        icy->audio_remaining -= (uint32_t)count;
        if (icy->audio_remaining == 0U) {
            icy->length_pending = true;
        }
    }

    return 0;
}
