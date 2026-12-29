# AppSpawn 孵化策略注册表设计

## 1. 文档目的

本文描述 `spawn_policy` 的当前设计，用于按孵化请求选择策略画像，并为后续增加新的孵化模板类型提供稳定的扩展方式。

设计目标包括以下内容。

- 将策略数据与策略选择逻辑分离。
- 保持现有 app 和 daemon-owned 策略的行为一致。
- 让新增策略只需要增加画像、匹配器和注册项。
- 保持零运行时分配、零文件 I/O 和确定性的策略选择。
- 避免引入新的模块 ABI、Hook 阶段或 IPC 字段。

## 2. 适用范围

当前设计覆盖以下文件和调用关系。

| 文件 | 职责 |
| --- | --- |
| `standard/spawn_policy.c` | 定义策略画像、匹配器、规则注册表和解析器 |
| `modules/module_engine/include/spawn_policy.h` | 定义策略数据结构、策略来源枚举和解析接口 |
| `modules/common/appspawn_common.c` | 使用 UID、GID、capability、调度、环境和文件描述符策略 |
| `modules/common/appspawn_adapter.cpp` | 使用 SELinux、seccomp 和环境策略 |
| `modules/ace_adapter/appspawn_servicebin_adapter.cpp` | 使用执行目标策略判断 daemon-bin 请求 |
| `modules/asan/asan_detector.c` | 使用 ASAN 环境开关策略 |

该设计只调整策略解析的组织方式，不改变 Hook 阶段、策略字段语义、消息格式或模块加载流程。

## 3. 当前问题

原实现将策略画像存储在数组中，并在 `ResolvePolicy` 内直接使用条件分支选择数组下标。随着模板类型增加，解析器需要同时了解所有模板类型和所有画像位置，扩展会导致条件链变长，并让策略定义和策略分类产生耦合。

策略消费者还分布在多个模块中。它们通过 `ResolvePolicy` 获取统一画像，因此解析接口需要稳定，策略选择过程也需要保持无副作用。

## 4. 设计方案

设计采用三个部分。

### 4.1 不可变策略画像

每种孵化模板由一个 `const SpawnPolicy` 实例描述。画像只包含策略数据，例如 UID/GID 来源、capability 来源、SELinux 来源、执行目标来源和功能开关。

当前画像包括以下两种。

| 画像 | 识别条件 | 主要语义 |
| --- | --- | --- |
| `app` | 默认画像 | UID/GID、capability、SELinux 和执行入口来自普通应用请求 |
| `daemon-owned` | 消息类型为 `MSG_SPAWN_SERVICE_BIN`，同时设置 `APP_FLAGS_DAEMON_BIN` | 使用固定 UID/GID、sudo capability 和 daemon 执行入口 |

画像不会在解析过程中修改，也不会从配置文件动态加载。这样可以保证孵化路径的策略来源确定，并减少运行时失败点。

### 4.2 匹配器策略

每种模板类型实现一个 `SpawnPolicyMatcher` 函数。匹配器只负责回答请求是否属于该模板，不负责返回画像，也不执行权限设置。

```c
typedef bool (*SpawnPolicyMatcher)(const AppSpawningCtx *ctx);
```

当前匹配器包括以下内容。

- `MatchDaemonPolicy` 检查 daemon-bin 的消息类型和消息标志。
- `MatchDefaultPolicy` 始终命中，作为 app 画像的兜底规则。

匹配器相互独立，后续模板可以使用自己的消息类型、消息标志或扩展属性实现匹配逻辑。

### 4.3 有序规则注册表

每条规则将画像和匹配器组合在一起。

```c
typedef struct {
    const SpawnPolicy *policy;
    SpawnPolicyMatcher matcher;
} SpawnPolicyRule;
```

规则注册表按优先顺序排列，专用模板在前，默认模板在后。解析器遍历注册表，返回首个匹配规则的画像。

```mermaid
flowchart TD
    A[AppSpawningCtx] --> B[ResolvePolicy]
    B --> C{MatchDaemonPolicy}
    C -->|命中| D[daemon-owned 画像]
    C -->|未命中| E{MatchDefaultPolicy}
    E -->|命中| F[app 画像]
    D --> G[策略消费者]
    F --> G
```

该结构属于策略模式和责任链模式的组合。匹配行为由独立策略对象承担，解析器只负责按注册顺序协调匹配过程。

## 5. 解析流程

```mermaid
sequenceDiagram
    participant C as 策略消费者
    participant R as ResolvePolicy
    participant M as 匹配器
    participant P as 策略画像

    C->>R: 传入 AppSpawningCtx
    R->>M: 按注册顺序执行 matcher
    M-->>R: 返回是否命中
    R->>P: 返回命中画像
    P-->>C: 提供策略字段
```

解析过程遵循以下规则。

1. 空上下文或空消息直接走 app 兜底画像。
2. daemon-bin 只有在消息类型和消息标志同时满足时才命中 daemon-owned 画像。
3. 普通应用请求命中默认 app 规则。
4. 注册表异常为空时仍返回 app 画像，保证接口永不返回 `NULL`。
5. 解析过程不分配内存、不读取文件、不修改上下文。

## 6. 扩展方式

新增模板类型时按以下步骤扩展。

1. 在 `spawn_policy.c` 中定义新的不可变 `SpawnPolicy` 画像。
2. 实现一个只负责分类的 `SpawnPolicyMatcher`。
3. 将画像和匹配器加入 `g_policyRules`。
4. 将更具体的规则放在默认规则之前。
5. 在对应模块中复用 `ResolvePolicy`，通过已有字段读取策略结果。
6. 为新模板增加策略选择和权限行为测试。

新增模板不需要修改 `ResolvePolicy` 的遍历逻辑，也不需要新增 Hook 阶段或改变模块加载顺序。

## 7. 兼容性与安全性

### 7.1 行为兼容性

- app 画像的字段值保持原有语义。
- daemon-owned 画像的 UID、GID、capability、SELinux 和执行入口保持原有语义。
- `ResolvePolicy` 的返回类型和调用方式保持不变。
- 现有策略消费者无需修改。
- 现有消息类型和消息标志无需扩展。

### 7.2 安全约束

策略画像仍参与 UID/GID、capability、SELinux、seccomp 和执行目标设置，属于 appspawn 安全关键路径。

- 新匹配器必须只使用已校验的消息字段或扩展属性。
- daemon-owned 规则必须继续保持双重识别条件。
- 新画像不得通过默认规则意外覆盖普通 app 请求。
- 画像字段应保持静态初始化，避免孵化时读取不可信外部配置。
- 任何改变权限字段语义的扩展都需要安全负责人复核。

## 8. 测试设计

### 8.1 单元测试

适用测试组为 `test:unittest`，目标为 `AppSpawn_ut`。重点覆盖以下场景。

- 空上下文返回 app 画像。
- 普通消息返回 app 画像。
- 只有消息类型匹配时仍返回 app 画像。
- 只有 daemon 标志匹配时仍返回 app 画像。
- 消息类型和 daemon 标志同时匹配时返回 daemon-owned 画像。
- 返回画像中的权限来源和功能开关保持预期值。

### 8.2 模块测试

适用测试组为 `test:moduletest`，目标为 `AppSpawnModuleTest`。重点验证 daemon-bin 请求经过实际消息构造和模块链路后仍选择正确画像。

### 8.3 构建验证

完整 OpenHarmony 源码树中应执行以下构建目标。

```text
./build.sh --product-name <product> --build-target appspawn
```

当前 checkout 不包含顶层 `build.sh` 和设备测试环境，因此本文对应实现尚未在本地完成构建和设备测试。

## 9. 后续演进

当策略模板数量持续增加时，可以在规则结构中增加显式优先级字段和规则校验，继续保持匹配器与画像分离。运行时注册接口需要单独进行 ABI、并发和安全评审，当前设计不引入该能力。
