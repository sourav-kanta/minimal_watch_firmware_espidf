#include <ble_types.h>
#include <ble_consts.h>
#include <ble_multichunk_handler.h>
#include <esp_rom_crc.h>

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define TEST_OPCODE                 0x42U
#define TEST_REQ_APP                0x17U
#define TEST_REQ_APP_ALT            0x29U
#define TEST_PAYLOAD_SIZE           40U
#define TEST_FIRST_CHUNK_SIZE       10U
#define TEST_CRC_SIZE               4U

#define MULTICHUNK_HEADER_SIZE      6U
#define MULTICHUNK_CHUNK_ID_SIZE    1U
#define FIRST_CHUNK_MAX_DATA        (BLE_MAX_PAYLOAD_SIZE - MULTICHUNK_HEADER_SIZE)
#define SUBSEQUENT_CHUNK_MAX_DATA   (BLE_MAX_PAYLOAD_SIZE - MULTICHUNK_CHUNK_ID_SIZE)

static uint8_t captured_data[BLE_MAX_MULTICHUNK_SIZE];
static uint16_t captured_len;
static ble_opcode_t captured_opcode;
static uint8_t captured_req_app;
static uint32_t handler_call_count;
static bool fuzz_mode;

static uint32_t next_rand(uint32_t *state)
{
    *state = (*state) * 1664525U + 1013904223U;
    return *state;
}

static void capture_response(const ble_multichunk_msg_t *msg)
{
    assert(msg != NULL);
    assert(msg->len <= sizeof(captured_data));

    if (fuzz_mode) {
        assert(msg->len > 0U);
        assert(msg->data != NULL);
        handler_call_count++;
        free(msg->data);
        return;
    }

    captured_opcode = msg->opcode;
    captured_req_app = msg->req_app;
    captured_len = msg->len;

    if (msg->len > 0U) {
        assert(msg->data != NULL);
        memcpy(captured_data, msg->data, msg->len);
    }

    handler_call_count++;
    free(msg->data);
}

static void reset_capture(void)
{
    memset(captured_data, 0, sizeof(captured_data));
    captured_len = 0U;
    captured_opcode = 0U;
    captured_req_app = 0U;
    handler_call_count = 0U;
}

static void reset_environment(void)
{
    fuzz_mode = false;
    parse_new_chunk(NULL, NULL);
    reset_capture();
}

static void make_payload(uint8_t *data, uint16_t len)
{
    for (uint16_t i = 0U; i < len; i++) {
        data[i] = (uint8_t)((i * 37U + 13U) & 0xFFU);
    }
}

static void feed_chunk(const uint8_t *payload,
                       uint8_t len,
                       uint8_t req_app)
{
    ble_msg_t msg = {0};

    assert(payload != NULL);
    assert(len <= BLE_MAX_PAYLOAD_SIZE);

    msg.hdr.req_app = req_app;
    msg.hdr.len = len;

    if (len > 0U) {
        memcpy(msg.payload, payload, len);
    }

    parse_new_chunk(&msg, capture_response);
}

static void send_initial_chunk(uint8_t opcode,
                               uint8_t total_chunks,
                               uint16_t total_size,
                               uint8_t chunk_id,
                               const uint8_t *data,
                               uint8_t data_len,
                               uint8_t req_app)
{
    uint8_t payload[BLE_MAX_PAYLOAD_SIZE] = {0};

    assert(MULTICHUNK_HEADER_SIZE + data_len <= sizeof(payload));

    payload[0] = BLE_MULTICHUNK_MAGIC;
    payload[1] = opcode;
    payload[2] = total_chunks;
    payload[3] = (uint8_t)((total_size >> 8) & 0xFFU);
    payload[4] = (uint8_t)(total_size & 0xFFU);
    payload[5] = chunk_id;

    if (data_len > 0U) {
        assert(data != NULL);
        memcpy(&payload[MULTICHUNK_HEADER_SIZE], data, data_len);
    }

    feed_chunk(payload, (uint8_t)(MULTICHUNK_HEADER_SIZE + data_len), req_app);
}

static void assert_last_response(const uint8_t *expected_data,
                                 uint16_t expected_len,
                                 ble_opcode_t expected_opcode,
                                 uint8_t expected_req_app,
                                 uint32_t expected_calls)
{
    assert(handler_call_count == expected_calls);
    assert(captured_len == expected_len);
    assert(captured_opcode == expected_opcode);
    assert(captured_req_app == expected_req_app);

    if (expected_len > 0U) {
        assert(memcmp(captured_data, expected_data, expected_len) == 0);
    }
}

static void assert_response(const uint8_t *expected_data,
                            uint16_t expected_len,
                            ble_opcode_t expected_opcode,
                            uint8_t expected_req_app)
{
    assert_last_response(expected_data,
                         expected_len,
                         expected_opcode,
                         expected_req_app,
                         1U);
}

/*
 * Sends a multichunk transfer.
 *
 * When crc_inline is true and crc_continuation_count is 0, up to 4 CRC bytes
 * that fit in the final data chunk are appended inline and any remaining CRC
 * bytes are sent in a continuation message. When crc_continuation_count > 0
 * and crc_inline is true, crc_continuation_sizes[0] sets the exact inline CRC
 * count and subsequent entries split the remaining continuation messages.
 */
static void send_transfer_ex(const uint8_t *data,
                             uint16_t len,
                             uint8_t first_chunk_size,
                             bool crc_inline,
                             const uint8_t *crc_continuation_sizes,
                             uint8_t crc_continuation_count,
                             uint8_t req_app,
                             uint32_t crc_xor)
{
    uint8_t crc_bytes[TEST_CRC_SIZE];
    uint8_t payload[BLE_MAX_PAYLOAD_SIZE];

    assert(data != NULL);
    assert(len > 0U);
    assert(len <= BLE_MAX_MULTICHUNK_SIZE);
    assert(first_chunk_size > 0U);
    assert(first_chunk_size <= FIRST_CHUNK_MAX_DATA);

    uint16_t first_data_count = len < first_chunk_size ? len : first_chunk_size;
    uint16_t remaining = (uint16_t)(len - first_data_count);
    uint16_t total_chunks =
        (uint16_t)(1U + (remaining + SUBSEQUENT_CHUNK_MAX_DATA - 1U) /
                        SUBSEQUENT_CHUNK_MAX_DATA);

    assert(total_chunks <= UINT8_MAX);

    uint32_t crc = esp_rom_crc32_le(0U, data, len) ^ crc_xor;

    crc_bytes[0] = (uint8_t)((crc >> 24) & 0xFFU);
    crc_bytes[1] = (uint8_t)((crc >> 16) & 0xFFU);
    crc_bytes[2] = (uint8_t)((crc >> 8) & 0xFFU);
    crc_bytes[3] = (uint8_t)(crc & 0xFFU);

    uint16_t data_offset = 0U;
    uint8_t chunk_id = 0U;

    while (data_offset < len) {
        memset(payload, 0, sizeof(payload));

        uint16_t header_size;
        uint16_t data_count;
        uint16_t message_len;

        if (chunk_id == 0U) {
            header_size = MULTICHUNK_HEADER_SIZE;
            data_count = (uint16_t)(len - data_offset);
            if (data_count > first_chunk_size) {
                data_count = first_chunk_size;
            }

            payload[0] = BLE_MULTICHUNK_MAGIC;
            payload[1] = (uint8_t)TEST_OPCODE;
            payload[2] = (uint8_t)total_chunks;
            payload[3] = (uint8_t)((len >> 8) & 0xFFU);
            payload[4] = (uint8_t)(len & 0xFFU);
            payload[5] = chunk_id;
        } else {
            header_size = MULTICHUNK_CHUNK_ID_SIZE;
            data_count = (uint16_t)(len - data_offset);
            if (data_count > SUBSEQUENT_CHUNK_MAX_DATA) {
                data_count = SUBSEQUENT_CHUNK_MAX_DATA;
            }

            payload[0] = chunk_id;
        }

        memcpy(&payload[header_size], &data[data_offset], data_count);

        message_len = (uint16_t)(header_size + data_count);
        data_offset = (uint16_t)(data_offset + data_count);

        bool final_chunk = (data_offset == len);

        if (final_chunk && crc_inline) {
            uint16_t max_inline = (uint16_t)(sizeof(payload) - message_len);
            uint16_t inline_crc_count =
                max_inline < TEST_CRC_SIZE ? max_inline : TEST_CRC_SIZE;

            if (crc_continuation_count > 0U) {
                inline_crc_count = crc_continuation_sizes[0];
                assert(inline_crc_count <= TEST_CRC_SIZE);
            }

            assert(message_len + inline_crc_count <= sizeof(payload));

            if (inline_crc_count > 0U) {
                memcpy(&payload[message_len], crc_bytes, inline_crc_count);
                message_len = (uint16_t)(message_len + inline_crc_count);
            }

            feed_chunk(payload, (uint8_t)message_len, req_app);

            if (inline_crc_count < TEST_CRC_SIZE) {
                uint8_t crc_offset = (uint8_t)inline_crc_count;

                for (uint8_t i = 1U; i < crc_continuation_count; i++) {
                    uint8_t continuation_len = crc_continuation_sizes[i];
                    assert(continuation_len > 0U);
                    assert(crc_offset + continuation_len <= TEST_CRC_SIZE);

                    feed_chunk(&crc_bytes[crc_offset], continuation_len, req_app);
                    crc_offset = (uint8_t)(crc_offset + continuation_len);
                }

                if (crc_offset < TEST_CRC_SIZE) {
                    feed_chunk(&crc_bytes[crc_offset],
                               (uint8_t)(TEST_CRC_SIZE - crc_offset),
                               req_app);
                }
            }
        } else {
            feed_chunk(payload, (uint8_t)message_len, req_app);
        }

        chunk_id++;
    }

    if (!crc_inline) {
        uint8_t crc_offset = 0U;

        for (uint8_t i = 0U; i < crc_continuation_count; i++) {
            uint8_t continuation_len = crc_continuation_sizes[i];
            assert(continuation_len > 0U);
            assert(crc_offset + continuation_len <= TEST_CRC_SIZE);

            feed_chunk(&crc_bytes[crc_offset], continuation_len, req_app);
            crc_offset = (uint8_t)(crc_offset + continuation_len);
        }

        if (crc_offset < TEST_CRC_SIZE) {
            feed_chunk(&crc_bytes[crc_offset],
                       (uint8_t)(TEST_CRC_SIZE - crc_offset),
                       req_app);
        }
    }
}

static void send_transfer(const uint8_t *data,
                          uint16_t len,
                          uint8_t first_chunk_size,
                          bool crc_inline,
                          const uint8_t *crc_continuation_sizes,
                          uint8_t crc_continuation_count,
                          uint8_t req_app)
{
    send_transfer_ex(data,
                     len,
                     first_chunk_size,
                     crc_inline,
                     crc_continuation_sizes,
                     crc_continuation_count,
                     req_app,
                     0U);
}

static void assert_auto_recovery(void)
{
    uint8_t recovery_data[TEST_PAYLOAD_SIZE];
    make_payload(recovery_data, sizeof(recovery_data));

    reset_capture();

    send_transfer(recovery_data,
                  sizeof(recovery_data),
                  sizeof(recovery_data),
                  true,
                  NULL,
                  0U,
                  TEST_REQ_APP);

    assert_response(recovery_data,
                    sizeof(recovery_data),
                    TEST_OPCODE,
                    TEST_REQ_APP);
}

/*
 * Test: True single-chunk transfer with inline CRC.
 *
 * Description: Sends a 40-byte payload entirely inside chunk 0 with all 4 CRC
 * bytes appended inline (total_chunks == 1).
 * Outcome: Callback fires once with exact payload, opcode, and req_app.
 */
static void test_single_chunk_transfer(void)
{
    printf("[TEST] test_single_chunk_transfer\n");

    reset_environment();

    uint8_t data[TEST_PAYLOAD_SIZE];
    make_payload(data, sizeof(data));

    send_transfer(data,
                  sizeof(data),
                  sizeof(data),
                  true,
                  NULL,
                  0U,
                  TEST_REQ_APP);

    assert_response(data, sizeof(data), TEST_OPCODE, TEST_REQ_APP);
}

/*
 * Test: Minimum 1-byte payload with inline CRC, repeated back-to-back.
 *
 * Description: Sends two consecutive 1-byte single-chunk transfers with inline
 * CRC and different req_app values without calling manual reset between them.
 * Outcome: Both callbacks fire in order with matching byte, opcode, and req_app.
 */
static void test_one_byte_payload_inline_crc(void)
{
    printf("[TEST] test_one_byte_payload_inline_crc\n");

    reset_environment();

    uint8_t data[1] = {0xA7U};

    send_transfer(data,
                  sizeof(data),
                  FIRST_CHUNK_MAX_DATA,
                  true,
                  NULL,
                  0U,
                  TEST_REQ_APP);

    assert_last_response(data, sizeof(data), TEST_OPCODE, TEST_REQ_APP, 1U);

    data[0] = 0x5CU;
    send_transfer(data,
                  sizeof(data),
                  FIRST_CHUNK_MAX_DATA,
                  true,
                  NULL,
                  0U,
                  TEST_REQ_APP_ALT);

    assert_last_response(data, sizeof(data), TEST_OPCODE, TEST_REQ_APP_ALT, 2U);
}

/*
 * Test: Multi-chunk transfer with separate CRC message.
 *
 * Description: Sends a 600-byte payload starting with a 10-byte first chunk
 * followed by full continuation chunks and a standalone 4-byte CRC message.
 * Outcome: Callback fires once with exact 600-byte payload, opcode, and req_app.
 */
static void test_multiple_chunk_transfer(void)
{
    printf("[TEST] test_multiple_chunk_transfer\n");

    reset_environment();

    static uint8_t data[600];
    make_payload(data, sizeof(data));

    send_transfer(data,
                  sizeof(data),
                  TEST_FIRST_CHUNK_SIZE,
                  false,
                  NULL,
                  0U,
                  TEST_REQ_APP);

    assert_response(data, sizeof(data), TEST_OPCODE, TEST_REQ_APP);
}

/*
 * Test: CRC delivered one byte per message.
 *
 * Description: Sends a 40-byte multi-chunk transfer followed by four separate
 * 1-byte continuation messages carrying the CRC32 value.
 * Outcome: Parser reassembles the CRC and invokes the callback once with valid data.
 */
static void test_crc_split_into_single_bytes(void)
{
    printf("[TEST] test_crc_split_into_single_bytes\n");

    reset_environment();

    uint8_t data[TEST_PAYLOAD_SIZE];
    const uint8_t crc_sizes[] = {1U, 1U, 1U, 1U};

    make_payload(data, sizeof(data));

    send_transfer(data,
                  sizeof(data),
                  TEST_FIRST_CHUNK_SIZE,
                  false,
                  crc_sizes,
                  sizeof(crc_sizes),
                  TEST_REQ_APP);

    assert_response(data, sizeof(data), TEST_OPCODE, TEST_REQ_APP);
}

/*
 * Test: CRC split across final data chunk and continuation messages.
 *
 * Description: Appends 1 CRC byte inline on the final data chunk, 2 bytes in
 * the first continuation message, and the final 1 byte in a second continuation.
 * Outcome: Parser reconstructs the full CRC and invokes the callback once with valid data.
 */
static void test_crc_split_across_data_and_continuation(void)
{
    printf("[TEST] test_crc_split_across_data_and_continuation\n");

    reset_environment();

    uint8_t data[TEST_PAYLOAD_SIZE];
    const uint8_t crc_sizes[] = {1U, 2U};

    make_payload(data, sizeof(data));

    send_transfer(data,
                  sizeof(data),
                  TEST_FIRST_CHUNK_SIZE,
                  true,
                  crc_sizes,
                  sizeof(crc_sizes),
                  TEST_REQ_APP);

    assert_response(data, sizeof(data), TEST_OPCODE, TEST_REQ_APP);
}

/*
 * Test: Inline CRC tail boundaries across single-chunk and two-chunk limits.
 *
 * Description: Sweeps payload lengths 240..245 and 489..493 back-to-back without
 * manual reset so 4, 3, 2, 1, and 0 CRC bytes land inline on the final chunk.
 * Outcome: Every transfer completes exactly once with intact payload and req_app.
 */
static void test_inline_crc_boundaries(void)
{
    printf("[TEST] test_inline_crc_boundaries\n");

    static const uint16_t lengths[] = {
        240U, 241U, 242U, 243U, 244U, 245U,
        489U, 490U, 491U, 492U, 493U
    };
    static uint8_t data[493];

    reset_environment();
    make_payload(data, sizeof(data));

    uint32_t expected_calls = 0U;
    for (size_t i = 0U; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
        uint16_t len = lengths[i];
        uint8_t req_app = (uint8_t)(TEST_REQ_APP + i);

        send_transfer(data,
                      len,
                      FIRST_CHUNK_MAX_DATA,
                      true,
                      NULL,
                      0U,
                      req_app);

        expected_calls++;
        assert_last_response(data, len, TEST_OPCODE, req_app, expected_calls);
    }
}

/*
 * Test: Maximum 2048-byte payload with split CRC and inline CRC.
 *
 * Description: Sends a full BLE_MAX_MULTICHUNK_SIZE transfer with a separate
 * 4-byte CRC message, immediately followed by one using inline CRC without reset.
 * Outcome: Both callbacks fire with exact 2048-byte payload, opcode, and req_app.
 */
static void test_maximum_payload_transfer(void)
{
    printf("[TEST] test_maximum_payload_transfer\n");

    reset_environment();

    static uint8_t data[BLE_MAX_MULTICHUNK_SIZE];
    make_payload(data, sizeof(data));

    send_transfer(data,
                  sizeof(data),
                  FIRST_CHUNK_MAX_DATA - TEST_CRC_SIZE,
                  false,
                  NULL,
                  0U,
                  TEST_REQ_APP);

    assert_last_response(data, sizeof(data), TEST_OPCODE, TEST_REQ_APP, 1U);

    send_transfer(data,
                  sizeof(data),
                  FIRST_CHUNK_MAX_DATA,
                  true,
                  NULL,
                  0U,
                  TEST_REQ_APP_ALT);

    assert_last_response(data, sizeof(data), TEST_OPCODE, TEST_REQ_APP_ALT, 2U);
}

/*
 * Test: Mixed back-to-back transfers without manual parser reset.
 *
 * Description: Streams lengths 1, 40, 244, 600, and 2048 mixing single-chunk,
 * multi-chunk, inline CRC, and split CRC with distinct req_app values.
 * Outcome: All five transfers succeed sequentially with matching payloads and metadata.
 */
static void test_back_to_back_no_reset(void)
{
    printf("[TEST] test_back_to_back_no_reset\n");

    static const uint16_t lengths[] = {1U, 40U, 244U, 600U, BLE_MAX_MULTICHUNK_SIZE};
    static const uint8_t first_sizes[] = {1U, 40U, 244U, 10U, 244U};
    static const bool inline_flags[] = {true, true, true, false, true};
    static const uint8_t req_apps[] = {0x01U, 0x17U, 0x55U, 0xA0U, 0xFFU};
    static uint8_t data[BLE_MAX_MULTICHUNK_SIZE];

    reset_environment();
    make_payload(data, sizeof(data));

    for (size_t i = 0U; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
        send_transfer(data,
                      lengths[i],
                      first_sizes[i],
                      inline_flags[i],
                      NULL,
                      0U,
                      req_apps[i]);

        assert_last_response(data,
                             lengths[i],
                             TEST_OPCODE,
                             req_apps[i],
                             (uint32_t)(i + 1U));
    }
}

/*
 * Test: Mismatched req_app on continuation and CRC messages.
 *
 * Description: Starts a 2-chunk transfer with TEST_REQ_APP and sends chunk 1
 * and the CRC continuation tagged with TEST_REQ_APP_ALT.
 * Outcome: Mismatch is non-fatal (warning only); callback fires once retaining chunk 0's req_app.
 */
static void test_req_app_mismatch_nonfatal(void)
{
    printf("[TEST] test_req_app_mismatch_nonfatal\n");

    reset_environment();

    uint8_t data[TEST_PAYLOAD_SIZE];
    uint8_t chunk[BLE_MAX_PAYLOAD_SIZE] = {0};
    uint8_t crc_bytes[TEST_CRC_SIZE];

    make_payload(data, sizeof(data));

    uint32_t crc = esp_rom_crc32_le(0U, data, sizeof(data));
    crc_bytes[0] = (uint8_t)((crc >> 24) & 0xFFU);
    crc_bytes[1] = (uint8_t)((crc >> 16) & 0xFFU);
    crc_bytes[2] = (uint8_t)((crc >> 8) & 0xFFU);
    crc_bytes[3] = (uint8_t)(crc & 0xFFU);

    send_initial_chunk(TEST_OPCODE,
                       2U,
                       sizeof(data),
                       0U,
                       data,
                       TEST_FIRST_CHUNK_SIZE,
                       TEST_REQ_APP);

    uint8_t rem = (uint8_t)(sizeof(data) - TEST_FIRST_CHUNK_SIZE);
    chunk[0] = 1U;
    memcpy(&chunk[1], &data[TEST_FIRST_CHUNK_SIZE], rem);
    feed_chunk(chunk, (uint8_t)(1U + rem), TEST_REQ_APP_ALT);

    feed_chunk(crc_bytes, TEST_CRC_SIZE, TEST_REQ_APP_ALT);

    assert_response(data, sizeof(data), TEST_OPCODE, TEST_REQ_APP);
}

/*
 * Test: Initial header rejection branches with automatic recovery.
 *
 * Description: Exercises len == 0, len == 5, len == 6, len == BLE_MAX_PAYLOAD_SIZE + 1,
 * invalid magic, total_chunks == 0, total_size == 0, total_size == 2049,
 * total_size == 0xFFFF, and non-zero initial chunk_id.
 * Outcome: Each case drops the transfer (0 callbacks) and auto-recovers for a valid transfer without manual reset.
 */
static void test_header_rejections_with_auto_recovery(void)
{
    printf("[TEST] test_header_rejections_with_auto_recovery\n");

    uint8_t dummy[16];
    make_payload(dummy, sizeof(dummy));

    reset_environment();
    feed_chunk(dummy, 0U, TEST_REQ_APP);
    assert(handler_call_count == 0U);
    assert_auto_recovery();

    reset_environment();
    uint8_t short_hdr[5] = {BLE_MULTICHUNK_MAGIC, TEST_OPCODE, 1U, 0U, 10U};
    feed_chunk(short_hdr, sizeof(short_hdr), TEST_REQ_APP);
    assert(handler_call_count == 0U);
    assert_auto_recovery();

    reset_environment();
    send_initial_chunk(TEST_OPCODE, 1U, 10U, 0U, NULL, 0U, TEST_REQ_APP);
    assert(handler_call_count == 0U);
    assert_auto_recovery();

    reset_environment();
    ble_msg_t oversized = {0};
    oversized.hdr.req_app = TEST_REQ_APP;
    oversized.hdr.len = BLE_MAX_PAYLOAD_SIZE + 1U;
    parse_new_chunk(&oversized, capture_response);
    assert(handler_call_count == 0U);
    assert_auto_recovery();

    reset_environment();
    uint8_t bad_magic[16] = {0xAAU, TEST_OPCODE, 1U, 0U, 10U, 0U};
    feed_chunk(bad_magic, sizeof(bad_magic), TEST_REQ_APP);
    assert(handler_call_count == 0U);
    assert_auto_recovery();

    reset_environment();
    send_initial_chunk(TEST_OPCODE, 0U, 10U, 0U, dummy, 10U, TEST_REQ_APP);
    assert(handler_call_count == 0U);
    assert_auto_recovery();

    reset_environment();
    send_initial_chunk(TEST_OPCODE, 1U, 0U, 0U, NULL, 0U, TEST_REQ_APP);
    assert(handler_call_count == 0U);
    assert_auto_recovery();

    reset_environment();
    send_initial_chunk(TEST_OPCODE,
                       9U,
                       (uint16_t)(BLE_MAX_MULTICHUNK_SIZE + 1U),
                       0U,
                       dummy,
                       10U,
                       TEST_REQ_APP);
    assert(handler_call_count == 0U);
    assert_auto_recovery();

    reset_environment();
    send_initial_chunk(TEST_OPCODE, 255U, 0xFFFFU, 0U, dummy, 10U, TEST_REQ_APP);
    assert(handler_call_count == 0U);
    assert_auto_recovery();

    reset_environment();
    send_initial_chunk(TEST_OPCODE, 1U, 10U, 1U, dummy, 10U, TEST_REQ_APP);
    assert(handler_call_count == 0U);
    assert_auto_recovery();
}

/*
 * Test: Continuation chunk and trailing-byte rejection branches with automatic recovery.
 *
 * Description: Exercises skipped chunk_id, duplicate chunk_id, 1-byte subsequent chunk,
 * data complete before total_chunks, final chunk short of total_size, and extra trailing
 * bytes after both inline CRC and standalone CRC continuation.
 * Outcome: Each case drops the transfer (0 callbacks) and auto-recovers without manual reset.
 */
static void test_chunk_rejections_with_auto_recovery(void)
{
    printf("[TEST] test_chunk_rejections_with_auto_recovery\n");

    static uint8_t data[600];
    static uint8_t with_extra[BLE_MAX_PAYLOAD_SIZE];
    uint8_t chunk[BLE_MAX_PAYLOAD_SIZE];
    uint8_t small[TEST_PAYLOAD_SIZE];
    make_payload(data, sizeof(data));
    make_payload(small, sizeof(small));

    reset_environment();
    send_initial_chunk(TEST_OPCODE, 4U, sizeof(data), 0U, data, TEST_FIRST_CHUNK_SIZE, TEST_REQ_APP);
    memset(chunk, 0, sizeof(chunk));
    chunk[0] = 2U;
    memcpy(&chunk[1], &data[TEST_FIRST_CHUNK_SIZE], SUBSEQUENT_CHUNK_MAX_DATA);
    feed_chunk(chunk, BLE_MAX_PAYLOAD_SIZE, TEST_REQ_APP);
    assert(handler_call_count == 0U);
    assert_auto_recovery();

    reset_environment();
    send_initial_chunk(TEST_OPCODE, 4U, sizeof(data), 0U, data, TEST_FIRST_CHUNK_SIZE, TEST_REQ_APP);
    memset(chunk, 0, sizeof(chunk));
    chunk[0] = 0U;
    memcpy(&chunk[1], &data[TEST_FIRST_CHUNK_SIZE], SUBSEQUENT_CHUNK_MAX_DATA);
    feed_chunk(chunk, BLE_MAX_PAYLOAD_SIZE, TEST_REQ_APP);
    assert(handler_call_count == 0U);
    assert_auto_recovery();

    reset_environment();
    send_initial_chunk(TEST_OPCODE, 4U, sizeof(data), 0U, data, TEST_FIRST_CHUNK_SIZE, TEST_REQ_APP);
    chunk[0] = 1U;
    feed_chunk(chunk, 1U, TEST_REQ_APP);
    assert(handler_call_count == 0U);
    assert_auto_recovery();

    reset_environment();
    send_initial_chunk(TEST_OPCODE, 3U, 20U, 0U, data, 10U, TEST_REQ_APP);
    chunk[0] = 1U;
    memcpy(&chunk[1], &data[10], 15U);
    feed_chunk(chunk, 16U, TEST_REQ_APP);
    assert(handler_call_count == 0U);
    assert_auto_recovery();

    reset_environment();
    send_initial_chunk(TEST_OPCODE, 2U, 30U, 0U, data, 10U, TEST_REQ_APP);
    chunk[0] = 1U;
    memcpy(&chunk[1], &data[10], 10U);
    feed_chunk(chunk, 11U, TEST_REQ_APP);
    assert(handler_call_count == 0U);
    assert_auto_recovery();

    uint32_t crc = esp_rom_crc32_le(0U, small, sizeof(small));
    reset_environment();
    memset(with_extra, 0, sizeof(with_extra));
    with_extra[0] = BLE_MULTICHUNK_MAGIC;
    with_extra[1] = (uint8_t)TEST_OPCODE;
    with_extra[2] = 1U;
    with_extra[3] = 0U;
    with_extra[4] = sizeof(small);
    with_extra[5] = 0U;
    memcpy(&with_extra[MULTICHUNK_HEADER_SIZE], small, sizeof(small));
    uint8_t pos = (uint8_t)(MULTICHUNK_HEADER_SIZE + sizeof(small));
    with_extra[pos++] = (uint8_t)((crc >> 24) & 0xFFU);
    with_extra[pos++] = (uint8_t)((crc >> 16) & 0xFFU);
    with_extra[pos++] = (uint8_t)((crc >> 8) & 0xFFU);
    with_extra[pos++] = (uint8_t)(crc & 0xFFU);
    with_extra[pos++] = 0xEEU;
    feed_chunk(with_extra, pos, TEST_REQ_APP);
    assert(handler_call_count == 0U);
    assert_auto_recovery();

    uint8_t crc_with_extra[TEST_CRC_SIZE + 1U] = {
        (uint8_t)((crc >> 24) & 0xFFU),
        (uint8_t)((crc >> 16) & 0xFFU),
        (uint8_t)((crc >> 8) & 0xFFU),
        (uint8_t)(crc & 0xFFU),
        0xEEU
    };
    reset_environment();
    send_initial_chunk(TEST_OPCODE, 1U, sizeof(small), 0U, small, sizeof(small), TEST_REQ_APP);
    feed_chunk(crc_with_extra, sizeof(crc_with_extra), TEST_REQ_APP);
    assert(handler_call_count == 0U);
    assert_auto_recovery();
}

/*
 * Test: CRC mismatch rejection with automatic recovery.
 *
 * Description: Corrupts CRC32 bits across single-chunk inline CRC, multi-chunk
 * split CRC, and inline-plus-continuation CRC transfers.
 * Outcome: Each corrupted transfer is rejected (0 callbacks) and auto-recovers without manual reset.
 */
static void test_crc_mismatch_auto_recovery(void)
{
    printf("[TEST] test_crc_mismatch_auto_recovery\n");

    uint8_t small[TEST_PAYLOAD_SIZE];
    static uint8_t large[600];
    const uint8_t crc_split[] = {1U, 2U};

    make_payload(small, sizeof(small));
    make_payload(large, sizeof(large));

    reset_environment();
    send_transfer_ex(small, sizeof(small), sizeof(small), true, NULL, 0U, TEST_REQ_APP, 0x00000001U);
    assert(handler_call_count == 0U);
    assert_auto_recovery();

    reset_environment();
    send_transfer_ex(large, sizeof(large), TEST_FIRST_CHUNK_SIZE, false, NULL, 0U, TEST_REQ_APP, 0x01000000U);
    assert(handler_call_count == 0U);
    assert_auto_recovery();

    reset_environment();
    send_transfer_ex(small, sizeof(small), TEST_FIRST_CHUNK_SIZE, true, crc_split, sizeof(crc_split), TEST_REQ_APP, 0x80000000U);
    assert(handler_call_count == 0U);
    assert_auto_recovery();
}

/*
 * Test: Manual reset after an incomplete chunk sequence.
 *
 * Description: Sends chunk 0 of a 4-chunk 600-byte transfer, calls manual reset
 * via parse_new_chunk(NULL, NULL), and then sends a valid single-chunk transfer.
 * Outcome: Incomplete transfer produces 0 callbacks and the post-reset transfer succeeds cleanly.
 */
static void test_reset_incomplete_transfer(void)
{
    printf("[TEST] test_reset_incomplete_transfer\n");

    static uint8_t data[600];
    make_payload(data, sizeof(data));

    reset_environment();
    send_initial_chunk(TEST_OPCODE, 4U, sizeof(data), 0U, data, TEST_FIRST_CHUNK_SIZE, TEST_REQ_APP);
    assert(handler_call_count == 0U);

    reset_environment();

    uint8_t valid_data[TEST_PAYLOAD_SIZE];
    make_payload(valid_data, sizeof(valid_data));

    send_transfer(valid_data,
                  sizeof(valid_data),
                  sizeof(valid_data),
                  true,
                  NULL,
                  0U,
                  TEST_REQ_APP);

    assert_response(valid_data, sizeof(valid_data), TEST_OPCODE, TEST_REQ_APP);
}

/*
 * Test: Manual reset after truncated inline CRC.
 *
 * Description: Sends a full single-chunk payload with only 2 of 4 CRC bytes,
 * calls manual reset, and follows with a valid single-chunk transfer.
 * Outcome: Truncated transfer produces 0 callbacks and the subsequent transfer succeeds cleanly.
 */
static void test_incomplete_crc_reset(void)
{
    printf("[TEST] test_incomplete_crc_reset\n");

    uint8_t data[TEST_PAYLOAD_SIZE];
    uint8_t payload[BLE_MAX_PAYLOAD_SIZE];

    reset_environment();
    make_payload(data, sizeof(data));

    payload[0] = BLE_MULTICHUNK_MAGIC;
    payload[1] = (uint8_t)TEST_OPCODE;
    payload[2] = 1U;
    payload[3] = 0U;
    payload[4] = sizeof(data);
    payload[5] = 0U;
    memcpy(&payload[MULTICHUNK_HEADER_SIZE], data, sizeof(data));

    uint16_t message_len = MULTICHUNK_HEADER_SIZE + sizeof(data);
    uint32_t crc = esp_rom_crc32_le(0U, data, sizeof(data));
    payload[message_len++] = (uint8_t)((crc >> 24) & 0xFFU);
    payload[message_len++] = (uint8_t)((crc >> 16) & 0xFFU);

    feed_chunk(payload, (uint8_t)message_len, TEST_REQ_APP);
    assert(handler_call_count == 0U);

    reset_environment();

    send_transfer(data,
                  sizeof(data),
                  sizeof(data),
                  true,
                  NULL,
                  0U,
                  TEST_REQ_APP);

    assert_response(data, sizeof(data), TEST_OPCODE, TEST_REQ_APP);
}

/*
 * Test: Malformed single-packet fuzzing with per-packet reset.
 *
 * Description: Feeds 1000 pseudo-random payloads of lengths 0..250 with a reset
 * before each packet, then sends a valid single-chunk transfer.
 * Outcome: No random packet emits a callback, no crash/leak occurs, and the valid transfer passes.
 */
static void test_malformed_input_recovery(void)
{
    printf("[TEST] test_malformed_input_recovery\n");

    reset_environment();

    uint32_t seed = 0x12345678U;
    for (uint16_t i = 0U; i < 1000U; i++) {
        uint8_t payload[BLE_MAX_PAYLOAD_SIZE];
        uint8_t len = (uint8_t)(next_rand(&seed) % (BLE_MAX_PAYLOAD_SIZE + 1U));

        for (uint16_t j = 0U; j < len; j++) {
            payload[j] = (uint8_t)(next_rand(&seed) >> 24);
        }

        parse_new_chunk(NULL, NULL);
        feed_chunk(payload, len, TEST_REQ_APP);
        assert(handler_call_count == 0U);
    }

    reset_environment();
    assert_auto_recovery();
}

/*
 * Test: Stateful fuzzing without resetting between packets.
 *
 * Description: Feeds 5000 interleaved random, magic-prefixed header-boundary,
 * short/edge-length, and valid transfers back-to-back without resetting state,
 * followed by a final reset and valid recovery transfer.
 * Outcome: No crashes, sanitizer violations, or invalid outputs occur; final recovery transfer passes.
 */
static void test_stateful_fuzzing(void)
{
    printf("[TEST] test_stateful_fuzzing\n");

    reset_environment();
    fuzz_mode = true;

    uint32_t seed = 0xCAFEBABEU;
    uint8_t payload[BLE_MAX_PAYLOAD_SIZE];
    static uint8_t valid_data[128];
    make_payload(valid_data, sizeof(valid_data));

    for (uint32_t i = 0U; i < 5000U; i++) {
        uint32_t mode = next_rand(&seed) % 10U;

        if (mode < 4U) {
            uint8_t len = (uint8_t)(next_rand(&seed) % (BLE_MAX_PAYLOAD_SIZE + 1U));
            for (uint8_t j = 0U; j < len; j++) {
                payload[j] = (uint8_t)(next_rand(&seed) >> 24);
            }
            feed_chunk(payload, len, (uint8_t)(next_rand(&seed) >> 24));
        } else if (mode < 7U) {
            uint8_t len = (uint8_t)(next_rand(&seed) % (BLE_MAX_PAYLOAD_SIZE + 1U));
            for (uint8_t j = 0U; j < len; j++) {
                payload[j] = (uint8_t)(next_rand(&seed) >> 24);
            }
            if (len > 0U) {
                payload[0] = BLE_MULTICHUNK_MAGIC;
            }
            if (len >= MULTICHUNK_HEADER_SIZE) {
                uint16_t sz = (uint16_t)(next_rand(&seed) % (BLE_MAX_MULTICHUNK_SIZE + 32U));
                payload[1] = (uint8_t)TEST_OPCODE;
                payload[2] = (uint8_t)(next_rand(&seed) % 6U);
                payload[3] = (uint8_t)((sz >> 8) & 0xFFU);
                payload[4] = (uint8_t)(sz & 0xFFU);
                payload[5] = (uint8_t)(next_rand(&seed) % 4U);
            }
            feed_chunk(payload, len, (uint8_t)(next_rand(&seed) >> 24));
        } else if (mode < 9U) {
            uint32_t pick = next_rand(&seed) % 4U;
            uint8_t len = (pick == 0U) ? 1U :
                          (pick == 1U) ? 6U :
                          (uint8_t)(next_rand(&seed) % (BLE_MAX_PAYLOAD_SIZE + 1U));
            for (uint8_t j = 0U; j < len; j++) {
                payload[j] = (uint8_t)(next_rand(&seed) >> 24);
            }
            if (len > 0U) {
                payload[0] = (uint8_t)(next_rand(&seed) % 5U);
            }
            feed_chunk(payload, len, TEST_REQ_APP);
        } else {
            uint16_t sz = (uint16_t)(1U + (next_rand(&seed) % sizeof(valid_data)));
            uint8_t first = (uint8_t)(1U + (next_rand(&seed) % sz));
            bool inl = (next_rand(&seed) & 1U) != 0U;
            send_transfer(valid_data, sz, first, inl, NULL, 0U, TEST_REQ_APP);
        }
    }

    reset_environment();
    assert_auto_recovery();
}

static void test_task(void *arg)
{
    (void)arg;

    test_single_chunk_transfer();
    test_one_byte_payload_inline_crc();
    test_multiple_chunk_transfer();
    test_crc_split_into_single_bytes();
    test_crc_split_across_data_and_continuation();
    test_inline_crc_boundaries();
    test_maximum_payload_transfer();
    test_back_to_back_no_reset();
    test_req_app_mismatch_nonfatal();
    test_header_rejections_with_auto_recovery();
    test_chunk_rejections_with_auto_recovery();
    test_crc_mismatch_auto_recovery();
    test_reset_incomplete_transfer();
    test_incomplete_crc_reset();
    test_malformed_input_recovery();
    test_stateful_fuzzing();

    printf("\nAll multichunk handler tests passed.\n");
    exit(0);
}

int main(void)
{
    xTaskCreate(test_task,
                "ble_multichunk_test",
                8192,
                NULL,
                5,
                NULL);

    vTaskStartScheduler();
    return 0;
}
