# SMIPC API 帮助文档

## 1. 项目简介

`SMIPC` 是一个基于 Windows 共享内存的轻量级进程间通信库。

- 使用命名共享内存 + 互斥量 + 信号量实现跨进程消息传递。
- 支持两种调用方式：
  - 简化模式：`smipc_send` / `smipc_receive`
  - 进阶模式：`smipc_buffer_write/read` + `smipc_event_push/pop`
- 支持批量收发事件，以及可选的 TCP 同步事件通知。

头文件位置：`SMIPC/smipc_api.h`

---

## 2. 核心概念

- **Channel（通道）**：由 `channel_name` 唯一标识的一组 IPC 资源。
- **Buffer（数据区）**：消息负载存储区，容量约为 `queue_capacity * max_message_size`。
- **Event Queue（事件队列）**：传递事件类型、标签、buffer 引用等元数据。
- **working_flag**：应用层自维护的忙闲标志，库不会自动修改。

---

## 3. 基础类型

### 3.1 句柄与超时

- `typedef void* smipc_handle_t;`
- `SMIPC_TIMEOUT_INFINITE = 0xFFFFFFFFu`：无限等待。

### 3.2 事件类型

- `typedef uint32_t smipc_event_type_t;`
- 与 `smipc_io_event_t.event_code` 等价，由业务自行定义。

### 3.3 数据结构

#### `smipc_buffer_ref_t`

- `slot_index`：数据槽位索引。
- `data_size`：数据长度（可为 0）。
- `sequence`：消息序号，用于关联事件与数据。

#### `smipc_io_event_t`

- `event_id`：业务关联 ID。
- `event_code`：事件类型或命令字。
- `user_tag`：业务标签。
- `buffer_ref`：数据引用；若 `data_size == 0`，表示纯事件通知。

---

## 4. 返回码说明（`smipc_result_t`）

- `SMIPC_OK`：成功。
- `SMIPC_INVALID_ARGUMENT`：参数非法。
- `SMIPC_ALREADY_EXISTS`：服务端创建通道时已存在同名资源。
- `SMIPC_NOT_FOUND`：目标通道不存在。
- `SMIPC_TIMEOUT`：等待超时。
- `SMIPC_BUFFER_TOO_SMALL`：接收缓冲区不足。
- `SMIPC_CLOSED`：通道关闭或收到关闭信号。
- `SMIPC_SYSTEM_ERROR`：系统调用失败。

---

## 5. API 参考

### 5.1 生命周期管理

#### `smipc_server_create`

创建服务端通道。

```c
smipc_result_t smipc_server_create(
    const wchar_t* channel_name,
    uint32_t queue_capacity,
    uint32_t max_message_size,
    smipc_handle_t* out_handle);
```

#### `smipc_client_connect`

连接已存在通道。

```c
smipc_result_t smipc_client_connect(
    const wchar_t* channel_name,
    smipc_handle_t* out_handle);
```

#### `smipc_request_shutdown`

通知通道进入关闭状态，并唤醒可能阻塞的等待调用。

```c
smipc_result_t smipc_request_shutdown(smipc_handle_t handle);
```

#### `smipc_close`

关闭句柄并释放本进程侧资源。

```c
void smipc_close(smipc_handle_t handle);
```

### 5.2 简化消息 API

#### `smipc_send`

一次完成写入数据 + 推送默认事件。

```c
smipc_result_t smipc_send(
    smipc_handle_t handle,
    const void* data,
    uint32_t size,
    uint32_t timeout_ms);
```

#### `smipc_receive`

一次完成弹出事件 + 读取数据。

```c
smipc_result_t smipc_receive(
    smipc_handle_t handle,
    void* buffer,
    uint32_t buffer_size,
    uint32_t* out_size,
    uint32_t timeout_ms);
```

当返回 `SMIPC_BUFFER_TOO_SMALL` 时，`out_size` 会给出需要的长度；使用更大缓冲区再次调用即可读取同一条待处理消息。

### 5.3 进阶 API（事件与数据分离）

#### 数据区接口

```c
smipc_result_t smipc_buffer_write(
    smipc_handle_t handle,
    const void* data,
    uint32_t size,
    smipc_buffer_ref_t* out_ref);

smipc_result_t smipc_buffer_read(
    smipc_handle_t handle,
    const smipc_buffer_ref_t* ref,
    void* buffer,
    uint32_t buffer_size,
    uint32_t* out_size);
```

#### 事件队列接口

```c
smipc_result_t smipc_event_push(
    smipc_handle_t handle,
    const smipc_io_event_t* event,
    uint32_t timeout_ms);

smipc_result_t smipc_event_push_ex(
    smipc_handle_t handle,
    const smipc_io_event_t* event,
    uint32_t timeout_ms,
    int32_t* out_need_sync_notify);

smipc_result_t smipc_event_push_batch(
    smipc_handle_t handle,
    const smipc_io_event_t* events,
    uint32_t event_count,
    uint32_t timeout_ms,
    uint32_t* out_pushed_count,
    int32_t* out_need_sync_notify);

smipc_result_t smipc_event_pop(
    smipc_handle_t handle,
    smipc_io_event_t* out_event,
    uint32_t timeout_ms);

smipc_result_t smipc_event_pop_batch(
    smipc_handle_t handle,
    smipc_io_event_t* out_events,
    uint32_t max_event_count,
    uint32_t timeout_ms,
    uint32_t* out_popped_count);
```

### 5.4 工作状态标记

```c
smipc_result_t smipc_set_working_flag(smipc_handle_t handle, int32_t flag);
smipc_result_t smipc_get_working_flag(smipc_handle_t handle, int32_t* out_flag);
```

常用约定：发送方置 `1`，接收方处理完成后置 `0`。

### 5.5 可选 TCP 同步事件

```c
smipc_result_t smipc_send_sync_event(
    const char* remote_ip,
    uint16_t remote_port,
    const smipc_io_event_t* event);

smipc_result_t smipc_wait_sync_event(
    uint16_t listen_port,
    smipc_io_event_t* out_event,
    uint32_t timeout_ms);
```

用于共享内存之外的跨进程唤醒/通知。

---

## 6. 典型调用时序

### 6.1 简化模式（send/receive）

1. 发送方调用 `smipc_send`。
2. 接收方调用 `smipc_receive`。
3. 若缓冲区不足，按 `out_size` 扩容后再次 `smipc_receive`。

### 6.2 进阶模式（buffer + event）

1. 发送方 `smipc_buffer_write` 得到 `buffer_ref`。
2. 发送方构造事件（`event_code` + `buffer_ref`）。
3. 发送方 `smipc_event_push` / `smipc_event_push_batch`。
4. 发送方 `smipc_set_working_flag(handle, 1)`。
5. 接收方 `smipc_event_pop` / `smipc_event_pop_batch`。
6. 接收方 `smipc_buffer_read`。
7. 接收方处理完成后 `smipc_set_working_flag(handle, 0)`。

---

## 7. 最小示例

```c
// server
smipc_handle_t req = nullptr;
smipc_server_create(L"DEMO_REQ", 256, 4096, &req);

// client
smipc_handle_t cli = nullptr;
smipc_client_connect(L"DEMO_REQ", &cli);

// send
const char* msg = "hello";
smipc_send(cli, msg, 5, 3000);

// recv
char buf[64];
uint32_t out_size = 0;
smipc_result_t r = smipc_receive(req, buf, sizeof(buf), &out_size, 3000);
if (r == SMIPC_OK) {
    // buf[0..out_size)
}

smipc_close(cli);
smipc_close(req);
```

---

## 8. 使用建议

- 推荐请求/响应双通道设计（如 `*_REQ` 与 `*_RESP`）。
- `queue_capacity` 过小会增加发送超时概率，建议按峰值并发评估。
- `max_message_size` 必须覆盖单条最大负载。
- 客户端连接建议增加短间隔重试。
- 退出时建议先 `smipc_request_shutdown`，再 `smipc_close`。
