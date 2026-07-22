/*
 * Nonblocking Modbus TCP FC01/FC04/FC05 server and measurement generator.
 *
 * One FreeRTOS task exclusively owns the listener and client sockets. HTTP
 * handlers and ESP event callbacks only update shared state and notify it.
 * Another task advances ramp values independently of network traffic.
 *
 * TCP is a byte stream, so each client retains unconsumed bytes across recv
 * calls. The parser handles both fragmented requests and coalesced requests.
 */
#include "modbus_server.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "onboard_led.h"
#include "sdkconfig.h"
#include "tester_config.h"

/* Set only while Ethernet has a usable DHCP or static address. */
#define MODBUS_NETWORK_READY_BIT BIT0
#define MODBUS_READ_COILS 0x01
#define MODBUS_READ_INPUT_REGISTERS 0x04
#define MODBUS_WRITE_SINGLE_COIL 0x05
#define MODBUS_EXCEPTION_ILLEGAL_FUNCTION 0x01
#define MODBUS_EXCEPTION_ILLEGAL_DATA_ADDRESS 0x02
#define MODBUS_EXCEPTION_ILLEGAL_DATA_VALUE 0x03
#define MODBUS_EXCEPTION_SERVER_DEVICE_FAILURE 0x04
#define MODBUS_MAX_PDU_SIZE 253
#define MODBUS_MAX_ADU_SIZE (6 + 1 + MODBUS_MAX_PDU_SIZE)
#define MODBUS_MAX_CLIENTS 2
#define MODBUS_SELECT_TIMEOUT_MS 250
#define MODBUS_SEND_POLL_MS 50
#define MODBUS_SEND_TIMEOUT_MS 750
#define MODBUS_CLIENT_IDLE_TIMEOUT_MS 30000
#define MODBUS_RETRY_DELAY_MS 1000
#define MODBUS_SERVER_TASK_STACK_SIZE 5120
#define MODBUS_GENERATOR_TASK_STACK_SIZE 3072
#define MODBUS_SERVER_TASK_PRIORITY 5
#define MODBUS_GENERATOR_TASK_PRIORITY 4

typedef struct {
    /* A negative descriptor marks an unused fixed-capacity client slot. */
    int socket_fd;
    /* Accumulates TCP stream data until a complete MBAP-sized ADU exists. */
    uint8_t buffer[MODBUS_MAX_ADU_SIZE];
    size_t buffered;
    TickType_t last_activity;
    char peer[32];
} modbus_client_t;

static const char *TAG = "modbus_server";
/* Created once; task notifications request prompt reconfiguration/teardown. */
static EventGroupHandle_t network_events;
static TaskHandle_t server_task_handle;
static TaskHandle_t generator_task_handle;
/* Cross-core status fields are always accessed while holding status_lock. */
static volatile bool listener_is_active;
static volatile uint16_t listener_port;
static volatile uint8_t active_client_count;
static portMUX_TYPE status_lock = portMUX_INITIALIZER_UNLOCKED;

/* Modbus header/PDU integers are always big-endian on the wire. */
static uint16_t read_u16_be(const uint8_t *data)
{
    return ((uint16_t)data[0] << 8) | data[1];
}

/* Store one host uint16_t in Modbus network byte order. */
static void write_u16_be(uint8_t *data, uint16_t value)
{
    data[0] = (uint8_t)(value >> 8);
    data[1] = (uint8_t)value;
}

/* Read the DHCP-ready event bit without blocking. */
static bool network_is_ready(void)
{
    return (xEventGroupGetBits(network_events) & MODBUS_NETWORK_READY_BIT) != 0;
}

/*
 * Wait for the active interval and advance the generator. In sinusoidal mode,
 * period_ms is the whole cycle, so sample it at up to 100 Hz while elapsed time
 * remains the authoritative phase. A config notification applies immediately.
 */
static void generator_task(void *argument)
{
    (void)argument;
    while (true) {
        tester_config_t config;
        tester_config_get(&config, NULL);
        TickType_t wait_ticks = pdMS_TO_TICKS(config.period_ms);
        if (config.generator_mode == TESTER_GENERATOR_SINUSOIDAL) {
            wait_ticks = pdMS_TO_TICKS(config.period_ms / 100U);
            if (wait_ticks < 1) wait_ticks = 1;
            TickType_t max_sample_ticks = pdMS_TO_TICKS(100U);
            if (max_sample_ticks > 0 && wait_ticks > max_sample_ticks) {
                wait_ticks = max_sample_ticks;
            }
        }
        if (ulTaskNotifyTake(pdTRUE, wait_ticks) == 0) {
            tester_generator_advance();
        }
    }
}

/* Return a client structure to its reusable empty state. */
static void reset_client(modbus_client_t *client)
{
    client->socket_fd = -1;
    client->buffered = 0;
    client->last_activity = 0;
    client->peer[0] = '\0';
}

/* Close both socket directions and release this fixed client slot. */
static void close_client(modbus_client_t *client)
{
    if (client->socket_fd >= 0) {
        ESP_LOGI(TAG, "Client disconnected: %s", client->peer);
        shutdown(client->socket_fd, SHUT_RDWR);
        close(client->socket_fd);
    }
    reset_client(client);
}

/* Drop all sessions on link loss or configuration rebind. */
static void close_all_clients(modbus_client_t clients[MODBUS_MAX_CLIENTS])
{
    for (size_t index = 0; index < MODBUS_MAX_CLIENTS; index++) {
        close_client(&clients[index]);
    }
}

/* select-driven handling requires accept/recv/send to be nonblocking. */
static bool make_nonblocking(int socket_fd)
{
    int flags = fcntl(socket_fd, F_GETFL, 0);
    return flags >= 0 && fcntl(socket_fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

/* Create, configure, bind, and listen on one runtime-selected TCP port. */
static int create_listen_socket(uint16_t port)
{
    int socket_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket_fd < 0) {
        ESP_LOGE(TAG, "Could not create listen socket: errno %d", errno);
        return -1;
    }

    int reuse_address = 1;
    if (setsockopt(socket_fd, SOL_SOCKET, SO_REUSEADDR,
                   &reuse_address, sizeof(reuse_address)) < 0 ||
        !make_nonblocking(socket_fd)) {
        ESP_LOGE(TAG, "Could not configure listen socket: errno %d", errno);
        close(socket_fd);
        return -1;
    }

    struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(socket_fd, (struct sockaddr *)&address, sizeof(address)) < 0 ||
        listen(socket_fd, MODBUS_MAX_CLIENTS) < 0) {
        ESP_LOGE(TAG, "Could not listen on Modbus TCP port %d: errno %d",
                 port, errno);
        close(socket_fd);
        return -1;
    }

    ESP_LOGI(TAG, "Listening on Modbus TCP port %u", (unsigned int)port);
    return socket_fd;
}

/*
 * Send an entire response on a nonblocking socket. Short writes and EAGAIN are
 * normal; select waits in bounded slices and the overall send has a deadline.
 */
static bool send_frame(modbus_client_t *client, const uint8_t *frame, size_t length)
{
    size_t sent_total = 0;
    TickType_t started = xTaskGetTickCount();

    while (sent_total < length && network_is_ready()) {
        int sent = send(client->socket_fd, frame + sent_total,
                        length - sent_total, 0);
        if (sent > 0) {
            sent_total += (size_t)sent;
            continue;
        }
        if (sent < 0 && errno == EINTR) {
            continue;
        }
        if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            ESP_LOGW(TAG, "Response send failed to %s: errno %d", client->peer, errno);
            return false;
        }

        if (xTaskGetTickCount() - started >= pdMS_TO_TICKS(MODBUS_SEND_TIMEOUT_MS)) {
            ESP_LOGW(TAG, "Response send timed out to %s", client->peer);
            return false;
        }

        fd_set write_fds;
        FD_ZERO(&write_fds);
        FD_SET(client->socket_fd, &write_fds);
        struct timeval timeout = {
            .tv_sec = 0,
            .tv_usec = MODBUS_SEND_POLL_MS * 1000,
        };
        int selected = select(client->socket_fd + 1, NULL, &write_fds, NULL, &timeout);
        if (selected < 0 && errno != EINTR) {
            ESP_LOGW(TAG, "Response send select failed to %s: errno %d",
                     client->peer, errno);
            return false;
        }
    }

    return sent_total == length;
}

/* Return a Modbus exception PDU (original function code with bit 7 set). */
static bool send_exception(modbus_client_t *client, uint16_t transaction_id,
                           uint8_t unit_id, uint8_t function, uint8_t exception_code)
{
    uint8_t response[9];
    write_u16_be(&response[0], transaction_id);
    write_u16_be(&response[2], 0);
    write_u16_be(&response[4], 3);
    response[6] = unit_id;
    response[7] = function | 0x80;
    response[8] = exception_code;

    ESP_LOGW(TAG, "Exception response: peer=%s transaction=%u function=0x%02x code=0x%02x",
             client->peer, transaction_id, function, exception_code);
    return send_frame(client, response, sizeof(response));
}

/*
 * Validate and serve one complete MBAP+PDU request. false means the connection
 * itself is invalid/broken; ordinary Modbus errors send an exception and keep
 * the client connected.
 */
static bool process_request(modbus_client_t *client, const uint8_t *frame, size_t frame_size)
{
    uint16_t transaction_id = read_u16_be(&frame[0]);
    uint16_t protocol_id = read_u16_be(&frame[2]);
    uint16_t length = read_u16_be(&frame[4]);
    uint8_t unit_id = frame[6];
    const uint8_t *pdu = &frame[7];
    size_t pdu_length = length - 1;

    /* Protocol ID zero distinguishes Modbus TCP from other MBAP-like traffic. */
    if (protocol_id != 0) {
        ESP_LOGW(TAG, "Closing %s for protocol id %u", client->peer, protocol_id);
        return false;
    }

    /* Snapshot config and value under one lock so their encoding always agrees. */
    tester_config_t config;
    double value;
    tester_state_get(&config, &value, NULL);

    /* Traffic for another gateway unit is ignored rather than answered. */
    if (unit_id != config.unit_id) {
        ESP_LOGW(TAG, "Ignoring transaction %u from %s for unit %u",
                 transaction_id, client->peer, unit_id);
        return true;
    }

    uint8_t function = pdu[0];

    if (function == MODBUS_READ_COILS) {
        /* FC01 request PDU: function(1), start address(2), quantity(2). */
        if (pdu_length != 5 || frame_size != 12) {
            return send_exception(client, transaction_id, unit_id, function,
                                  MODBUS_EXCEPTION_ILLEGAL_DATA_VALUE);
        }
        uint16_t coil_address = read_u16_be(&pdu[1]);
        uint16_t quantity = read_u16_be(&pdu[3]);
        if (quantity != 1) {
            return send_exception(client, transaction_id, unit_id, function,
                                  MODBUS_EXCEPTION_ILLEGAL_DATA_VALUE);
        }
        if (coil_address != ONBOARD_LED_COIL_ADDRESS) {
            return send_exception(client, transaction_id, unit_id, function,
                                  MODBUS_EXCEPTION_ILLEGAL_DATA_ADDRESS);
        }

        uint8_t response[10];
        write_u16_be(&response[0], transaction_id);
        write_u16_be(&response[2], 0);
        write_u16_be(&response[4], 4);
        response[6] = unit_id;
        response[7] = MODBUS_READ_COILS;
        response[8] = 1;
        response[9] = onboard_led_get() ? 0x01 : 0x00;
        return send_frame(client, response, sizeof(response));
    }

    if (function == MODBUS_WRITE_SINGLE_COIL) {
        /* FC05 request and success response are both function/address/value. */
        if (pdu_length != 5 || frame_size != 12) {
            return send_exception(client, transaction_id, unit_id, function,
                                  MODBUS_EXCEPTION_ILLEGAL_DATA_VALUE);
        }
        uint16_t coil_address = read_u16_be(&pdu[1]);
        uint16_t output_value = read_u16_be(&pdu[3]);
        if (coil_address != ONBOARD_LED_COIL_ADDRESS) {
            return send_exception(client, transaction_id, unit_id, function,
                                  MODBUS_EXCEPTION_ILLEGAL_DATA_ADDRESS);
        }
        if (output_value != 0xFF00 && output_value != 0x0000) {
            return send_exception(client, transaction_id, unit_id, function,
                                  MODBUS_EXCEPTION_ILLEGAL_DATA_VALUE);
        }
        if (onboard_led_set(output_value == 0xFF00) != ESP_OK) {
            return send_exception(client, transaction_id, unit_id, function,
                                  MODBUS_EXCEPTION_SERVER_DEVICE_FAILURE);
        }

        /* FC05 success must echo the complete request ADU unchanged. */
        return send_frame(client, frame, frame_size);
    }

    if (function != MODBUS_READ_INPUT_REGISTERS) {
        return send_exception(client, transaction_id, unit_id, function,
                              MODBUS_EXCEPTION_ILLEGAL_FUNCTION);
    }

    /* FC04 request PDU: function(1), start address(2), quantity(2). */
    if (pdu_length != 5 || frame_size != 12) {
        return send_exception(client, transaction_id, unit_id, function,
                              MODBUS_EXCEPTION_ILLEGAL_DATA_VALUE);
    }

    uint16_t register_address = read_u16_be(&pdu[1]);
    uint16_t quantity = read_u16_be(&pdu[3]);
    if (quantity == 0 || quantity > 125) {
        return send_exception(client, transaction_id, unit_id, function,
                              MODBUS_EXCEPTION_ILLEGAL_DATA_VALUE);
    }
    /* v1 exposes exactly the configured measurement span, not a larger map. */
    if (register_address != config.register_address ||
        quantity != config.register_count) {
        return send_exception(client, transaction_id, unit_id, function,
                              MODBUS_EXCEPTION_ILLEGAL_DATA_ADDRESS);
    }

    /* Encoding produces one register for 16-bit or two for float32. */
    uint8_t encoded[4];
    size_t encoded_length = tester_encode_value(&config, value, encoded);
    uint8_t response[13];
    write_u16_be(&response[0], transaction_id);
    write_u16_be(&response[2], 0);
    /* MBAP length counts unit ID + function + byte count + encoded bytes. */
    write_u16_be(&response[4], (uint16_t)(3 + encoded_length));
    response[6] = unit_id;
    response[7] = MODBUS_READ_INPUT_REGISTERS;
    response[8] = (uint8_t)encoded_length;
    memcpy(&response[9], encoded, encoded_length);

    if (!send_frame(client, response, 9 + encoded_length)) {
        return false;
    }

    ESP_LOGI(TAG, "Read served: peer=%s transaction=%u value=%.6g %s",
             client->peer, transaction_id, value,
             strcmp(config.engineering_unit, "custom") == 0
                 ? config.custom_unit_label
                 : config.engineering_unit);
    return true;
}

/*
 * Append stream bytes and process every complete ADU. Any incomplete trailing
 * request remains in the buffer for the next readable-socket notification.
 */
static bool receive_client_data(modbus_client_t *client)
{
    if (client->buffered >= sizeof(client->buffer)) {
        ESP_LOGW(TAG, "Closing %s after receive buffer overflow", client->peer);
        return false;
    }

    int received = recv(client->socket_fd, client->buffer + client->buffered,
                        sizeof(client->buffer) - client->buffered, 0);
    if (received == 0) {
        return false;
    }
    if (received < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return true;
        }
        ESP_LOGW(TAG, "Receive failed from %s: errno %d", client->peer, errno);
        return false;
    }

    client->buffered += (size_t)received;
    client->last_activity = xTaskGetTickCount();

    /* Seven bytes are required before MBAP length and unit ID are available. */
    while (client->buffered >= 7) {
        uint16_t length = read_u16_be(&client->buffer[4]);
        if (length < 2 || length > MODBUS_MAX_PDU_SIZE + 1) {
            ESP_LOGW(TAG, "Closing %s for invalid MBAP length %u", client->peer, length);
            return false;
        }

        /* MBAP length begins after its own six-byte transaction/protocol/length prefix. */
        size_t frame_size = 6 + length;
        if (client->buffered < frame_size) {
            break;
        }
        if (!process_request(client, client->buffer, frame_size)) {
            return false;
        }

        client->buffered -= frame_size;
        if (client->buffered > 0) {
            memmove(client->buffer, client->buffer + frame_size, client->buffered);
        }
    }

    return true;
}

/* Accept all currently pending sessions until nonblocking accept would wait. */
static void accept_clients(int listen_socket, modbus_client_t clients[MODBUS_MAX_CLIENTS])
{
    while (true) {
        struct sockaddr_in address;
        socklen_t address_length = sizeof(address);
        int client_socket = accept(listen_socket, (struct sockaddr *)&address, &address_length);
        if (client_socket < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                ESP_LOGW(TAG, "Accept failed: errno %d", errno);
            }
            return;
        }

        /* Fixed slots bound RAM and leave HTTP enough lwIP descriptors. */
        modbus_client_t *slot = NULL;
        for (size_t index = 0; index < MODBUS_MAX_CLIENTS; index++) {
            if (clients[index].socket_fd < 0) {
                slot = &clients[index];
                break;
            }
        }

        if (slot == NULL || !make_nonblocking(client_socket)) {
            ESP_LOGW(TAG, "Rejecting Modbus client: no slot or socket setup failed");
            close(client_socket);
            continue;
        }

        reset_client(slot);
        slot->socket_fd = client_socket;
        slot->last_activity = xTaskGetTickCount();
        char ip_address[INET_ADDRSTRLEN];
        inet_ntoa_r(address.sin_addr, ip_address, sizeof(ip_address));
        snprintf(slot->peer, sizeof(slot->peer), "%s:%u",
                 ip_address, (unsigned int)ntohs(address.sin_port));
        ESP_LOGI(TAG, "Client connected: %s", slot->peer);
    }
}

/* Recompute and publish connection count after each lifecycle change. */
static void update_active_client_count(modbus_client_t clients[MODBUS_MAX_CLIENTS])
{
    uint8_t count = 0;
    for (size_t index = 0; index < MODBUS_MAX_CLIENTS; index++) {
        if (clients[index].socket_fd >= 0) {
            count++;
        }
    }
    portENTER_CRITICAL(&status_lock);
    active_client_count = count;
    portEXIT_CRITICAL(&status_lock);
}

/*
 * Run one listener generation. A task notification, network loss, or socket
 * failure returns to server_task, which performs all teardown and rebinding.
 */
static void run_server(int listen_socket, modbus_client_t clients[MODBUS_MAX_CLIENTS])
{
    while (network_is_ready()) {
        /* Config changes wake the socket owner instead of manipulating its FDs. */
        if (ulTaskNotifyTake(pdTRUE, 0) > 0) {
            return;
        }

        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(listen_socket, &read_fds);
        int max_socket = listen_socket;

        /* Build one read set containing the listener and every live client. */
        for (size_t index = 0; index < MODBUS_MAX_CLIENTS; index++) {
            if (clients[index].socket_fd >= 0) {
                FD_SET(clients[index].socket_fd, &read_fds);
                if (clients[index].socket_fd > max_socket) {
                    max_socket = clients[index].socket_fd;
                }
            }
        }

        /* Timeout bounds reaction time even while all sockets are idle. */
        struct timeval timeout = {
            .tv_sec = 0,
            .tv_usec = MODBUS_SELECT_TIMEOUT_MS * 1000,
        };
        int selected = select(max_socket + 1, &read_fds, NULL, NULL, &timeout);
        if (selected < 0 && errno != EINTR) {
            ESP_LOGW(TAG, "Server select failed: errno %d", errno);
            return;
        }

        if (selected > 0 && FD_ISSET(listen_socket, &read_fds)) {
            accept_clients(listen_socket, clients);
            update_active_client_count(clients);
        }

        for (size_t index = 0; index < MODBUS_MAX_CLIENTS; index++) {
            modbus_client_t *client = &clients[index];
            if (client->socket_fd < 0) {
                continue;
            }

            if (selected > 0 && FD_ISSET(client->socket_fd, &read_fds) &&
                !receive_client_data(client)) {
                close_client(client);
                update_active_client_count(clients);
                continue;
            }

            if (xTaskGetTickCount() - client->last_activity >=
                pdMS_TO_TICKS(MODBUS_CLIENT_IDLE_TIMEOUT_MS)) {
                ESP_LOGW(TAG, "Closing idle client: %s", client->peer);
                close_client(client);
                update_active_client_count(clients);
            }
        }
    }
}

/*
 * Long-lived sole socket owner: wait for DHCP, bind a fresh config snapshot,
 * serve, close clients/listener, and repeat after transition or reconfigure.
 */
static void server_task(void *argument)
{
    (void)argument;
    modbus_client_t clients[MODBUS_MAX_CLIENTS];
    for (size_t index = 0; index < MODBUS_MAX_CLIENTS; index++) {
        reset_client(&clients[index]);
    }

    while (true) {
        /* Never bind a network-facing listener without a valid IP address. */
        xEventGroupWaitBits(network_events, MODBUS_NETWORK_READY_BIT,
                            pdFALSE, pdTRUE, portMAX_DELAY);
        ulTaskNotifyTake(pdTRUE, 0);

        /* Each generation gets the latest validated persistent port. */
        tester_config_t config;
        tester_config_get(&config, NULL);
        portENTER_CRITICAL(&status_lock);
        listener_is_active = false;
        listener_port = 0;
        portEXIT_CRITICAL(&status_lock);
        int listen_socket = create_listen_socket(config.modbus_port);
        if (listen_socket < 0) {
            vTaskDelay(pdMS_TO_TICKS(MODBUS_RETRY_DELAY_MS));
            continue;
        }

        portENTER_CRITICAL(&status_lock);
        listener_port = config.modbus_port;
        listener_is_active = true;
        portEXIT_CRITICAL(&status_lock);
        run_server(listen_socket, clients);
        portENTER_CRITICAL(&status_lock);
        listener_is_active = false;
        portEXIT_CRITICAL(&status_lock);
        close_all_clients(clients);
        portENTER_CRITICAL(&status_lock);
        active_client_count = 0;
        portEXIT_CRITICAL(&status_lock);
        close(listen_socket);
        ESP_LOGI(TAG, "Listener stopped for network transition");
    }
}

/* Initialize persistent state, synchronization objects, and both worker tasks. */
esp_err_t modbus_server_start(void)
{
    if (network_events != NULL) {
        return ESP_OK;
    }

    esp_err_t err = tester_config_init();
    if (err != ESP_OK) {
        return err;
    }

    network_events = xEventGroupCreate();
    if (network_events == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreate(generator_task, "modbus_generator",
                    MODBUS_GENERATOR_TASK_STACK_SIZE, NULL,
                    MODBUS_GENERATOR_TASK_PRIORITY,
                    &generator_task_handle) != pdPASS) {
        vEventGroupDelete(network_events);
        network_events = NULL;
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreate(server_task, "modbus_server", MODBUS_SERVER_TASK_STACK_SIZE,
                    NULL, MODBUS_SERVER_TASK_PRIORITY,
                    &server_task_handle) != pdPASS) {
        vTaskDelete(generator_task_handle);
        generator_task_handle = NULL;
        vEventGroupDelete(network_events);
        network_events = NULL;
        return ESP_ERR_NO_MEM;
    }

    tester_config_t config;
    tester_config_get(&config, NULL);
    ESP_LOGI(TAG, "Configured port %u, unit %u, input register %u count %u",
             (unsigned int)config.modbus_port, (unsigned int)config.unit_id,
             (unsigned int)config.register_address,
             (unsigned int)config.register_count);
    return ESP_OK;
}

/*
 * Publish transitional status before notifications. This prevents a caller
 * from mistaking the old listener for a fully rebound new listener.
 */
void modbus_server_reconfigure(void)
{
    portENTER_CRITICAL(&status_lock);
    listener_is_active = false;
    listener_port = 0;
    portEXIT_CRITICAL(&status_lock);
    if (server_task_handle != NULL) {
        xTaskNotifyGive(server_task_handle);
    }
    if (generator_task_handle != NULL) {
        xTaskNotifyGive(generator_task_handle);
    }
}

/* Copy a coherent, short critical-section snapshot for GET /status. */
void modbus_server_get_status(modbus_server_status_t *status)
{
    if (status == NULL) {
        return;
    }
    status->network_ready = network_events != NULL && network_is_ready();
    portENTER_CRITICAL(&status_lock);
    status->listening = listener_is_active;
    status->port = listener_port;
    status->active_clients = active_client_count;
    portEXIT_CRITICAL(&status_lock);
}

/*
 * Event-callback-safe readiness update: only bits/notifications are touched;
 * the dedicated socket task performs the potentially blocking teardown work.
 */
void modbus_server_set_network_ready(bool ready)
{
    if (network_events == NULL) {
        return;
    }

    if (ready) {
        xEventGroupSetBits(network_events, MODBUS_NETWORK_READY_BIT);
    } else {
        xEventGroupClearBits(network_events, MODBUS_NETWORK_READY_BIT);
    }

    if (server_task_handle != NULL) {
        xTaskNotifyGive(server_task_handle);
    }
}
