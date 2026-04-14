#include <windows.h>

#include <stdint.h>

#include <iostream>
#include <string>
#include <vector>

#include "..\SMIPC\smipc_api.h"

namespace {

std::wstring utf8_to_wide(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(size, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

std::wstring get_arg_w(int argc, wchar_t* argv[], const std::wstring& key, const std::wstring& fallback) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::wstring(argv[i]) == key) {
            return argv[i + 1];
        }
    }
    return fallback;
}

constexpr smipc_event_type_t kDemoEvtClientReq = 1u;
constexpr smipc_event_type_t kDemoEvtServerResp = 2u;
/** Matches ClientUI stress batch event type. */
constexpr smipc_event_type_t kDemoEvtStressBatch = 10u;

smipc_result_t send_resp_shm(smipc_handle_t resp, const void* data, uint32_t size) {
    smipc_buffer_ref_t ref = {};
    smipc_result_t r = smipc_buffer_write(resp, data, size, &ref);
    if (r != SMIPC_OK) {
        return r;
    }
    smipc_io_event_t ev = {};
    ev.event_id = ref.sequence;
    ev.event_code = kDemoEvtServerResp;
    ev.user_tag = 0u;
    ev.buffer_ref = ref;
    r = smipc_event_push(resp, &ev, 5000u);
    if (r != SMIPC_OK) {
        return r;
    }
    smipc_set_working_flag(resp, 1);
    return SMIPC_OK;
}

void process_one_req_event(
    smipc_handle_t req,
    smipc_handle_t resp,
    const smipc_io_event_t* ev,
    bool* running,
    uint64_t* handled) {
    if (ev->event_code != kDemoEvtClientReq && ev->event_code != kDemoEvtStressBatch) {
        return;
    }
    std::vector<char> buf(4096);
    uint32_t sz = 0;
    if (smipc_buffer_read(req, &ev->buffer_ref, buf.data(), static_cast<uint32_t>(buf.size()), &sz) != SMIPC_OK) {
        return;
    }
    const std::string incoming(buf.data(), buf.data() + sz);
    std::wcout << L"[recv] " << utf8_to_wide(incoming) << std::endl;

    std::string reply;
    if (incoming == "quit") {
        reply = "server stopping";
        *running = false;
    } else {
        reply = "echo: " + incoming;
    }
    if (send_resp_shm(resp, reply.data(), static_cast<uint32_t>(reply.size())) != SMIPC_OK) {
        std::wcerr << L"resp send failed" << std::endl;
    }
    ++(*handled);
}

void server_loop_shm(smipc_handle_t req, smipc_handle_t resp, bool* running, uint64_t* handled) {
    constexpr uint32_t kBatch = 32u;
    smipc_io_event_t batch[kBatch] = {};

    while (*running) {
        uint32_t n = 0;
        smipc_result_t pr = smipc_event_pop_batch(req, batch, kBatch, SMIPC_TIMEOUT_INFINITE, &n);
        if (pr == SMIPC_CLOSED) {
            *running = false;
            return;
        }
        if (pr != SMIPC_OK) {
            continue;
        }
        if (n == 0u) {
            continue;
        }

        for (uint32_t i = 0; i < n; ++i) {
            process_one_req_event(req, resp, &batch[i], running, handled);
            if (!*running) {
                smipc_set_working_flag(req, 0);
                return;
            }
        }
        smipc_set_working_flag(req, 0);

        for (;;) {
            n = 0;
            pr = smipc_event_pop_batch(req, batch, kBatch, 0u, &n);
            if (pr == SMIPC_CLOSED) {
                *running = false;
                return;
            }
            if (pr != SMIPC_OK || n == 0u) {
                break;
            }
            for (uint32_t i = 0; i < n; ++i) {
                process_one_req_event(req, resp, &batch[i], running, handled);
                if (!*running) {
                    smipc_set_working_flag(req, 0);
                    return;
                }
            }
            smipc_set_working_flag(req, 0);
        }
    }
}

} // namespace

int wmain(int argc, wchar_t* argv[]) {
    const std::wstring base = get_arg_w(argc, argv, L"--channel", L"SMIPC_DEMO");
    const std::wstring req_name = base + L"_REQ";
    const std::wstring resp_name = base + L"_RESP";

    smipc_handle_t req = nullptr;
    smipc_handle_t resp = nullptr;

    if (smipc_server_create(req_name.c_str(), 256u, 4096u, &req) != SMIPC_OK) {
        std::wcerr << L"Create req channel failed: " << req_name << std::endl;
        return 1;
    }
    if (smipc_server_create(resp_name.c_str(), 256u, 4096u, &resp) != SMIPC_OK) {
        smipc_close(req);
        std::wcerr << L"Create resp channel failed: " << resp_name << std::endl;
        return 2;
    }

    std::wcout << L"Server (SHM only): smipc_server_create, buffer_*, event_*, working_flag" << std::endl;
    std::wcout << L"channel base=" << base << L"  REQ/RESP suffix _REQ _RESP" << std::endl;
    std::wcout << L"Send \"quit\" from client to stop." << std::endl;

    uint64_t handled = 0;
    bool running = true;
    server_loop_shm(req, resp, &running, &handled);

    smipc_request_shutdown(req);
    smipc_request_shutdown(resp);
    smipc_close(resp);
    smipc_close(req);

    std::wcout << L"Server stopped. handled=" << handled << std::endl;
    return 0;
}
