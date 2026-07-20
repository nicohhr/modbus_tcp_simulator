#include "modbus_client.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "sdkconfig.h"

#define MODBUS_NETWORK_READY_BIT BIT0
#define MODBUS_REQUEST_SIZE 12
#define MODBUS_MBAP_SIZE 7
#define MODBUS_MAX_PDU_SIZE 253
#define MODBUS_WRITE_SINGLE_REGISTER 0x06
#define MODBUS_MIN_TEMPERATURE_TENTHS 0
#define MODBUS_MAX_TEMPERATURE_TENTHS 1200
#define MODBUS_SEND_PERIOD_MS 1000
#define MODBUS_IO_TIMEOUT_MS 750
#define MODBUS_CONNECT_POLL_MS 250
#define MODBUS_CONNECT_TIMEOUT_MS 5000
#define MODBUS_RECONNECT_DELAY_MS 1000
#define MODBUS_TASK_STACK_SIZE 4096
#define MODBUS_TASK_PRIORITY 5

static const char *TAG = "modbus_client";
static EventGroupHandle_t network_events;

static uint16_t read_u16_be(const uint8_t *data)
{
    return ((uint16_t)data[0] << 8) | data[1];
}

static void write_u16_be(uint8_t *data, uint16_t value)
{
    data[0] = (uint8_t)(value >> 8);
    data[1] = (uint8_t)value;
}

static bool network_is_ready(void)
{
    return (xEventGroupGetBits(network_events) & MODBUS_NETWORK_READY_BIT) != 0;
}

static void close_socket(int socket_fd)
{
    if (socket_fd >= 0) {
        shutdown(socket_fd, SHUT_RDWR);
        close(socket_fd);
    }
}

static bool wait_while_network_ready(TickType_t delay_ticks)
{
    TickType_t start = xTaskGetTickCount();

    while (network_is_ready()) {
        TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= delay_ticks) {
            return true;
        }

        TickType_t remaining = delay_ticks - elapsed;
        TickType_t slice = pdMS_TO_TICKS(100);
        vTaskDelay(remaining < slice ? remaining : slice);
    }

    return false;
}

static int connect_to_scada(void)
{
    struct sockaddr_in destination = {
        .sin_family = AF_INET,
        .sin_port = htons(CONFIG_MODBUS_SCADA_PORT),
    };

    if (inet_pton(AF_INET, CONFIG_MODBUS_SCADA_IPV4, &destination.sin_addr) != 1) {
        ESP_LOGE(TAG, "Invalid configured SCADA IPv4 address: %s", CONFIG_MODBUS_SCADA_IPV4);
        return -1;
    }

    int socket_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket_fd < 0) {
        ESP_LOGW(TAG, "Could not create socket: errno %d", errno);
        return -1;
    }

    int original_flags = fcntl(socket_fd, F_GETFL, 0);
    if (original_flags < 0 || fcntl(socket_fd, F_SETFL, original_flags | O_NONBLOCK) < 0) {
        ESP_LOGW(TAG, "Could not make socket nonblocking: errno %d", errno);
        close_socket(socket_fd);
        return -1;
    }

    int result = connect(socket_fd, (struct sockaddr *)&destination, sizeof(destination));
    if (result < 0 && errno != EINPROGRESS) {
        ESP_LOGW(TAG, "SCADA connect failed: errno %d", errno);
        close_socket(socket_fd);
        return -1;
    }

    int elapsed_ms = 0;
    while (result < 0 && network_is_ready() && elapsed_ms < MODBUS_CONNECT_TIMEOUT_MS) {
        fd_set write_fds;
        FD_ZERO(&write_fds);
        FD_SET(socket_fd, &write_fds);
        struct timeval timeout = {
            .tv_sec = 0,
            .tv_usec = MODBUS_CONNECT_POLL_MS * 1000,
        };

        result = select(socket_fd + 1, NULL, &write_fds, NULL, &timeout);
        if (result < 0 && errno != EINTR) {
            ESP_LOGW(TAG, "SCADA connect select failed: errno %d", errno);
            close_socket(socket_fd);
            return -1;
        }

        if (result > 0) {
            int socket_error = 0;
            socklen_t error_length = sizeof(socket_error);
            if (getsockopt(socket_fd, SOL_SOCKET, SO_ERROR, &socket_error, &error_length) < 0 ||
                socket_error != 0) {
                ESP_LOGW(TAG, "SCADA connect failed: errno %d", socket_error != 0 ? socket_error : errno);
                close_socket(socket_fd);
                return -1;
            }
            break;
        }

        elapsed_ms += MODBUS_CONNECT_POLL_MS;
        result = -1;
    }

    if (result < 0 || !network_is_ready()) {
        if (network_is_ready()) {
            ESP_LOGW(TAG, "SCADA connect timed out");
        }
        close_socket(socket_fd);
        return -1;
    }

    if (fcntl(socket_fd, F_SETFL, original_flags) < 0) {
        ESP_LOGW(TAG, "Could not restore blocking socket mode: errno %d", errno);
        close_socket(socket_fd);
        return -1;
    }

    struct timeval io_timeout = {
        .tv_sec = 0,
        .tv_usec = MODBUS_IO_TIMEOUT_MS * 1000,
    };
    if (setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &io_timeout, sizeof(io_timeout)) < 0 ||
        setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO, &io_timeout, sizeof(io_timeout)) < 0) {
        ESP_LOGW(TAG, "Could not configure socket timeouts: errno %d", errno);
        close_socket(socket_fd);
        return -1;
    }

    ESP_LOGI(TAG, "Connected to SCADA at %s:%d", CONFIG_MODBUS_SCADA_IPV4, CONFIG_MODBUS_SCADA_PORT);
    return socket_fd;
}

static bool send_all(int socket_fd, const uint8_t *data, size_t length)
{
    size_t sent = 0;
    while (sent < length && network_is_ready()) {
        int result = send(socket_fd, data + sent, length - sent, 0);
        if (result <= 0) {
            ESP_LOGW(TAG, "SCADA send failed: errno %d", errno);
            return false;
        }
        sent += (size_t)result;
    }
    return sent == length;
}

static bool receive_exact(int socket_fd, uint8_t *data, size_t length)
{
    size_t received = 0;
    while (received < length && network_is_ready()) {
        int result = recv(socket_fd, data + received, length - received, 0);
        if (result <= 0) {
            if (result == 0) {
                ESP_LOGW(TAG, "SCADA closed the connection");
            } else {
                ESP_LOGW(TAG, "SCADA receive failed: errno %d", errno);
            }
            return false;
        }
        received += (size_t)result;
    }
    return received == length;
}

static void build_request(uint8_t request[MODBUS_REQUEST_SIZE], uint16_t transaction_id,
                          uint16_t temperature_tenths)
{
    write_u16_be(&request[0], transaction_id);
    write_u16_be(&request[2], 0);
    write_u16_be(&request[4], 6);
    request[6] = CONFIG_MODBUS_UNIT_ID;
    request[7] = MODBUS_WRITE_SINGLE_REGISTER;
    write_u16_be(&request[8], CONFIG_MODBUS_REGISTER_ADDRESS);
    write_u16_be(&request[10], temperature_tenths);
}

static bool receive_and_validate_response(int socket_fd, uint16_t expected_transaction_id,
                                          uint16_t expected_temperature_tenths)
{
    uint8_t mbap[MODBUS_MBAP_SIZE];
    if (!receive_exact(socket_fd, mbap, sizeof(mbap))) {
        return false;
    }

    uint16_t transaction_id = read_u16_be(&mbap[0]);
    uint16_t protocol_id = read_u16_be(&mbap[2]);
    uint16_t length = read_u16_be(&mbap[4]);
    uint8_t unit_id = mbap[6];

    if (length < 2 || length > MODBUS_MAX_PDU_SIZE + 1) {
        ESP_LOGW(TAG, "Invalid Modbus response length: %u", length);
        return false;
    }

    size_t pdu_length = length - 1;
    uint8_t pdu[MODBUS_MAX_PDU_SIZE];
    if (!receive_exact(socket_fd, pdu, pdu_length)) {
        return false;
    }

    if (transaction_id != expected_transaction_id || protocol_id != 0 ||
        unit_id != CONFIG_MODBUS_UNIT_ID) {
        ESP_LOGW(TAG, "Invalid MBAP response: transaction=%u protocol=%u unit=%u",
                 transaction_id, protocol_id, unit_id);
        return false;
    }

    if (pdu[0] == (MODBUS_WRITE_SINGLE_REGISTER | 0x80) && pdu_length == 2) {
        ESP_LOGW(TAG, "Modbus exception response: transaction=%u code=%u",
                 transaction_id, pdu[1]);
        return false;
    }

    if (pdu_length != 5 || pdu[0] != MODBUS_WRITE_SINGLE_REGISTER ||
        read_u16_be(&pdu[1]) != CONFIG_MODBUS_REGISTER_ADDRESS ||
        read_u16_be(&pdu[3]) != expected_temperature_tenths) {
        ESP_LOGW(TAG, "Invalid function 0x06 echo for transaction %u", transaction_id);
        return false;
    }

    ESP_LOGI(TAG, "Response accepted: transaction=%u temperature=%u.%u C",
             transaction_id, expected_temperature_tenths / 10,
             expected_temperature_tenths % 10);
    return true;
}

static void modbus_client_task(void *argument)
{
    (void)argument;
    uint16_t transaction_id = 0;
    uint16_t temperature_tenths = MODBUS_MIN_TEMPERATURE_TENTHS;

    while (true) {
        xEventGroupWaitBits(network_events, MODBUS_NETWORK_READY_BIT, pdFALSE, pdTRUE, portMAX_DELAY);

        int socket_fd = connect_to_scada();
        if (socket_fd < 0) {
            wait_while_network_ready(pdMS_TO_TICKS(MODBUS_RECONNECT_DELAY_MS));
            continue;
        }

        while (network_is_ready()) {
            TickType_t send_started = xTaskGetTickCount();
            transaction_id++;
            uint8_t request[MODBUS_REQUEST_SIZE];
            build_request(request, transaction_id, temperature_tenths);

            if (!send_all(socket_fd, request, sizeof(request)) ||
                !receive_and_validate_response(socket_fd, transaction_id, temperature_tenths)) {
                break;
            }

            temperature_tenths = temperature_tenths >= MODBUS_MAX_TEMPERATURE_TENTHS
                                     ? MODBUS_MIN_TEMPERATURE_TENTHS
                                     : temperature_tenths + 1;

            TickType_t send_elapsed = xTaskGetTickCount() - send_started;
            TickType_t send_period = pdMS_TO_TICKS(MODBUS_SEND_PERIOD_MS);
            if (send_elapsed < send_period &&
                !wait_while_network_ready(send_period - send_elapsed)) {
                break;
            }
        }

        close_socket(socket_fd);
        if (network_is_ready()) {
            ESP_LOGI(TAG, "Reconnecting to SCADA");
            wait_while_network_ready(pdMS_TO_TICKS(MODBUS_RECONNECT_DELAY_MS));
        } else {
            ESP_LOGI(TAG, "SCADA connection stopped until DHCP is ready");
        }
    }
}

esp_err_t modbus_client_start(void)
{
    if (network_events != NULL) {
        return ESP_OK;
    }

    network_events = xEventGroupCreate();
    if (network_events == NULL) {
        return ESP_ERR_NO_MEM;
    }

    BaseType_t task_result = xTaskCreate(modbus_client_task, "modbus_client",
                                         MODBUS_TASK_STACK_SIZE, NULL,
                                         MODBUS_TASK_PRIORITY, NULL);
    if (task_result != pdPASS) {
        vEventGroupDelete(network_events);
        network_events = NULL;
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Configured SCADA %s:%d, unit %d, holding register %u",
             CONFIG_MODBUS_SCADA_IPV4, CONFIG_MODBUS_SCADA_PORT,
             CONFIG_MODBUS_UNIT_ID, (unsigned int)CONFIG_MODBUS_REGISTER_ADDRESS);
    return ESP_OK;
}

void modbus_client_set_network_ready(bool ready)
{
    if (network_events == NULL) {
        return;
    }

    if (ready) {
        xEventGroupSetBits(network_events, MODBUS_NETWORK_READY_BIT);
    } else {
        xEventGroupClearBits(network_events, MODBUS_NETWORK_READY_BIT);
    }
}
