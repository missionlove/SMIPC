# SMIPC 事件码分配规范模板

本文档用于统一团队在 `smipc_io_event_t.event_code` 上的编码规则，避免跨模块冲突和语义混乱。

## 1. 设计目标

- 让事件码一眼可识别业务域和消息方向。
- 保证请求、响应、错误、系统事件互不重叠。
- 支持长期扩展（多模块、多版本并行）。

---

## 2. 基础约定

- 事件码类型：`uint32_t`（`smipc_event_type_t`）。
- 建议使用十进制码段管理，便于人工阅读和文档维护。
- 所有事件码必须在“事件码清单”登记后才能使用。
- 一个事件码只表达一种语义，不复用。

命名建议（C/C++ 常量）：

- 请求：`EVT_REQ_<模块>_<动作>`
- 响应：`EVT_RESP_<模块>_<动作>`
- 错误：`EVT_ERR_<模块>_<错误名>`
- 系统：`EVT_SYS_<动作>`

示例：

```c
constexpr smipc_event_type_t EVT_REQ_AUTH_LOGIN = 1101;
constexpr smipc_event_type_t EVT_RESP_AUTH_LOGIN = 2101;
constexpr smipc_event_type_t EVT_ERR_AUTH_INVALID_TOKEN = 3101;
constexpr smipc_event_type_t EVT_SYS_HEARTBEAT = 9001;
```

---

## 3. 推荐码段划分（模板）

> 可按项目规模调整，关键是“固定边界 + 明确责任人”。

| 码段 | 类型 | 说明 |
|---|---|---|
| 1000 - 1999 | 请求事件（REQ） | Client -> Server 发起请求 |
| 2000 - 2999 | 响应事件（RESP） | Server -> Client 返回结果 |
| 3000 - 3999 | 业务错误事件（ERR） | 业务失败、校验失败、权限失败 |
| 4000 - 4999 | 通知事件（NOTIFY） | 单向通知、状态变更广播 |
| 9000 - 9999 | 系统事件（SYS） | 心跳、握手、关闭、探活 |

推荐细分：

- 每个业务域占 100 个号位，例如：
  - 1100 - 1199：AUTH
  - 1200 - 1299：ORDER
  - 1300 - 1399：DEVICE

---

## 4. 请求/响应映射规则

为便于排查和代码生成，建议请求与响应按固定偏移映射：

- `RESP_CODE = REQ_CODE + 1000`
- 对应错误建议：`ERR_CODE = REQ_CODE + 2000`

示例：

- `REQ_AUTH_LOGIN = 1101`
- `RESP_AUTH_LOGIN = 2101`
- `ERR_AUTH_LOGIN_INVALID_PWD = 3101`

如果某请求有多个错误原因：

- 基础错误码用于“主错误类”，细节放在 payload（错误子码、文本、字段信息）。
- 避免为每个小错误都单独占用大量事件码。

---

## 5. 与 event_id / user_tag 的协作规范

`event_code` 只定义“消息类型”，不要承载“实例关联信息”。

- `event_id`：用于请求-响应配对（必须回传）。
- `user_tag`：用于批量内序号、分片索引、优先级等短标签。

建议：

- 请求发出时：`event_id = ref.sequence`。
- 响应返回时：`response.event_id = request.event_id`。

---

## 6. 版本与兼容性策略

### 6.1 不兼容变更

以下情况建议分配新事件码，不要复用旧码：

- payload 结构不兼容（字段删改、语义改变）。
- 处理逻辑语义发生变化（同码不同义）。

### 6.2 兼容扩展

以下情况可保持原码：

- payload 新增可选字段。
- 仅新增新的错误子码（放 payload 内）。

### 6.3 废弃流程

- 标记事件码状态为 `DEPRECATED`。
- 至少经过一个发布周期后再删除处理代码。
- 禁止回收旧码给新语义使用。

---

## 7. 事件码登记表（可复制）

> 建议放在仓库内并走代码评审。

| 事件码 | 常量名 | 类型 | 业务域 | 请求对应 | 响应对应 | 负责人 | 状态 | 备注 |
|---|---|---|---|---|---|---|---|---|
| 1101 | EVT_REQ_AUTH_LOGIN | REQ | AUTH | - | 2101 | @owner | ACTIVE | 用户登录 |
| 2101 | EVT_RESP_AUTH_LOGIN | RESP | AUTH | 1101 | - | @owner | ACTIVE | 登录返回 |
| 3101 | EVT_ERR_AUTH_LOGIN | ERR | AUTH | 1101 | 2101 | @owner | ACTIVE | 登录失败 |

状态枚举建议：

- `DRAFT`：草案
- `ACTIVE`：启用
- `DEPRECATED`：废弃中
- `REMOVED`：已移除

---

## 8. 代码落地模板

### 8.1 统一头文件模板

```c
// smipc_event_codes.h
#pragma once

#include <stdint.h>

typedef uint32_t smipc_event_type_t;

// AUTH 1100-1199 (REQ)
constexpr smipc_event_type_t EVT_REQ_AUTH_LOGIN = 1101;
constexpr smipc_event_type_t EVT_REQ_AUTH_LOGOUT = 1102;

// AUTH 2100-2199 (RESP)
constexpr smipc_event_type_t EVT_RESP_AUTH_LOGIN = 2101;
constexpr smipc_event_type_t EVT_RESP_AUTH_LOGOUT = 2102;

// AUTH 3100-3199 (ERR)
constexpr smipc_event_type_t EVT_ERR_AUTH_LOGIN = 3101;

// SYS 9000-9099
constexpr smipc_event_type_t EVT_SYS_HEARTBEAT = 9001;
constexpr smipc_event_type_t EVT_SYS_SHUTDOWN = 9002;
```

### 8.2 分发处理模板

```c
switch (ev.event_code) {
case EVT_REQ_AUTH_LOGIN:
    handle_auth_login(ev);
    break;
case EVT_REQ_AUTH_LOGOUT:
    handle_auth_logout(ev);
    break;
default:
    // 未知事件码：记录日志并按协议返回通用错误
    handle_unknown_event(ev);
    break;
}
```

---

## 9. 评审检查清单（Checklist）

新增/修改事件码时，评审应检查：

- 是否在允许码段内。
- 是否已登记到事件码表。
- 是否满足请求/响应映射规则。
- 是否定义了兼容策略（新增还是新码）。
- 是否补充单元测试或联调用例。
- 是否更新文档与调用方常量。

---

## 10. 建议的团队流程

1. 提需求：说明新增事件语义与 payload。
2. 预分配：由模块 owner 在登记表分配事件码。
3. 实现：提交常量定义 + 处理逻辑 + 测试。
4. 评审：按 checklist 审核。
5. 发布：同步客户端/服务端版本。

> 建议设置规则：禁止在业务代码中直接写字面量事件码，必须引用常量。
