#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef SMIPC_EXPORTS
#define SMIPC_API __declspec(dllexport)
#else
#define SMIPC_API __declspec(dllimport)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/*
 * SMIPC shared-memory IPC (per named channel)
 *
 * Layout:
 *   1) Data buffer: payload bytes between peers (size ~ queue_capacity * max_message_size).
 *   2) IO event queue: compact events; each has an event type / command in event_code and an
 *      optional buffer_ref (set buffer_ref.data_size == 0 for type-only notifications).
 *
 * Typical AppA -> AppB flow:
 *   1) smipc_buffer_write()     (size may be 0 for no payload; data may be NULL)
 *   2) smipc_event_push*()      event with event_code (cmd / type)
 *   3) smipc_set_working_flag(1) sender: work pending for peer
 *   4) AppB: smipc_event_pop*() then smipc_buffer_read() if needed
 *   5) smipc_set_working_flag(0) receiver: done
 *
 * AppB -> AppA is symmetric (often a second channel, e.g. *_REQ / *_RESP).
 *
 * smipc_send / smipc_receive wrap the above with a fixed default event type.
 * smipc_send_sync_event / smipc_wait_sync_event are optional cross-process wakeups (not SHM).
 */

#define SMIPC_TIMEOUT_INFINITE 0xFFFFFFFFu

typedef void* smipc_handle_t;

/** Command / event type id; same meaning as smipc_io_event_t::event_code. */
typedef uint32_t smipc_event_type_t;

typedef enum smipc_result_t {
    SMIPC_OK = 0,
    SMIPC_INVALID_ARGUMENT = 1,
    SMIPC_ALREADY_EXISTS = 2,
    SMIPC_NOT_FOUND = 3,
    SMIPC_TIMEOUT = 4,
    SMIPC_BUFFER_TOO_SMALL = 5,
    SMIPC_CLOSED = 6,
    SMIPC_SYSTEM_ERROR = 7
} smipc_result_t;

typedef struct smipc_buffer_ref_t {
    uint32_t slot_index;
    uint32_t data_size;
    uint32_t sequence;
} smipc_buffer_ref_t;

typedef struct smipc_io_event_t {
    uint32_t event_id; /**< Correlator or sequence id (app-defined). */
    uint32_t event_code; /**< Event type / command (cmd); same as smipc_event_type_t. */
    uint32_t user_tag; /**< Optional tag. */
    smipc_buffer_ref_t buffer_ref; /**< data_size==0: no buffer payload, type-only event. */
} smipc_io_event_t;

SMIPC_API smipc_result_t smipc_server_create(
    const wchar_t* channel_name,
    uint32_t queue_capacity,
    uint32_t max_message_size,
    smipc_handle_t* out_handle);

SMIPC_API smipc_result_t smipc_client_connect(
    const wchar_t* channel_name,
    smipc_handle_t* out_handle);

SMIPC_API smipc_result_t smipc_send(
    smipc_handle_t handle,
    const void* data,
    uint32_t size,
    uint32_t timeout_ms);

SMIPC_API smipc_result_t smipc_receive(
    smipc_handle_t handle,
    void* buffer,
    uint32_t buffer_size,
    uint32_t* out_size,
    uint32_t timeout_ms);

SMIPC_API smipc_result_t smipc_request_shutdown(smipc_handle_t handle);

/** Write payload; size may be 0 (reserves slot/sequence only; data may be NULL). */
SMIPC_API smipc_result_t smipc_buffer_write(
    smipc_handle_t handle,
    const void* data,
    uint32_t size,
    smipc_buffer_ref_t* out_ref);

/** Read by ref; if ref->data_size==0, no bytes copied; buffer may be NULL. */
SMIPC_API smipc_result_t smipc_buffer_read(
    smipc_handle_t handle,
    const smipc_buffer_ref_t* ref,
    void* buffer,
    uint32_t buffer_size,
    uint32_t* out_size);

SMIPC_API smipc_result_t smipc_event_push(
    smipc_handle_t handle,
    const smipc_io_event_t* event,
    uint32_t timeout_ms);

SMIPC_API smipc_result_t smipc_event_push_ex(
    smipc_handle_t handle,
    const smipc_io_event_t* event,
    uint32_t timeout_ms,
    int32_t* out_need_sync_notify);

SMIPC_API smipc_result_t smipc_event_push_batch(
    smipc_handle_t handle,
    const smipc_io_event_t* events,
    uint32_t event_count,
    uint32_t timeout_ms,
    uint32_t* out_pushed_count,
    int32_t* out_need_sync_notify);

SMIPC_API smipc_result_t smipc_event_pop(
    smipc_handle_t handle,
    smipc_io_event_t* out_event,
    uint32_t timeout_ms);

SMIPC_API smipc_result_t smipc_event_pop_batch(
    smipc_handle_t handle,
    smipc_io_event_t* out_events,
    uint32_t max_event_count,
    uint32_t timeout_ms,
    uint32_t* out_popped_count);

/**
 * working_flag is application-owned (sender sets 1, receiver clears 0).
 * smipc_send, smipc_event_push*, smipc_buffer_write, etc. do not modify it.
 */
SMIPC_API smipc_result_t smipc_set_working_flag(smipc_handle_t handle, int32_t flag);

SMIPC_API smipc_result_t smipc_get_working_flag(smipc_handle_t handle, int32_t* out_flag);

SMIPC_API smipc_result_t smipc_send_sync_event(
    const char* remote_ip,
    uint16_t remote_port,
    const smipc_io_event_t* event);

SMIPC_API smipc_result_t smipc_wait_sync_event(
    uint16_t listen_port,
    smipc_io_event_t* out_event,
    uint32_t timeout_ms);

SMIPC_API void smipc_close(smipc_handle_t handle);

#ifdef __cplusplus
}
#endif
