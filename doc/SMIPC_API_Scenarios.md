# SMIPC 业务场景模板

本文档给出可直接落地的业务场景模板，基于 `SMIPC/smipc_api.h` 当前接口设计。

## 1. 请求-响应模板（双通道）

适用场景：典型 RPC、命令执行、同步问答。

通道约定：

- 请求通道：`{base}_REQ`
- 响应通道：`{base}_RESP`

角色约定：

- Client：向 `REQ` 发送，监听 `RESP`
- Server：监听 `REQ`，向 `RESP` 返回

### 1.1 Client 模板（进阶模式）

```c
// connect
smipc_handle_t req = nullptr;
smipc_handle_t resp = nullptr;
smipc_client_connect(L"MYBUS_REQ", &req);
smipc_client_connect(L"MYBUS_RESP", &resp);

// write payload
smipc_buffer_ref_t ref = {};
smipc_buffer_write(req, payload, payload_size, &ref);

// push request event
smipc_io_event_t ev = {};
ev.event_id = ref.sequence;          // 用序号做关联 ID
ev.event_code = 1001;                // 业务命令码
ev.user_tag = 0;
ev.buffer_ref = ref;
smipc_event_push(req, &ev, 3000);
smipc_set_working_flag(req, 1);

// wait response event
smipc_io_event_t rev = {};
smipc_event_pop(resp, &rev, 3000);

uint32_t out_size = 0;
smipc_buffer_read(resp, &rev.buffer_ref, out_buf, out_cap, &out_size);
smipc_set_working_flag(resp, 0);
```

### 1.2 Server 模板（批处理消费）

```c
smipc_io_event_t batch[32] = {};
while (running) {
    uint32_t n = 0;
    smipc_result_t r = smipc_event_pop_batch(req, batch, 32, SMIPC_TIMEOUT_INFINITE, &n);
    if (r == SMIPC_CLOSED) break;
    if (r != SMIPC_OK || n == 0) continue;

    for (uint32_t i = 0; i < n; ++i) {
        if (batch[i].event_code != 1001) continue;

        uint32_t in_size = 0;
        smipc_buffer_read(req, &batch[i].buffer_ref, in_buf, in_cap, &in_size);

        // 业务处理 ...

        smipc_buffer_ref_t out_ref = {};
        smipc_buffer_write(resp, out_payload, out_size, &out_ref);

        smipc_io_event_t out_ev = {};
        out_ev.event_id = batch[i].event_id; // 回传关联 ID
        out_ev.event_code = 2001;            // 响应类型
        out_ev.user_tag = 0;
        out_ev.buffer_ref = out_ref;
        smipc_event_push(resp, &out_ev, 3000);
        smipc_set_working_flag(resp, 1);
    }

    smipc_set_working_flag(req, 0);
}
```

实现建议：

- `event_id` 始终作为请求与响应的关联键。
- 统一分配 `event_code`（请求/响应分开编号）。
- 推荐批量 pop + 单条处理，平衡吞吐和延迟。

---

## 2. 批量消息模板（高吞吐）

适用场景：日志、指标、遥测、批命令。

### 2.1 发送端模板

```c
std::vector<smipc_io_event_t> events(batch_size);
for (uint32_t i = 0; i < batch_size; ++i) {
    smipc_buffer_ref_t ref = {};
    smipc_buffer_write(ch, payloads[i].data, payloads[i].size, &ref);

    events[i].event_id = ref.sequence;
    events[i].event_code = 3001;   // 批量数据类型
    events[i].user_tag = i;        // 批内序号
    events[i].buffer_ref = ref;
}

uint32_t pushed = 0;
int32_t need_sync = 0;
smipc_result_t r = smipc_event_push_batch(ch, events.data(), batch_size, 3000, &pushed, &need_sync);
if (r == SMIPC_OK && pushed > 0) {
    smipc_set_working_flag(ch, 1);
}
```

注意点：

- `out_pushed_count < batch_size` 代表本批仅部分成功，需要上层重试剩余部分。
- `timeout_ms` 只影响首条入队等待，后续是快速尝试。

### 2.2 接收端模板

```c
smipc_io_event_t events[64] = {};
for (;;) {
    uint32_t n = 0;
    smipc_result_t r = smipc_event_pop_batch(ch, events, 64, 1000, &n);
    if (r == SMIPC_CLOSED) break;
    if (r != SMIPC_OK || n == 0) continue;

    for (uint32_t i = 0; i < n; ++i) {
        uint32_t out_size = 0;
        smipc_buffer_read(ch, &events[i].buffer_ref, recv_buf, recv_cap, &out_size);
        // 处理 payload...
    }

    smipc_set_working_flag(ch, 0);
}
```

容量建议：

- `queue_capacity` 至少 >= 单批事件数。
- 估算公式（经验值）：`queue_capacity >= 峰值QPS * 处理RT秒 * 安全系数(1.2~2.0)`。

---

## 3. 关闭流程模板（优雅停机）

适用场景：服务退出、热更新前切流、进程重启。

### 3.1 发起方（通常服务端）

```c
// 1) 请求关闭，唤醒阻塞中的收发
smipc_request_shutdown(req_handle);
smipc_request_shutdown(resp_handle);

// 2) 关闭本端句柄
smipc_close(resp_handle);
smipc_close(req_handle);
```

### 3.2 被动方（通常客户端）

```c
uint32_t out_size = 0;
smipc_result_t r = smipc_receive(ch, buf, cap, &out_size, 5000);
if (r == SMIPC_CLOSED) {
    // 进入重连或退出流程
    smipc_close(ch);
}
```

停机建议：

- 先停上游写入，再 `request_shutdown`，避免尾包处理混乱。
- 将 `SMIPC_CLOSED` 视为正常控制流，不应记为异常错误。
- 所有阻塞 API 都应显式处理 `SMIPC_TIMEOUT` 与 `SMIPC_CLOSED`。

---

## 4. 失败恢复模板

### 4.1 连接重试

```c
bool connect_retry(const wchar_t* name, smipc_handle_t* out) {
    for (int i = 0; i < 40; ++i) {
        if (smipc_client_connect(name, out) == SMIPC_OK) return true;
        Sleep(50);
    }
    return false;
}
```

### 4.2 缓冲区不足重读

```c
uint32_t need = 0;
smipc_result_t r = smipc_receive(ch, small_buf, small_cap, &need, 1000);
if (r == SMIPC_BUFFER_TOO_SMALL) {
    std::vector<char> large(need);
    r = smipc_receive(ch, large.data(), (uint32_t)large.size(), &need, 1000);
}
```

---

## 5. 场景选型建议

- **简单消息收发优先**：先用 `smipc_send/smipc_receive`，减少接入复杂度。
- **需要多事件类型/批量吞吐**：使用 `buffer + event` 进阶模式。
- **跨进程额外唤醒**：在共享内存事件外叠加 `smipc_send_sync_event/smipc_wait_sync_event`。
- **请求响应**：固定双通道 + `event_id` 关联，最稳定。
