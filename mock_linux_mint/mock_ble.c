#include <stdio.h>
#include <stdbool.h>
#include "esp_err.h"
#include "esp_log.h"
#include <unistd.h>
#include <string.h>
#include <assert.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <runtime_manager.h>
#include <ble_request_handler.h>
#include <ble_response_handler.h>
#include <ble_types.h>
#include <ble_consts.h>
#include <ble_packet_handler.h>
#include <ble_fifo.h>
#include <driver/uart.h>
#include <event_manager.h>
#include <stdatomic.h>

#define TAG                     "BLE_MOCK"
#define SERIAL_FRAME_MAGIC      0x7E
#define SERIAL_MAX_PAYLOAD      512
#define MOCK_UART_TX_BUF_SIZE   2048
#define MOCK_UART_RX_BUF_SIZE   4096
#define MOCK_UART_NUM           UART_NUM_1

static TaskHandle_t serial_task_handle = NULL;
static atomic_bool serial_running = false;

static void write_serial_frame(uint8_t* src, uint16_t len) {
    if (!src || len == 0 || len > SERIAL_MAX_PAYLOAD) {
        ESP_LOGW(TAG, "Dropping invalid TX serial frame len=%u", (unsigned)len);
        return;
    }

    static uint8_t serial_buf[SERIAL_MAX_PAYLOAD + 3];
    serial_buf[0] = SERIAL_FRAME_MAGIC;
    serial_buf[1] = len & 0xFF;
    serial_buf[2] = (len >> 8) & 0xFF;
    memcpy(&serial_buf[3], src, len);
    int written = uart_write_bytes(MOCK_UART_NUM, serial_buf, len + 3);
    if (written != (int)(len + 3)) {
        ESP_LOGW(TAG, "Short UART1 write: %d/%u", written, (unsigned)(len + 3));
    }
}

static void serial_receive_task(void *arg)
{
    (void) arg;
    uint8_t buffer[(SERIAL_MAX_PAYLOAD + 3) * 4];
    uint8_t frame[SERIAL_MAX_PAYLOAD];

    size_t frame_pos = 0;
    size_t frame_len = 0;
    bool receiving = false;

    ESP_LOGI(TAG, "[QEMU MOCK] Serial receiver started");

    while (atomic_load(&serial_running)) {
        int count = uart_read_bytes(
            MOCK_UART_NUM,
            buffer,
            1,
            pdMS_TO_TICKS(100)
        );
        if(count <= 0) continue;
        size_t avail = 0;
        if (uart_get_buffered_data_len(MOCK_UART_NUM, &avail) == ESP_OK && avail > 0) {
            size_t to_read = avail < (sizeof(buffer) - 1) ? avail : (sizeof(buffer) - 1);
            int more = uart_read_bytes(MOCK_UART_NUM, buffer + 1, to_read, 0);
            if (more > 0) {
                count += more;
            }
        }

        ESP_LOGI(TAG, "Read %d bytes on UART1", count);

        for (int i = 0; i < count; i++) {
            uint8_t byte = buffer[i];

            if (!receiving) {
                if (byte == SERIAL_FRAME_MAGIC) {
                    receiving = true;
                    frame_pos = 0;
                    frame_len = 0;
                }
                continue;
            }

            if (frame_pos < 2) {
                frame_len |= ((size_t)byte << (frame_pos * 8));
                frame_pos++;

                if (frame_pos == 2 && (frame_len == 0 ||  frame_len > SERIAL_MAX_PAYLOAD)) {
                    ESP_LOGW(TAG, "Invalid serial frame length: %u", (unsigned)frame_len);
                    receiving = false;
                    frame_pos = 0;
                    frame_len = 0;
                }

                continue;
            }

            frame[frame_pos - 2] = byte;
            frame_pos++;

            if (frame_pos == frame_len + 2) {
                ble_retrieve_packet(frame, frame_len);
                ESP_LOGI(TAG, "Received a serial packet of len = %u", (unsigned)frame_len);
                receiving = false;
                frame_pos = 0;
                frame_len = 0;
            }
        }
    }
    serial_task_handle = NULL;
    vTaskDelete(NULL);
}

void mock_serial_init(void)
{
    const uart_config_t uart_config = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    ESP_ERROR_CHECK(uart_param_config(MOCK_UART_NUM, &uart_config));

    ESP_ERROR_CHECK(uart_driver_install(
        MOCK_UART_NUM,
        MOCK_UART_RX_BUF_SIZE,
        MOCK_UART_TX_BUF_SIZE,
        0,
        NULL,
        0
    ));

    atomic_store(&serial_running, true);
    xTaskCreate(
        serial_receive_task,
        "mock_serial_rx",
        8192,
        NULL,
        3,
        &serial_task_handle
    );

    ESP_LOGI(TAG, "[QEMU MOCK] Serial receiver initialized");
}

static void populate_tx_buffers(void) {
    uint8_t tx_buf[256];
    uint16_t len;
    while (ble_build_next_packet(tx_buf, 244, &len)) {
        if(len > 0) {
            ESP_LOGI(TAG, "New packet to be sent = %u", (unsigned)len);
            write_serial_frame(tx_buf, len);
        }
    }
}

static void populate_rx_buffers(void) {
    ble_msg_t msg;
    while(get_next_ble_msg(&msg, BLE_RX)) {
        handle_ble_response(&msg);
    }
}

static void submit_ble_request(const event_t* event) {
    if(!event) return;
    assert(event->payload_len == sizeof(ble_req_t));
    handle_ble_request((ble_req_t*)event->data);
}

static void mock_serial_deinit(void) {
    atomic_store(&serial_running, false);

    // Pause for serial data to be flushed and serial task to shut down
    for (int i = 0; i < 20 && serial_task_handle != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if(serial_task_handle) {
        vTaskDelete(serial_task_handle);
        serial_task_handle = NULL;
    }

    uart_driver_delete(MOCK_UART_NUM);
    ESP_LOGI(TAG, "[QEMU MOCK] Serial receiver deinitialized");
}

void __wrap_ble_manager_init(void) {
    ble_fifo_init();
    mock_serial_init();
    event_subscribe(EVENT_BLE_REQUEST, submit_ble_request);
    runtime_manager_register_hook(populate_tx_buffers);
    runtime_manager_register_hook(populate_rx_buffers);
    ESP_LOGI(TAG, "[QEMU MOCK] BLE driver bypassed successfully.");
}

void __wrap_ble_manager_deinit(void) {
    runtime_manager_unregister_hook(populate_tx_buffers);
    runtime_manager_unregister_hook(populate_rx_buffers);
    mock_serial_deinit();
    ble_fifo_deinit();
    ESP_LOGI(TAG, "[QEMU MOCK] BLE driver bypassed successfully.");
}
