#include "pch.h"
#include "smipc_api.h"

#include <map>
#include <mutex>
#include <new>
#include <string>

#pragma comment(lib, "Ws2_32.lib")

namespace {

constexpr uint32_t kSmipcMagic = 0x534D4950u; // "SMIP"
/** Bump when shared map layout or header contract changes (incompatible with older DLL/clients). */
constexpr uint32_t kVersion = 4u;
constexpr uint32_t kMaxNamePart = 128u;
constexpr uint32_t kDefaultEventCode = 1u;
constexpr uint32_t kSyncMarker = 0x534D4556u; // "SMEV"

struct SharedHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t queue_capacity;
    uint32_t max_message_size;
    volatile LONG event_write_claim;
    volatile LONG event_read_claim;
    volatile LONG event_count;
    volatile LONG next_slot_sequence;
    volatile LONG working_flag;
    volatile LONG shutdown_flag;
    volatile LONG event_notify_armed;
};

struct ChannelContext {
    HANDLE mapping = nullptr;
    HANDLE buffer_mutex = nullptr;
    HANDLE control_mutex = nullptr;
    HANDLE event_items = nullptr;
    HANDLE event_spaces = nullptr;
    unsigned char* view = nullptr;
    SharedHeader* header = nullptr;
    unsigned char* data_buffer = nullptr;
    smipc_io_event_t* event_queue = nullptr;
    smipc_io_event_t pending_event = {};
    bool has_pending_event = false;
    bool pending_space_reserved = false;
};

struct SyncPacket {
    uint32_t marker;
    smipc_io_event_t event_data;
};

std::once_flag g_winsock_once;
bool g_winsock_ok = false;
std::mutex g_sync_mutex;
std::map<std::string, SOCKET> g_client_sockets;
std::map<uint16_t, SOCKET> g_listener_sockets;

std::wstring make_object_name(const wchar_t* channel_name, const wchar_t* suffix) {
    std::wstring safe_channel = channel_name ? channel_name : L"";
    if (safe_channel.size() > kMaxNamePart) {
        safe_channel.resize(kMaxNamePart);
    }
    return L"Local\\SMIPC_" + safe_channel + L"_" + suffix;
}

void close_handle(HANDLE& handle) {
    if (handle != nullptr) {
        CloseHandle(handle);
        handle = nullptr;
    }
}

void close_socket(SOCKET& sock) {
    if (sock != INVALID_SOCKET) {
        closesocket(sock);
        sock = INVALID_SOCKET;
    }
}

void cleanup(ChannelContext* ctx) {
    if (ctx == nullptr) {
        return;
    }
    if (ctx->view != nullptr) {
        UnmapViewOfFile(ctx->view);
        ctx->view = nullptr;
    }
    ctx->header = nullptr;
    ctx->data_buffer = nullptr;
    ctx->event_queue = nullptr;

    close_handle(ctx->event_spaces);
    close_handle(ctx->event_items);
    close_handle(ctx->control_mutex);
    close_handle(ctx->buffer_mutex);
    close_handle(ctx->mapping);
}

DWORD normalize_timeout(uint32_t timeout_ms) {
    return timeout_ms == SMIPC_TIMEOUT_INFINITE ? INFINITE : timeout_ms;
}

smipc_result_t map_wait_error(DWORD wait_result) {
    return wait_result == WAIT_TIMEOUT ? SMIPC_TIMEOUT : SMIPC_SYSTEM_ERROR;
}

smipc_result_t wait_mutex(HANDLE mutex_handle) {
    const DWORD wait_result = WaitForSingleObject(mutex_handle, INFINITE);
    if (wait_result == WAIT_OBJECT_0 || wait_result == WAIT_ABANDONED) {
        return SMIPC_OK;
    }
    return SMIPC_SYSTEM_ERROR;
}

smipc_result_t validate_header(const SharedHeader* header) {
    if (header == nullptr) {
        return SMIPC_SYSTEM_ERROR;
    }
    if (header->magic != kSmipcMagic || header->version != kVersion) {
        return SMIPC_SYSTEM_ERROR;
    }
    if (header->queue_capacity == 0u || header->max_message_size == 0u) {
        return SMIPC_SYSTEM_ERROR;
    }
    return SMIPC_OK;
}

smipc_result_t create_context(ChannelContext** out_ctx) {
    if (out_ctx == nullptr) {
        return SMIPC_INVALID_ARGUMENT;
    }
    ChannelContext* ctx = new (std::nothrow) ChannelContext();
    if (ctx == nullptr) {
        return SMIPC_SYSTEM_ERROR;
    }
    *out_ctx = ctx;
    return SMIPC_OK;
}

/** Map layout: header on its own cache line(s), then data ring, then event ring. */
constexpr size_t kHeaderMapStride = 64u;

size_t aligned_header_stride() {
    const size_t h = sizeof(SharedHeader);
    return (h + kHeaderMapStride - 1u) / kHeaderMapStride * kHeaderMapStride;
}

size_t calc_total_size(uint32_t queue_capacity, uint32_t max_message_size) {
    const size_t data_bytes = static_cast<size_t>(queue_capacity) * static_cast<size_t>(max_message_size);
    const size_t event_bytes = static_cast<size_t>(queue_capacity) * sizeof(smipc_io_event_t);
    return aligned_header_stride() + data_bytes + event_bytes;
}

void setup_layout(ChannelContext* ctx) {
    const size_t data_bytes = static_cast<size_t>(ctx->header->queue_capacity) * static_cast<size_t>(ctx->header->max_message_size);
    const size_t header_stride = aligned_header_stride();
    ctx->data_buffer = ctx->view + header_stride;
    ctx->event_queue = reinterpret_cast<smipc_io_event_t*>(ctx->data_buffer + data_bytes);
}

unsigned char* slot_ptr(ChannelContext* ctx, uint32_t slot_index) {
    return ctx->data_buffer + static_cast<size_t>(slot_index) * ctx->header->max_message_size;
}

smipc_result_t write_buffer_locked(ChannelContext* ctx, const void* data, uint32_t size, smipc_buffer_ref_t* out_ref) {
    if (ctx->header->shutdown_flag != 0) {
        return SMIPC_CLOSED;
    }
    if (out_ref == nullptr || size > ctx->header->max_message_size) {
        return SMIPC_INVALID_ARGUMENT;
    }
    if (size > 0u && data == nullptr) {
        return SMIPC_INVALID_ARGUMENT;
    }

    const uint32_t sequence = static_cast<uint32_t>(InterlockedIncrement(&ctx->header->next_slot_sequence) - 1);
    const uint32_t slot_index = sequence % ctx->header->queue_capacity;
    if (size > 0u) {
        CopyMemory(slot_ptr(ctx, slot_index), data, size);
    }

    out_ref->slot_index = slot_index;
    out_ref->data_size = size;
    out_ref->sequence = sequence;
    return SMIPC_OK;
}

smipc_result_t read_buffer_locked(
    ChannelContext* ctx,
    const smipc_buffer_ref_t* ref,
    void* buffer,
    uint32_t buffer_size,
    uint32_t* out_size) {
    if (ref == nullptr || out_size == nullptr) {
        return SMIPC_INVALID_ARGUMENT;
    }
    if (ctx->header->shutdown_flag != 0) {
        return SMIPC_CLOSED;
    }
    *out_size = ref->data_size;
    if (ref->slot_index >= ctx->header->queue_capacity || ref->data_size > ctx->header->max_message_size) {
        return SMIPC_INVALID_ARGUMENT;
    }
    if (ref->data_size == 0u) {
        return SMIPC_OK;
    }
    if (buffer == nullptr || buffer_size < ref->data_size) {
        return SMIPC_BUFFER_TOO_SMALL;
    }
    CopyMemory(buffer, slot_ptr(ctx, ref->slot_index), ref->data_size);
    return SMIPC_OK;
}

bool ensure_winsock() {
    std::call_once(g_winsock_once, []() {
        WSADATA wsa_data = {};
        g_winsock_ok = (WSAStartup(MAKEWORD(2, 2), &wsa_data) == 0);
    });
    return g_winsock_ok;
}

smipc_result_t reserve_event_space(HANDLE event_spaces, uint32_t timeout_ms) {
    const DWORD wait_result = WaitForSingleObject(event_spaces, normalize_timeout(timeout_ms));
    if (wait_result != WAIT_OBJECT_0) {
        return map_wait_error(wait_result);
    }
    return SMIPC_OK;
}

smipc_result_t push_event_after_reserved_space(ChannelContext* ctx, const smipc_io_event_t* event, int32_t* out_need_sync_notify) {
    if (ctx->header->shutdown_flag != 0) {
        ReleaseSemaphore(ctx->event_spaces, 1, nullptr);
        return SMIPC_CLOSED;
    }

    const LONG claim = InterlockedIncrement(&ctx->header->event_write_claim) - 1;
    const uint32_t idx = static_cast<uint32_t>(claim) % ctx->header->queue_capacity;

    ctx->event_queue[idx] = *event;
    MemoryBarrier();
    InterlockedIncrement(&ctx->header->event_count);
    ReleaseSemaphore(ctx->event_items, 1, nullptr);

    if (out_need_sync_notify != nullptr) {
        const LONG was_armed = InterlockedCompareExchange(&ctx->header->event_notify_armed, 1, 0);
        *out_need_sync_notify = (was_armed == 0) ? 1 : 0;
    }
    return SMIPC_OK;
}

smipc_result_t pop_event_after_reserved_item(ChannelContext* ctx, smipc_io_event_t* out_event) {
    if (out_event == nullptr) {
        return SMIPC_INVALID_ARGUMENT;
    }

    const LONG available = ctx->header->event_count;
    if (available <= 0) {
        return ctx->header->shutdown_flag != 0 ? SMIPC_CLOSED : SMIPC_TIMEOUT;
    }

    const LONG claim = InterlockedIncrement(&ctx->header->event_read_claim) - 1;
    const uint32_t idx = static_cast<uint32_t>(claim) % ctx->header->queue_capacity;
    *out_event = ctx->event_queue[idx];
    MemoryBarrier();
    const LONG remain = InterlockedDecrement(&ctx->header->event_count);
    if (remain == 0) {
        InterlockedExchange(&ctx->header->event_notify_armed, 0);
    }
    return SMIPC_OK;
}

int send_all(SOCKET sock, const char* data, int total) {
    int sent = 0;
    while (sent < total) {
        const int n = send(sock, data + sent, total - sent, 0);
        if (n <= 0) {
            return -1;
        }
        sent += n;
    }
    return sent;
}

int recv_all(SOCKET sock, char* data, int total) {
    int recved = 0;
    while (recved < total) {
        const int n = recv(sock, data + recved, total - recved, 0);
        if (n <= 0) {
            return -1;
        }
        recved += n;
    }
    return recved;
}

SOCKET create_connected_socket_locked(const char* remote_ip, uint16_t remote_port) {
    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) {
        return INVALID_SOCKET;
    }

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(remote_port);
    if (InetPtonA(AF_INET, remote_ip, &addr.sin_addr) != 1) {
        close_socket(sock);
        return INVALID_SOCKET;
    }
    if (connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        close_socket(sock);
        return INVALID_SOCKET;
    }
    return sock;
}

SOCKET get_or_create_listener_locked(uint16_t listen_port) {
    auto it = g_listener_sockets.find(listen_port);
    if (it != g_listener_sockets.end() && it->second != INVALID_SOCKET) {
        return it->second;
    }

    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) {
        return INVALID_SOCKET;
    }

    const BOOL reuse = TRUE;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(listen_port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
        listen(listener, 8) == SOCKET_ERROR) {
        close_socket(listener);
        return INVALID_SOCKET;
    }

    g_listener_sockets[listen_port] = listener;
    return listener;
}

} // namespace

smipc_result_t smipc_server_create(
    const wchar_t* channel_name,
    uint32_t queue_capacity,
    uint32_t max_message_size,
    smipc_handle_t* out_handle) {
    if (channel_name == nullptr || out_handle == nullptr || queue_capacity == 0u || max_message_size == 0u) {
        return SMIPC_INVALID_ARGUMENT;
    }
    *out_handle = nullptr;

    ChannelContext* ctx = nullptr;
    smipc_result_t result = create_context(&ctx);
    if (result != SMIPC_OK) {
        return result;
    }

    const size_t total_size = calc_total_size(queue_capacity, max_message_size);
    if (total_size > static_cast<size_t>(0xFFFFFFFFu)) {
        delete ctx;
        return SMIPC_INVALID_ARGUMENT;
    }

    const std::wstring map_name = make_object_name(channel_name, L"MAP");
    const std::wstring buffer_mutex_name = make_object_name(channel_name, L"MUTEX_BUFFER");
    const std::wstring control_mutex_name = make_object_name(channel_name, L"MUTEX_CONTROL");
    const std::wstring items_name = make_object_name(channel_name, L"EVENT_ITEMS");
    const std::wstring spaces_name = make_object_name(channel_name, L"EVENT_SPACES");

    ctx->mapping = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0u, static_cast<DWORD>(total_size), map_name.c_str());
    if (ctx->mapping == nullptr) {
        delete ctx;
        return SMIPC_SYSTEM_ERROR;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        cleanup(ctx);
        delete ctx;
        return SMIPC_ALREADY_EXISTS;
    }

    ctx->view = static_cast<unsigned char*>(MapViewOfFile(ctx->mapping, FILE_MAP_ALL_ACCESS, 0u, 0u, total_size));
    if (ctx->view == nullptr) {
        cleanup(ctx);
        delete ctx;
        return SMIPC_SYSTEM_ERROR;
    }

    ZeroMemory(ctx->view, total_size);
    ctx->header = reinterpret_cast<SharedHeader*>(ctx->view);
    ctx->header->magic = kSmipcMagic;
    ctx->header->version = kVersion;
    ctx->header->queue_capacity = queue_capacity;
    ctx->header->max_message_size = max_message_size;
    ctx->header->event_write_claim = 0;
    ctx->header->event_read_claim = 0;
    ctx->header->event_count = 0;
    ctx->header->next_slot_sequence = 0;
    ctx->header->working_flag = 0;
    ctx->header->shutdown_flag = 0;
    ctx->header->event_notify_armed = 0;
    setup_layout(ctx);
    ctx->buffer_mutex = CreateMutexW(nullptr, FALSE, buffer_mutex_name.c_str());
    if (ctx->buffer_mutex == nullptr) {
        cleanup(ctx);
        delete ctx;
        return SMIPC_SYSTEM_ERROR;
    }
    ctx->control_mutex = CreateMutexW(nullptr, FALSE, control_mutex_name.c_str());
    if (ctx->control_mutex == nullptr) {
        cleanup(ctx);
        delete ctx;
        return SMIPC_SYSTEM_ERROR;
    }
    ctx->event_items = CreateSemaphoreW(nullptr, 0, static_cast<LONG>(queue_capacity), items_name.c_str());
    if (ctx->event_items == nullptr) {
        cleanup(ctx);
        delete ctx;
        return SMIPC_SYSTEM_ERROR;
    }
    ctx->event_spaces = CreateSemaphoreW(
        nullptr, static_cast<LONG>(queue_capacity), static_cast<LONG>(queue_capacity), spaces_name.c_str());
    if (ctx->event_spaces == nullptr) {
        cleanup(ctx);
        delete ctx;
        return SMIPC_SYSTEM_ERROR;
    }

    *out_handle = reinterpret_cast<smipc_handle_t>(ctx);
    return SMIPC_OK;
}

smipc_result_t smipc_client_connect(const wchar_t* channel_name, smipc_handle_t* out_handle) {
    if (channel_name == nullptr || out_handle == nullptr) {
        return SMIPC_INVALID_ARGUMENT;
    }
    *out_handle = nullptr;

    ChannelContext* ctx = nullptr;
    smipc_result_t result = create_context(&ctx);
    if (result != SMIPC_OK) {
        return result;
    }

    const std::wstring map_name = make_object_name(channel_name, L"MAP");
    const std::wstring buffer_mutex_name = make_object_name(channel_name, L"MUTEX_BUFFER");
    const std::wstring control_mutex_name = make_object_name(channel_name, L"MUTEX_CONTROL");
    const std::wstring items_name = make_object_name(channel_name, L"EVENT_ITEMS");
    const std::wstring spaces_name = make_object_name(channel_name, L"EVENT_SPACES");

    ctx->mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, map_name.c_str());
    if (ctx->mapping == nullptr) {
        delete ctx;
        return SMIPC_NOT_FOUND;
    }

    ctx->view = static_cast<unsigned char*>(MapViewOfFile(ctx->mapping, FILE_MAP_ALL_ACCESS, 0u, 0u, 0u));
    if (ctx->view == nullptr) {
        cleanup(ctx);
        delete ctx;
        return SMIPC_SYSTEM_ERROR;
    }
    ctx->header = reinterpret_cast<SharedHeader*>(ctx->view);
    result = validate_header(ctx->header);
    if (result != SMIPC_OK) {
        cleanup(ctx);
        delete ctx;
        return result;
    }
    setup_layout(ctx);

    ctx->buffer_mutex = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, buffer_mutex_name.c_str());
    if (ctx->buffer_mutex == nullptr) {
        cleanup(ctx);
        delete ctx;
        return SMIPC_NOT_FOUND;
    }
    ctx->control_mutex = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, control_mutex_name.c_str());
    if (ctx->control_mutex == nullptr) {
        cleanup(ctx);
        delete ctx;
        return SMIPC_NOT_FOUND;
    }
    ctx->event_items = OpenSemaphoreW(SYNCHRONIZE | SEMAPHORE_MODIFY_STATE, FALSE, items_name.c_str());
    if (ctx->event_items == nullptr) {
        cleanup(ctx);
        delete ctx;
        return SMIPC_NOT_FOUND;
    }
    ctx->event_spaces = OpenSemaphoreW(SYNCHRONIZE | SEMAPHORE_MODIFY_STATE, FALSE, spaces_name.c_str());
    if (ctx->event_spaces == nullptr) {
        cleanup(ctx);
        delete ctx;
        return SMIPC_NOT_FOUND;
    }

    *out_handle = reinterpret_cast<smipc_handle_t>(ctx);
    return SMIPC_OK;
}

smipc_result_t smipc_buffer_write(smipc_handle_t handle, const void* data, uint32_t size, smipc_buffer_ref_t* out_ref) {
    if (handle == nullptr || out_ref == nullptr) {
        return SMIPC_INVALID_ARGUMENT;
    }
    if (size > 0u && data == nullptr) {
        return SMIPC_INVALID_ARGUMENT;
    }
    ChannelContext* ctx = reinterpret_cast<ChannelContext*>(handle);
    smipc_result_t result = wait_mutex(ctx->buffer_mutex);
    if (result != SMIPC_OK) {
        return result;
    }
    result = write_buffer_locked(ctx, data, size, out_ref);
    ReleaseMutex(ctx->buffer_mutex);
    return result;
}

smipc_result_t smipc_buffer_read(
    smipc_handle_t handle,
    const smipc_buffer_ref_t* ref,
    void* buffer,
    uint32_t buffer_size,
    uint32_t* out_size) {
    if (handle == nullptr || ref == nullptr || out_size == nullptr) {
        return SMIPC_INVALID_ARGUMENT;
    }
    ChannelContext* ctx = reinterpret_cast<ChannelContext*>(handle);
    smipc_result_t result = wait_mutex(ctx->buffer_mutex);
    if (result != SMIPC_OK) {
        return result;
    }
    result = read_buffer_locked(ctx, ref, buffer, buffer_size, out_size);
    ReleaseMutex(ctx->buffer_mutex);
    return result;
}

smipc_result_t smipc_event_push(smipc_handle_t handle, const smipc_io_event_t* event, uint32_t timeout_ms) {
    return smipc_event_push_ex(handle, event, timeout_ms, nullptr);
}

smipc_result_t smipc_event_push_ex(
    smipc_handle_t handle,
    const smipc_io_event_t* event,
    uint32_t timeout_ms,
    int32_t* out_need_sync_notify) {
    if (handle == nullptr || event == nullptr) {
        return SMIPC_INVALID_ARGUMENT;
    }
    ChannelContext* ctx = reinterpret_cast<ChannelContext*>(handle);
    smipc_result_t result = reserve_event_space(ctx->event_spaces, timeout_ms);
    if (result != SMIPC_OK) {
        return result;
    }
    return push_event_after_reserved_space(ctx, event, out_need_sync_notify);
}

smipc_result_t smipc_event_push_batch(
    smipc_handle_t handle,
    const smipc_io_event_t* events,
    uint32_t event_count,
    uint32_t timeout_ms,
    uint32_t* out_pushed_count,
    int32_t* out_need_sync_notify) {
    if (handle == nullptr || events == nullptr || event_count == 0u) {
        return SMIPC_INVALID_ARGUMENT;
    }
    if (out_pushed_count != nullptr) {
        *out_pushed_count = 0u;
    }
    if (out_need_sync_notify != nullptr) {
        *out_need_sync_notify = 0;
    }

    ChannelContext* ctx = reinterpret_cast<ChannelContext*>(handle);
    uint32_t pushed = 0;
    int32_t notify = 0;
    for (uint32_t i = 0; i < event_count; ++i) {
        const uint32_t per_timeout = (i == 0) ? timeout_ms : 0u;
        smipc_result_t result = reserve_event_space(ctx->event_spaces, per_timeout);
        if (result != SMIPC_OK) {
            if (pushed > 0u) {
                break;
            }
            return result;
        }
        int32_t local_notify = 0;
        result = push_event_after_reserved_space(ctx, &events[i], &local_notify);
        if (result != SMIPC_OK) {
            if (pushed > 0u) {
                break;
            }
            return result;
        }
        notify = (notify != 0 || local_notify != 0) ? 1 : 0;
        ++pushed;
    }

    if (out_pushed_count != nullptr) {
        *out_pushed_count = pushed;
    }
    if (out_need_sync_notify != nullptr) {
        *out_need_sync_notify = notify;
    }
    return pushed > 0u ? SMIPC_OK : SMIPC_TIMEOUT;
}

smipc_result_t smipc_event_pop(smipc_handle_t handle, smipc_io_event_t* out_event, uint32_t timeout_ms) {
    if (handle == nullptr || out_event == nullptr) {
        return SMIPC_INVALID_ARGUMENT;
    }
    ChannelContext* ctx = reinterpret_cast<ChannelContext*>(handle);

    const DWORD wait_result = WaitForSingleObject(ctx->event_items, normalize_timeout(timeout_ms));
    if (wait_result != WAIT_OBJECT_0) {
        if (ctx->header != nullptr && ctx->header->shutdown_flag != 0) {
            return SMIPC_CLOSED;
        }
        return map_wait_error(wait_result);
    }

    smipc_result_t result = pop_event_after_reserved_item(ctx, out_event);
    if (result != SMIPC_OK) {
        if (result != SMIPC_CLOSED) {
            ReleaseSemaphore(ctx->event_items, 1, nullptr);
        }
        return result;
    }
    ReleaseSemaphore(ctx->event_spaces, 1, nullptr);
    return SMIPC_OK;
}

smipc_result_t smipc_event_pop_batch(
    smipc_handle_t handle,
    smipc_io_event_t* out_events,
    uint32_t max_event_count,
    uint32_t timeout_ms,
    uint32_t* out_popped_count) {
    if (handle == nullptr || out_events == nullptr || max_event_count == 0u) {
        return SMIPC_INVALID_ARGUMENT;
    }
    if (out_popped_count != nullptr) {
        *out_popped_count = 0u;
    }

    ChannelContext* ctx = reinterpret_cast<ChannelContext*>(handle);
    uint32_t popped = 0;
    for (uint32_t i = 0; i < max_event_count; ++i) {
        const uint32_t per_timeout = (i == 0) ? timeout_ms : 0u;
        const DWORD wait_result = WaitForSingleObject(ctx->event_items, normalize_timeout(per_timeout));
        if (wait_result != WAIT_OBJECT_0) {
            if (popped > 0u) {
                break;
            }
            if (ctx->header != nullptr && ctx->header->shutdown_flag != 0) {
                return SMIPC_CLOSED;
            }
            return map_wait_error(wait_result);
        }

        smipc_result_t result = pop_event_after_reserved_item(ctx, &out_events[popped]);
        if (result != SMIPC_OK) {
            if (result != SMIPC_CLOSED) {
                ReleaseSemaphore(ctx->event_items, 1, nullptr);
            }
            if (popped > 0u) {
                break;
            }
            return result;
        }
        ReleaseSemaphore(ctx->event_spaces, 1, nullptr);
        ++popped;
    }

    if (out_popped_count != nullptr) {
        *out_popped_count = popped;
    }
    if (popped == 0u) {
        return SMIPC_TIMEOUT;
    }
    return SMIPC_OK;
}

smipc_result_t smipc_set_working_flag(smipc_handle_t handle, int32_t flag) {
    if (handle == nullptr) {
        return SMIPC_INVALID_ARGUMENT;
    }
    ChannelContext* ctx = reinterpret_cast<ChannelContext*>(handle);
    InterlockedExchange(&ctx->header->working_flag, static_cast<LONG>(flag));
    return SMIPC_OK;
}

smipc_result_t smipc_get_working_flag(smipc_handle_t handle, int32_t* out_flag) {
    if (handle == nullptr || out_flag == nullptr) {
        return SMIPC_INVALID_ARGUMENT;
    }
    ChannelContext* ctx = reinterpret_cast<ChannelContext*>(handle);
    *out_flag = static_cast<int32_t>(InterlockedCompareExchange(&ctx->header->working_flag, 0, 0));
    return SMIPC_OK;
}

smipc_result_t smipc_send(smipc_handle_t handle, const void* data, uint32_t size, uint32_t timeout_ms) {
    if (handle == nullptr) {
        return SMIPC_INVALID_ARGUMENT;
    }
    if (size > 0u && data == nullptr) {
        return SMIPC_INVALID_ARGUMENT;
    }
    ChannelContext* ctx = reinterpret_cast<ChannelContext*>(handle);

    smipc_result_t result = reserve_event_space(ctx->event_spaces, timeout_ms);
    if (result != SMIPC_OK) {
        return result;
    }

    result = wait_mutex(ctx->buffer_mutex);
    if (result != SMIPC_OK) {
        ReleaseSemaphore(ctx->event_spaces, 1, nullptr);
        return result;
    }

    smipc_buffer_ref_t ref = {};
    result = write_buffer_locked(ctx, data, size, &ref);
    ReleaseMutex(ctx->buffer_mutex);
    if (result != SMIPC_OK) {
        ReleaseSemaphore(ctx->event_spaces, 1, nullptr);
        return result;
    }

    smipc_io_event_t event_data = {};
    event_data.event_id = ref.sequence;
    event_data.event_code = kDefaultEventCode;
    event_data.user_tag = 0;
    event_data.buffer_ref = ref;
    return push_event_after_reserved_space(ctx, &event_data, nullptr);
}

smipc_result_t smipc_receive(
    smipc_handle_t handle,
    void* buffer,
    uint32_t buffer_size,
    uint32_t* out_size,
    uint32_t timeout_ms) {
    if (handle == nullptr || out_size == nullptr) {
        return SMIPC_INVALID_ARGUMENT;
    }
    *out_size = 0u;
    ChannelContext* ctx = reinterpret_cast<ChannelContext*>(handle);

    smipc_io_event_t event_data = {};
    smipc_result_t pop_result = SMIPC_OK;
    if (ctx->has_pending_event) {
        event_data = ctx->pending_event;
    } else {
        const DWORD wait_result = WaitForSingleObject(ctx->event_items, normalize_timeout(timeout_ms));
        if (wait_result != WAIT_OBJECT_0) {
            if (ctx->header != nullptr && ctx->header->shutdown_flag != 0) {
                return SMIPC_CLOSED;
            }
            return map_wait_error(wait_result);
        }

        pop_result = pop_event_after_reserved_item(ctx, &event_data);
        if (pop_result != SMIPC_OK && pop_result != SMIPC_CLOSED) {
            if (pop_result != SMIPC_CLOSED) {
                ReleaseSemaphore(ctx->event_items, 1, nullptr);
            }
            return pop_result;
        }
        if (pop_result == SMIPC_OK) {
            ctx->pending_space_reserved = true;
        }
    }
    if (pop_result == SMIPC_CLOSED && !ctx->has_pending_event) {
        return SMIPC_CLOSED;
    }

    smipc_result_t lock_result = wait_mutex(ctx->buffer_mutex);
    if (lock_result != SMIPC_OK) {
        return lock_result;
    }
    smipc_result_t read_result = read_buffer_locked(ctx, &event_data.buffer_ref, buffer, buffer_size, out_size);
    ReleaseMutex(ctx->buffer_mutex);
    if (read_result != SMIPC_OK) {
        if (read_result == SMIPC_BUFFER_TOO_SMALL) {
            ctx->pending_event = event_data;
            ctx->has_pending_event = true;
            return read_result;
        }
        if (ctx->pending_space_reserved) {
            ReleaseSemaphore(ctx->event_spaces, 1, nullptr);
            ctx->pending_space_reserved = false;
        }
        return read_result;
    }
    ctx->has_pending_event = false;
    if (ctx->pending_space_reserved) {
        ReleaseSemaphore(ctx->event_spaces, 1, nullptr);
        ctx->pending_space_reserved = false;
    }
    return pop_result;
}

smipc_result_t smipc_request_shutdown(smipc_handle_t handle) {
    if (handle == nullptr) {
        return SMIPC_INVALID_ARGUMENT;
    }
    ChannelContext* ctx = reinterpret_cast<ChannelContext*>(handle);
    if (ctx->header == nullptr) {
        return SMIPC_CLOSED;
    }

    smipc_result_t result = wait_mutex(ctx->control_mutex);
    if (result != SMIPC_OK) {
        return result;
    }
    InterlockedExchange(&ctx->header->shutdown_flag, 1);
    const LONG to_release = static_cast<LONG>(ctx->header->queue_capacity);
    ReleaseMutex(ctx->control_mutex);

    ReleaseSemaphore(ctx->event_items, to_release, nullptr);
    ReleaseSemaphore(ctx->event_spaces, to_release, nullptr);
    return SMIPC_OK;
}

smipc_result_t smipc_send_sync_event(const char* remote_ip, uint16_t remote_port, const smipc_io_event_t* event) {
    if (remote_ip == nullptr || event == nullptr || remote_port == 0u) {
        return SMIPC_INVALID_ARGUMENT;
    }
    if (!ensure_winsock()) {
        return SMIPC_SYSTEM_ERROR;
    }

    SyncPacket packet = {};
    packet.marker = kSyncMarker;
    packet.event_data = *event;
    const std::string key = std::string(remote_ip) + ":" + std::to_string(remote_port);

    std::lock_guard<std::mutex> lock(g_sync_mutex);
    SOCKET sock = INVALID_SOCKET;
    auto it = g_client_sockets.find(key);
    if (it != g_client_sockets.end()) {
        sock = it->second;
    } else {
        sock = create_connected_socket_locked(remote_ip, remote_port);
        if (sock == INVALID_SOCKET) {
            return SMIPC_NOT_FOUND;
        }
        g_client_sockets[key] = sock;
    }

    int sent = send_all(sock, reinterpret_cast<const char*>(&packet), static_cast<int>(sizeof(packet)));
    if (sent != static_cast<int>(sizeof(packet))) {
        close_socket(sock);
        g_client_sockets.erase(key);
        sock = create_connected_socket_locked(remote_ip, remote_port);
        if (sock == INVALID_SOCKET) {
            return SMIPC_SYSTEM_ERROR;
        }
        g_client_sockets[key] = sock;
        sent = send_all(sock, reinterpret_cast<const char*>(&packet), static_cast<int>(sizeof(packet)));
    }
    return sent == static_cast<int>(sizeof(packet)) ? SMIPC_OK : SMIPC_SYSTEM_ERROR;
}

smipc_result_t smipc_wait_sync_event(uint16_t listen_port, smipc_io_event_t* out_event, uint32_t timeout_ms) {
    if (listen_port == 0u || out_event == nullptr) {
        return SMIPC_INVALID_ARGUMENT;
    }
    if (!ensure_winsock()) {
        return SMIPC_SYSTEM_ERROR;
    }

    SOCKET listener = INVALID_SOCKET;
    {
        std::lock_guard<std::mutex> lock(g_sync_mutex);
        listener = get_or_create_listener_locked(listen_port);
        if (listener == INVALID_SOCKET) {
            return SMIPC_SYSTEM_ERROR;
        }
    }

    fd_set read_set;
    FD_ZERO(&read_set);
    FD_SET(listener, &read_set);

    timeval tv = {};
    timeval* tv_ptr = nullptr;
    if (timeout_ms != SMIPC_TIMEOUT_INFINITE) {
        tv.tv_sec = static_cast<long>(timeout_ms / 1000u);
        tv.tv_usec = static_cast<long>((timeout_ms % 1000u) * 1000u);
        tv_ptr = &tv;
    }

    const int sel = select(0, &read_set, nullptr, nullptr, tv_ptr);
    if (sel <= 0) {
        return sel == 0 ? SMIPC_TIMEOUT : SMIPC_SYSTEM_ERROR;
    }

    SOCKET peer = accept(listener, nullptr, nullptr);
    if (peer == INVALID_SOCKET) {
        return SMIPC_SYSTEM_ERROR;
    }

    SyncPacket packet = {};
    const int got = recv_all(peer, reinterpret_cast<char*>(&packet), static_cast<int>(sizeof(packet)));
    close_socket(peer);

    if (got != static_cast<int>(sizeof(packet)) || packet.marker != kSyncMarker) {
        return SMIPC_SYSTEM_ERROR;
    }

    *out_event = packet.event_data;
    return SMIPC_OK;
}

void smipc_close(smipc_handle_t handle) {
    if (handle == nullptr) {
        return;
    }
    ChannelContext* ctx = reinterpret_cast<ChannelContext*>(handle);
    cleanup(ctx);
    delete ctx;
}
