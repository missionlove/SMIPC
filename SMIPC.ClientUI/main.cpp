#include <windows.h>

#include <stdint.h>

#include <chrono>
#include <sstream>
#include <string>
#include <vector>

#include "..\SMIPC\smipc_api.h"

namespace {

constexpr smipc_event_type_t kDemoEvtClientReq = 1u;
constexpr smipc_event_type_t kDemoEvtStressBatch = 10u;

constexpr int IDC_CHANNEL = 1001;
constexpr int IDC_MESSAGE = 1002;
constexpr int IDC_LOG = 1003;
constexpr int IDC_CONNECT = 1004;
constexpr int IDC_DISCONNECT = 1005;
constexpr int IDC_SEND = 1006;
constexpr int IDC_RECEIVE = 1007;
constexpr int IDC_STRESS = 1008;

HWND g_channel = nullptr;
HWND g_message = nullptr;
HWND g_log = nullptr;
smipc_handle_t g_req = nullptr;
smipc_handle_t g_resp = nullptr;

std::string wide_to_utf8(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(size, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_wide(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(size, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

std::wstring get_text(HWND edit) {
    const int len = GetWindowTextLengthW(edit);
    std::wstring text(static_cast<size_t>(len) + 1, L'\0');
    GetWindowTextW(edit, text.data(), len + 1);
    text.resize(static_cast<size_t>(len));
    return text;
}

void append_log(const std::wstring& line) {
    int len = GetWindowTextLengthW(g_log);
    SendMessageW(g_log, EM_SETSEL, static_cast<WPARAM>(len), static_cast<LPARAM>(len));
    const std::wstring with_crlf = line + L"\r\n";
    SendMessageW(g_log, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(with_crlf.c_str()));
}

void disconnect_channels() {
    if (g_req != nullptr) {
        smipc_close(g_req);
        g_req = nullptr;
    }
    if (g_resp != nullptr) {
        smipc_close(g_resp);
        g_resp = nullptr;
    }
}

bool connect_channels() {
    disconnect_channels();
    const std::wstring base = get_text(g_channel);
    if (base.empty()) {
        append_log(L"channel cannot be empty.");
        return false;
    }

    const std::wstring req_name = base + L"_REQ";
    const std::wstring resp_name = base + L"_RESP";

    for (int i = 0; i < 40; ++i) {
        if (smipc_client_connect(req_name.c_str(), &g_req) == SMIPC_OK) {
            break;
        }
        Sleep(50);
    }
    for (int i = 0; i < 40; ++i) {
        if (smipc_client_connect(resp_name.c_str(), &g_resp) == SMIPC_OK) {
            break;
        }
        Sleep(50);
    }

    if (g_req == nullptr || g_resp == nullptr) {
        append_log(L"connect failed. start SMIPC.ServerDemo.exe first.");
        disconnect_channels();
        return false;
    }

    append_log(L"connected (SHM: smipc_client_connect, buffer_*, event_*, working_flag).");
    return true;
}

smipc_result_t send_req_shm(const std::string& payload) {
    if (g_req == nullptr) {
        return SMIPC_INVALID_ARGUMENT;
    }
    smipc_buffer_ref_t ref = {};
    smipc_result_t r = smipc_buffer_write(g_req, payload.data(), static_cast<uint32_t>(payload.size()), &ref);
    if (r != SMIPC_OK) {
        return r;
    }
    smipc_io_event_t ev = {};
    ev.event_id = ref.sequence;
    ev.event_code = kDemoEvtClientReq;
    ev.user_tag = 0u;
    ev.buffer_ref = ref;
    r = smipc_event_push(g_req, &ev, 5000u);
    if (r != SMIPC_OK) {
        return r;
    }
    smipc_set_working_flag(g_req, 1);
    return SMIPC_OK;
}

void drain_resp_messages(uint32_t first_wait_ms) {
    if (g_resp == nullptr) {
        return;
    }
    constexpr uint32_t kBatch = 32u;
    smipc_io_event_t batch[kBatch] = {};
    uint32_t n = 0;
    smipc_result_t r = smipc_event_pop_batch(g_resp, batch, kBatch, first_wait_ms, &n);
    if (r != SMIPC_OK && r != SMIPC_CLOSED) {
        return;
    }
    auto process_one = [&](uint32_t i) {
        std::vector<char> buf(4096);
        uint32_t sz = 0;
        if (smipc_buffer_read(g_resp, &batch[i].buffer_ref, buf.data(), static_cast<uint32_t>(buf.size()), &sz) != SMIPC_OK) {
            return;
        }
        const std::wstring text = utf8_to_wide(std::string(buf.data(), buf.data() + sz));
        append_log(L"recv: " + text);
    };
    for (uint32_t i = 0; i < n; ++i) {
        process_one(i);
    }
    for (;;) {
        n = 0;
        r = smipc_event_pop_batch(g_resp, batch, kBatch, 0u, &n);
        if (r != SMIPC_OK || n == 0u) {
            break;
        }
        for (uint32_t i = 0; i < n; ++i) {
            process_one(i);
        }
    }
    smipc_set_working_flag(g_resp, 0);
}

void on_send() {
    if (g_req == nullptr && !connect_channels()) {
        return;
    }
    const std::wstring input = get_text(g_message);
    const std::string payload = wide_to_utf8(input);
    const smipc_result_t ret = send_req_shm(payload);
    if (ret == SMIPC_OK) {
        append_log(L"send ok.");
        drain_resp_messages(4000u);
    } else {
        std::wstringstream ss;
        ss << L"send failed code=" << static_cast<int>(ret);
        append_log(ss.str());
    }
}

void on_receive() {
    if (g_resp == nullptr && !connect_channels()) {
        return;
    }
    drain_resp_messages(2000u);
}

void on_stress() {
    if (g_req == nullptr || g_resp == nullptr) {
        if (!connect_channels()) {
            return;
        }
    }

    constexpr uint32_t kBatch = 8u;
    const int cycles = 1250;
    const std::string payload(64, 'A');
    int ok_cycles = 0;
    auto start = std::chrono::high_resolution_clock::now();
    for (int c = 0; c < cycles; ++c) {
        std::vector<smipc_io_event_t> events(kBatch);
        for (uint32_t b = 0; b < kBatch; ++b) {
            smipc_buffer_ref_t ref = {};
            if (smipc_buffer_write(g_req, payload.data(), static_cast<uint32_t>(payload.size()), &ref) != SMIPC_OK) {
                goto stress_done;
            }
            events[b].event_id = ref.sequence;
            events[b].event_code = kDemoEvtStressBatch;
            events[b].user_tag = b;
            events[b].buffer_ref = ref;
        }
        uint32_t pushed = 0;
        if (smipc_event_push_batch(g_req, events.data(), kBatch, 5000u, &pushed, nullptr) != SMIPC_OK || pushed != kBatch) {
            break;
        }
        smipc_set_working_flag(g_req, 1);

        for (uint32_t b = 0; b < kBatch; ++b) {
            smipc_io_event_t rev = {};
            if (smipc_event_pop(g_resp, &rev, 5000u) != SMIPC_OK) {
                smipc_set_working_flag(g_req, 0);
                goto stress_done;
            }
            std::vector<char> recv_buf(4096);
            uint32_t out_size = 0;
            if (smipc_buffer_read(g_resp, &rev.buffer_ref, recv_buf.data(), static_cast<uint32_t>(recv_buf.size()), &out_size) !=
                SMIPC_OK) {
                smipc_set_working_flag(g_req, 0);
                goto stress_done;
            }
        }
        smipc_set_working_flag(g_resp, 0);
        ++ok_cycles;
    }
stress_done:
    auto end = std::chrono::high_resolution_clock::now();
    const double sec = std::chrono::duration<double>(end - start).count();
    const uint64_t msgs = static_cast<uint64_t>(ok_cycles) * kBatch;
    const double qps = sec > 0.0 ? (static_cast<double>(msgs) / sec) : 0.0;
    const double mbps = sec > 0.0 ? ((static_cast<double>(msgs) * payload.size() * 2.0) / (1024.0 * 1024.0) / sec) : 0.0;

    std::wstringstream ss;
    ss << L"stress(batch=8) cycles=" << ok_cycles << L" msgs=" << msgs << L" time=" << sec << L"s qps=" << qps << L" MB/s=" << mbps;
    append_log(ss.str());
}

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
    case WM_CREATE: {
        CreateWindowW(L"STATIC", L"Channel:", WS_CHILD | WS_VISIBLE, 10, 12, 70, 20, hwnd, nullptr, nullptr, nullptr);
        g_channel = CreateWindowW(L"EDIT", L"SMIPC_DEMO", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, 80, 10, 330, 24, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CHANNEL)), nullptr, nullptr);

        CreateWindowW(L"STATIC", L"Message:", WS_CHILD | WS_VISIBLE, 10, 44, 60, 20, hwnd, nullptr, nullptr, nullptr);
        g_message = CreateWindowW(L"EDIT", L"hello", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, 70, 42, 340, 24, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_MESSAGE)), nullptr, nullptr);

        CreateWindowW(L"BUTTON", L"Connect", WS_CHILD | WS_VISIBLE, 10, 74, 85, 26, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CONNECT)), nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Disconnect", WS_CHILD | WS_VISIBLE, 100, 74, 85, 26, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_DISCONNECT)), nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Send", WS_CHILD | WS_VISIBLE, 190, 74, 70, 26, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_SEND)), nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Receive", WS_CHILD | WS_VISIBLE, 265, 74, 80, 26, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_RECEIVE)), nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Stress", WS_CHILD | WS_VISIBLE, 350, 74, 90, 26, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_STRESS)), nullptr, nullptr);

        g_log = CreateWindowW(
            L"EDIT",
            L"",
            WS_CHILD | WS_VISIBLE | WS_BORDER | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY | WS_VSCROLL,
            10,
            108,
            430,
            300,
            hwnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LOG)),
            nullptr,
            nullptr);
        append_log(L"SHM-only demo. Run SMIPC.ServerDemo.exe then Connect / Send.");
        return 0;
    }
    case WM_COMMAND: {
        switch (LOWORD(wparam)) {
        case IDC_CONNECT:
            connect_channels();
            break;
        case IDC_DISCONNECT:
            disconnect_channels();
            append_log(L"disconnected.");
            break;
        case IDC_SEND:
            on_send();
            break;
        case IDC_RECEIVE:
            on_receive();
            break;
        case IDC_STRESS:
            on_stress();
            break;
        default:
            break;
        }
        return 0;
    }
    case WM_DESTROY:
        disconnect_channels();
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show_cmd) {
    const wchar_t* cls_name = L"SMIPCClientWindow";
    WNDCLASSW wc = {};
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = instance;
    wc.lpszClassName = cls_name;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(
        0,
        cls_name,
        L"SMIPC Client UI (SHM)",
        WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        470,
        460,
        nullptr,
        nullptr,
        instance,
        nullptr);

    ShowWindow(hwnd, show_cmd);
    UpdateWindow(hwnd);

    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}
