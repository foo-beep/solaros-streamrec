#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "solar_os_streamrec_icy.h"

typedef struct {
    uint8_t data[256];
    size_t length;
    int fail_after;
} capture_t;

static int capture(const uint8_t *data, size_t length, void *user)
{
    capture_t *output = user;
    if (output->fail_after >= 0 &&
        output->length >= (size_t)output->fail_after) {
        return -1;
    }
    assert(output->length + length <= sizeof(output->data));
    memcpy(output->data + output->length, data, length);
    output->length += length;
    return 0;
}

static void test_plain(void)
{
    solar_os_streamrec_icy_t icy;
    capture_t output = {.fail_after = -1};
    const uint8_t input[] = "plain audio";
    solar_os_streamrec_icy_init(&icy, 0U);
    assert(solar_os_streamrec_icy_process(&icy, input, sizeof(input) - 1U,
                                           capture, &output) == 0);
    assert(output.length == sizeof(input) - 1U);
    assert(memcmp(output.data, input, output.length) == 0);
}

static void test_metadata_across_chunks(void)
{
    solar_os_streamrec_icy_t icy;
    capture_t output = {.fail_after = -1};
    const uint8_t input[] = {
        'a', 'a', 'a', 'a', 1U,
        0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U,
        8U, 9U, 10U, 11U, 12U, 13U, 14U, 15U,
        'b', 'b', 'b', 'b', 0U,
        'c', 'c', 'c', 'c'
    };
    const uint8_t expected[] = {'a', 'a', 'a', 'a', 'b', 'b', 'b', 'b',
                                'c', 'c', 'c', 'c'};
    solar_os_streamrec_icy_init(&icy, 4U);
    for (size_t i = 0U; i < sizeof(input); i++) {
        assert(solar_os_streamrec_icy_process(&icy, input + i, 1U,
                                               capture, &output) == 0);
    }
    assert(output.length == sizeof(expected));
    assert(memcmp(output.data, expected, sizeof(expected)) == 0);
}

static void test_metadata_boundaries(void)
{
    solar_os_streamrec_icy_t icy;
    capture_t output = {.fail_after = -1};
    const uint8_t input[] = {
        '1', '2', 2U,
        0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U,
        8U, 9U, 10U, 11U, 12U, 13U, 14U, 15U,
        16U, 17U, 18U, 19U, 20U, 21U, 22U, 23U,
        24U, 25U, 26U, 27U, 28U, 29U, 30U, 31U,
        '3', '4'
    };
    const uint8_t expected[] = {'1', '2', '3', '4'};
    solar_os_streamrec_icy_init(&icy, 2U);
    assert(solar_os_streamrec_icy_process(&icy, input, 3U,
                                           capture, &output) == 0);
    assert(solar_os_streamrec_icy_process(&icy, input + 3U, 1U,
                                           capture, &output) == 0);
    assert(solar_os_streamrec_icy_process(&icy, input + 4U,
                                           sizeof(input) - 4U,
                                           capture, &output) == 0);
    assert(output.length == sizeof(expected));
    assert(memcmp(output.data, expected, sizeof(expected)) == 0);
}

static void test_sink_error(void)
{
    solar_os_streamrec_icy_t icy;
    capture_t output = {.fail_after = 0};
    const uint8_t input[] = "abc";
    solar_os_streamrec_icy_init(&icy, 0U);
    assert(solar_os_streamrec_icy_process(&icy, input, sizeof(input) - 1U,
                                           capture, &output) != 0);
}

int main(void)
{
    test_plain();
    test_metadata_across_chunks();
    test_metadata_boundaries();
    test_sink_error();
    puts("streamrec ICY tests passed");
    return 0;
}
