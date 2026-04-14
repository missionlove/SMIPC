#include <windows.h>

#include <stdint.h>

#include <chrono>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "..\SMIPC\smipc_api.h"

namespace {

constexpr uint32_t kDefaultTimeoutMs = 3000u;

struct TestState {
    int passed = 0;
    int failed = 0;
};

void log_line(const std::wstring& line) {
    std::wcout << line << std::endl;
}

std::wstring make_channel_base(const wchar_t* tag) {
    const DWORD pid = GetCurrentProcessId();
    const ULONGLONG ticks = GetTickCount64();
    std::wstringstream ss;
    ss << L"SMIPC_TEST_" << tag << L"_" << pid << L"_" << ticks;
    return ss.str();
}

bool expect_result(smipc_result_t actual, smipc_result_t expected, const wchar_t* title) {
    if (actual == expected) {
        return true;
    }
    std::wstringstream ss;
    ss << L"[ASSERT] " << title << L" expected=" << static_cast<int>(expected)
       << L" actual=" << static_cast<int>(actual);
    log_line(ss.str());
    return false;
}

bool expect_string(const std::string& actual, const std::string& expected, const wchar_t* title) {
    if (actual == expected) {
        return true;
    }
    std::wstringstream ss;
    ss << L"[ASSERT] " << title << L" string mismatch.";
    log_line(ss.str());
    return false;
}

bool connect_with_retry(const std::wstring& name, smipc_handle_t* out_handle, uint32_t retries, uint32_t sleep_ms) {
    for (uint32_t i = 0; i < retries; ++i) {
        const smipc_result_t ret = smipc_client_connect(name.c_str(), out_handle);
        if (ret == SMIPC_OK) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
    }
    return false;
}

std::wstring get_self_path() {
    wchar_t buffer[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return L"";
    }
    return std::wstring(buffer, len);
}

bool run_child_process(const std::wstring& args, DWORD* out_exit_code) {
    const std::wstring exe = get_self_path();
    if (exe.empty()) {
        log_line(L"[ERROR] cannot get executable path.");
        return false;
    }

    std::wstring command = L"\"" + exe + L"\" " + args;
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};

    std::vector<wchar_t> cmdline(command.begin(), command.end());
    cmdline.push_back(L'\0');

    if (!CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        log_line(L"[ERROR] CreateProcessW failed.");
        return false;
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (out_exit_code != nullptr) {
        *out_exit_code = exit_code;
    }
    return true;
}

int run_server_echo(const std::wstring& base) {
    const std::wstring req_name = base + L"_REQ";
    const std::wstring resp_name = base + L"_RESP";
    smipc_handle_t req = nullptr;
    smipc_handle_t resp = nullptr;

    if (!expect_result(smipc_server_create(req_name.c_str(), 32u, 128u, &req), SMIPC_OK, L"server create req")) {
        return 2;
    }
    if (!expect_result(smipc_server_create(resp_name.c_str(), 32u, 128u, &resp), SMIPC_OK, L"server create resp")) {
        smipc_close(req);
        return 3;
    }

    for (int i = 0; i < 64; ++i) {
        char buffer[128] = {};
        uint32_t out_size = 0;
        if (!expect_result(smipc_receive(req, buffer, sizeof(buffer), &out_size, kDefaultTimeoutMs), SMIPC_OK, L"server recv")) {
            smipc_close(resp);
            smipc_close(req);
            return 4;
        }

        const std::string incoming(buffer, buffer + out_size);
        const std::string expected = "PING_" + std::to_string(i);
        if (!expect_string(incoming, expected, L"server recv payload")) {
            smipc_close(resp);
            smipc_close(req);
            return 5;
        }

        const std::string reply = "PONG_" + std::to_string(i);
        if (!expect_result(
                smipc_send(resp, reply.data(), static_cast<uint32_t>(reply.size()), kDefaultTimeoutMs),
                SMIPC_OK,
                L"server send")) {
            smipc_close(resp);
            smipc_close(req);
            return 6;
        }
    }

    smipc_request_shutdown(req);
    smipc_request_shutdown(resp);
    smipc_close(resp);
    smipc_close(req);
    return 0;
}

int run_client_echo(const std::wstring& base) {
    const std::wstring req_name = base + L"_REQ";
    const std::wstring resp_name = base + L"_RESP";
    smipc_handle_t req = nullptr;
    smipc_handle_t resp = nullptr;

    if (!connect_with_retry(req_name, &req, 60u, 50u)) {
        log_line(L"[ERROR] client connect req failed.");
        return 2;
    }
    if (!connect_with_retry(resp_name, &resp, 60u, 50u)) {
        smipc_close(req);
        log_line(L"[ERROR] client connect resp failed.");
        return 3;
    }

    for (int i = 0; i < 64; ++i) {
        const std::string message = "PING_" + std::to_string(i);
        if (!expect_result(
                smipc_send(req, message.data(), static_cast<uint32_t>(message.size()), kDefaultTimeoutMs),
                SMIPC_OK,
                L"client send")) {
            smipc_close(resp);
            smipc_close(req);
            return 4;
        }

        char buffer[128] = {};
        uint32_t out_size = 0;
        if (!expect_result(smipc_receive(resp, buffer, sizeof(buffer), &out_size, kDefaultTimeoutMs), SMIPC_OK, L"client recv")) {
            smipc_close(resp);
            smipc_close(req);
            return 5;
        }

        const std::string incoming(buffer, buffer + out_size);
        const std::string expected = "PONG_" + std::to_string(i);
        if (!expect_string(incoming, expected, L"client recv payload")) {
            smipc_close(resp);
            smipc_close(req);
            return 6;
        }
    }

    smipc_close(resp);
    smipc_close(req);
    return 0;
}

int run_server_buffer_small(const std::wstring& base) {
    const std::wstring data_name = base + L"_DATA";
    const std::wstring ctrl_name = base + L"_CTRL";
    smipc_handle_t data = nullptr;
    smipc_handle_t ctrl = nullptr;

    if (!expect_result(smipc_server_create(data_name.c_str(), 4u, 256u, &data), SMIPC_OK, L"server create data")) {
        return 2;
    }
    if (!expect_result(smipc_server_create(ctrl_name.c_str(), 4u, 64u, &ctrl), SMIPC_OK, L"server create ctrl")) {
        smipc_close(data);
        return 3;
    }

    const std::string payload = "ABCDEFGHIJKLMNOPQRSTUVWXYZ1234567890";
    if (!expect_result(smipc_send(data, payload.data(), static_cast<uint32_t>(payload.size()), kDefaultTimeoutMs), SMIPC_OK, L"server send data")) {
        smipc_close(ctrl);
        smipc_close(data);
        return 4;
    }

    char ack_buffer[64] = {};
    uint32_t ack_size = 0;
    if (!expect_result(smipc_receive(ctrl, ack_buffer, sizeof(ack_buffer), &ack_size, kDefaultTimeoutMs), SMIPC_OK, L"server recv ack")) {
        smipc_close(ctrl);
        smipc_close(data);
        return 5;
    }

    const std::string ack(ack_buffer, ack_buffer + ack_size);
    if (!expect_string(ack, "DONE", L"server ack payload")) {
        smipc_close(ctrl);
        smipc_close(data);
        return 6;
    }

    smipc_close(ctrl);
    smipc_close(data);
    return 0;
}

int run_client_buffer_small(const std::wstring& base) {
    const std::wstring data_name = base + L"_DATA";
    const std::wstring ctrl_name = base + L"_CTRL";
    smipc_handle_t data = nullptr;
    smipc_handle_t ctrl = nullptr;

    if (!connect_with_retry(data_name, &data, 60u, 50u)) {
        return 2;
    }
    if (!connect_with_retry(ctrl_name, &ctrl, 60u, 50u)) {
        smipc_close(data);
        return 3;
    }

    char tiny_buffer[8] = {};
    uint32_t needed = 0;
    if (!expect_result(
            smipc_receive(data, tiny_buffer, sizeof(tiny_buffer), &needed, kDefaultTimeoutMs),
            SMIPC_BUFFER_TOO_SMALL,
            L"client small buffer")) {
        smipc_close(ctrl);
        smipc_close(data);
        return 4;
    }
    if (needed <= sizeof(tiny_buffer)) {
        log_line(L"[ASSERT] expected needed size > small buffer.");
        smipc_close(ctrl);
        smipc_close(data);
        return 5;
    }

    std::vector<char> real_buffer(needed);
    uint32_t out_size = 0;
    if (!expect_result(
            smipc_receive(data, real_buffer.data(), static_cast<uint32_t>(real_buffer.size()), &out_size, kDefaultTimeoutMs),
            SMIPC_OK,
            L"client receive large buffer")) {
        smipc_close(ctrl);
        smipc_close(data);
        return 6;
    }

    const std::string message(real_buffer.begin(), real_buffer.begin() + out_size);
    if (!expect_string(message, "ABCDEFGHIJKLMNOPQRSTUVWXYZ1234567890", L"client data payload")) {
        smipc_close(ctrl);
        smipc_close(data);
        return 7;
    }

    const std::string done = "DONE";
    if (!expect_result(smipc_send(ctrl, done.data(), static_cast<uint32_t>(done.size()), kDefaultTimeoutMs), SMIPC_OK, L"client send done")) {
        smipc_close(ctrl);
        smipc_close(data);
        return 8;
    }

    smipc_close(ctrl);
    smipc_close(data);
    return 0;
}

int run_server_shutdown(const std::wstring& base) {
    smipc_handle_t handle = nullptr;
    if (!expect_result(smipc_server_create(base.c_str(), 4u, 64u, &handle), SMIPC_OK, L"server create shutdown")) {
        return 2;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    if (!expect_result(smipc_request_shutdown(handle), SMIPC_OK, L"server request shutdown")) {
        smipc_close(handle);
        return 3;
    }

    smipc_close(handle);
    return 0;
}

int run_client_shutdown(const std::wstring& base) {
    smipc_handle_t handle = nullptr;
    if (!connect_with_retry(base, &handle, 60u, 50u)) {
        return 2;
    }

    char buffer[64] = {};
    uint32_t out_size = 0;
    const smipc_result_t result = smipc_receive(handle, buffer, sizeof(buffer), &out_size, 5000u);
    if (result != SMIPC_CLOSED) {
        smipc_close(handle);
        return 3;
    }

    smipc_close(handle);
    return 0;
}

bool run_pair_case(const std::wstring& scenario, TestState* state) {
    const std::wstring channel = make_channel_base(scenario.c_str());
    const std::wstring server_args = L"--role server --scenario " + scenario + L" --channel " + channel;
    const std::wstring client_args = L"--role client --scenario " + scenario + L" --channel " + channel;

    DWORD server_exit = 1;
    DWORD client_exit = 1;

    HANDLE server_process = nullptr;
    {
        const std::wstring exe = get_self_path();
        std::wstring command = L"\"" + exe + L"\" " + server_args;
        STARTUPINFOW si = {};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi = {};
        std::vector<wchar_t> cmdline(command.begin(), command.end());
        cmdline.push_back(L'\0');

        if (!CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            log_line(L"[ERROR] start server process failed.");
            state->failed += 1;
            return false;
        }

        server_process = pi.hProcess;
        CloseHandle(pi.hThread);
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    if (!run_child_process(client_args, &client_exit)) {
        TerminateProcess(server_process, 2);
        CloseHandle(server_process);
        state->failed += 1;
        return false;
    }

    WaitForSingleObject(server_process, INFINITE);
    GetExitCodeProcess(server_process, &server_exit);
    CloseHandle(server_process);

    if (server_exit == 0 && client_exit == 0) {
        state->passed += 1;
        std::wstringstream ss;
        ss << L"[PASS] scenario " << scenario;
        log_line(ss.str());
        return true;
    }

    std::wstringstream ss;
    ss << L"[FAIL] scenario " << scenario << L" server_exit=" << server_exit << L" client_exit=" << client_exit;
    log_line(ss.str());
    state->failed += 1;
    return false;
}

bool run_local_api_case(TestState* state) {
    smipc_handle_t client = nullptr;
    const std::wstring not_found_name = make_channel_base(L"NOT_FOUND");
    if (!expect_result(smipc_client_connect(not_found_name.c_str(), &client), SMIPC_NOT_FOUND, L"connect not found")) {
        state->failed += 1;
        return false;
    }

    smipc_handle_t server = nullptr;
    const std::wstring local_name = make_channel_base(L"LOCAL_TIMEOUT_CASE");
    if (!expect_result(smipc_server_create(local_name.c_str(), 1u, 16u, &server), SMIPC_OK, L"create timeout case")) {
        state->failed += 1;
        return false;
    }

    uint32_t out_size = 0;
    char recv_buffer[16] = {};
    if (!expect_result(smipc_receive(server, recv_buffer, sizeof(recv_buffer), &out_size, 50u), SMIPC_TIMEOUT, L"recv timeout")) {
        smipc_request_shutdown(server);
        smipc_close(server);
        state->failed += 1;
        return false;
    }

    const std::string one = "A";
    const std::string two = "B";
    if (!expect_result(smipc_send(server, one.data(), static_cast<uint32_t>(one.size()), 100u), SMIPC_OK, L"send first")) {
        smipc_request_shutdown(server);
        smipc_close(server);
        state->failed += 1;
        return false;
    }
    if (!expect_result(smipc_send(server, two.data(), static_cast<uint32_t>(two.size()), 50u), SMIPC_TIMEOUT, L"send full timeout")) {
        smipc_request_shutdown(server);
        smipc_close(server);
        state->failed += 1;
        return false;
    }

    smipc_request_shutdown(server);
    smipc_close(server);
    state->passed += 1;
    log_line(L"[PASS] local api edge case");
    return true;
}

int run_role(const std::wstring& role, const std::wstring& scenario, const std::wstring& channel) {
    if (role == L"server" && scenario == L"echo") {
        return run_server_echo(channel);
    }
    if (role == L"client" && scenario == L"echo") {
        return run_client_echo(channel);
    }
    if (role == L"server" && scenario == L"buffer_small") {
        return run_server_buffer_small(channel);
    }
    if (role == L"client" && scenario == L"buffer_small") {
        return run_client_buffer_small(channel);
    }
    if (role == L"server" && scenario == L"shutdown") {
        return run_server_shutdown(channel);
    }
    if (role == L"client" && scenario == L"shutdown") {
        return run_client_shutdown(channel);
    }
    return 10;
}

} // namespace

int wmain(int argc, wchar_t* argv[]) {
    std::wstring role;
    std::wstring scenario;
    std::wstring channel;

    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--role" && i + 1 < argc) {
            role = argv[++i];
        } else if (arg == L"--scenario" && i + 1 < argc) {
            scenario = argv[++i];
        } else if (arg == L"--channel" && i + 1 < argc) {
            channel = argv[++i];
        }
    }

    if (!role.empty()) {
        return run_role(role, scenario, channel);
    }

    TestState state;
    run_pair_case(L"echo", &state);
    run_pair_case(L"buffer_small", &state);
    run_pair_case(L"shutdown", &state);
    run_local_api_case(&state);

    std::wstringstream ss;
    ss << L"[RESULT] passed=" << state.passed << L" failed=" << state.failed;
    log_line(ss.str());

    return state.failed == 0 ? 0 : 1;
}
