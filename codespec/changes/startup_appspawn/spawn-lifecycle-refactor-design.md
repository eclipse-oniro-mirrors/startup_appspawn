# AppSpawn 孵化生命周期重构设计

## 1. 设计目标

本文描述 appspawn 标准系统孵化链路的重构方案。重构对象覆盖请求准备、父进程 Hook、进程创建、子进程 Hook、冷启动、目标执行、结果通知、进程登记和失败清理。

设计目标包括以下内容。

- 用统一生命周期骨架编排普通 fork、NWeb clone、冷启动和 subspawn 路径。
- 将模式差异收敛到进程创建策略和生命周期配置中。
- 让 Hook 阶段执行、错误收敛和资源清理具有单一入口。
- 保持五种服务模式、prefork、cold run、subspawn 和现有消息协议的行为兼容。
- 保持 UID/GID、capability、SELinux、seccomp、沙箱和 FD 生命周期的原有顺序。

## 2. 现有孵化链路

当前孵化流程分散在 `standard/appspawn_service.c` 和 `common/appspawn_server.c`。

```mermaid
flowchart TD
    A[接收 TLV 消息] --> B[创建 AppSpawningCtx]
    B --> C[STAGE_PARENT_MSG_DECODE]
    C --> D[STAGE_PARENT_PRE_FORK]
    D --> E{进程创建方式}
    E -->|普通模式| F[fork]
    E -->|NWeb| G[clone]
    E -->|prefork| H[复用预创建子进程]
    F --> I[STAGE_CHILD_PRE_COLDBOOT]
    G --> I
    H --> I
    I --> J{APP_COLD_START}
    J -->|成功| K[exec cold binary]
    J -->|失败或关闭| L[STAGE_CHILD_EXECUTE]
    L --> M[STAGE_CHILD_PRE_RELY]
    M --> N[子进程结果通知]
    N --> O[STAGE_CHILD_POST_RELY]
    O --> P[运行目标处理器]
    P --> Q[父进程 watcher]
    Q --> R[登记进程并回复客户端]
```

原流程中存在以下结构性问题。

- 普通子进程和 cold run 分别编排 Hook，生命周期顺序分散。
- fork、clone 和 fallback 分派由条件分支直接决定。
- 父进程准备阶段的 Hook 执行缺少统一的阶段描述。
- 子进程失败时的通知和环境清理分布在多个分支中。
- 策略画像、进程创建方式和 Hook 生命周期之间缺少明确边界。

## 3. 重构后的分层

重构采用四层结构。

| 层 | 职责 | 主要实现 |
| --- | --- | --- |
| 请求编排层 | 创建上下文，执行父进程准备阶段，发起进程创建 | `standard/appspawn_service.c` |
| 进程创建策略层 | 选择 fork、clone 或默认 fallback | `common/appspawn_server.c` |
| 子进程生命周期层 | 执行清理、cold start、子进程 Hook、结果通知和目标处理器 | `common/appspawn_server.c` |
| 完成与资源层 | watcher、结果读取、进程登记、响应和失败清理 | `standard/appspawn_service.c` |

策略画像只提供权限和功能配置。它由生命周期层的消费者读取，不负责控制 fork、Hook 或 watcher 流程。

## 4. 子进程生命周期执行器

`AppSpawnRunChildLifecycle` 是普通子进程和 cold run 共用的入口。执行器使用不可变阶段表按顺序执行生命周期阶段。

```c
typedef struct {
    bool coldRun;
    bool allowColdStart;
    bool completed;
    bool isAppspawn;
    int replyResult;
} SpawnChildLifecycle;

typedef int (*SpawnChildStageExecutor)(AppSpawnContent *, AppSpawnClient *,
    SpawnChildLifecycle *);
```

阶段顺序如下。

1. 清理子进程环境。
2. 尝试 cold start，成功后结束当前生命周期。
3. 执行 `STAGE_CHILD_EXECUTE`。
4. 执行 `STAGE_CHILD_PRE_RELY`。
5. 发送子进程就绪结果。
6. 执行 `STAGE_CHILD_POST_RELY` 并运行目标处理器。

每个阶段只处理自己的职责。执行器负责统一处理阶段返回值、通知父进程和环境清理。

### 4.1 普通子进程

- 执行环境清理 Hook。
- 允许尝试 cold start。
- 按原顺序执行子进程 Hook。
- NWeb、native、CJ 和 hybrid 模式在目标执行前发送成功结果。
- appspawn 模式保持原有结果通知语义。

### 4.2 cold run

- 跳过环境清理和再次 cold start。
- 复用子进程 Hook、结果通知和目标执行阶段。
- `STAGE_CHILD_PRE_RELY` 失败时保留原有行为，先写入失败结果，再继续 post-rely 和目标处理阶段。

### 4.3 subspawn

subspawn 继续使用专用 `STAGE_CREATE_SUBSPAWN_EXECUTE` 流程。它在公共生命周期入口处被识别，完成结果通知和环境清理后结束。

## 5. 进程创建策略

进程创建通过有序策略表分派。

```c
typedef int (*SpawnProcessCreator)(AppSpawnContent *, AppSpawnClient *, pid_t *);

typedef struct {
    RunMode mode;
    SpawnProcessCreator create;
} SpawnProcessStrategy;
```

当前注册项包括以下内容。

| 模式 | 创建策略 |
| --- | --- |
| `MODE_FOR_NWEB_SPAWN` | 根据 process type 使用 clone namespace |
| 其他 standard spawn 模式 | 普通 fork |

新增进程创建方式时增加策略项即可。`AppSpawnProcessMsg` 只负责校验参数、选择策略和返回 PID。

## 6. 父进程请求准备阶段

父进程准备阶段使用 `SpawnParentStage` 描述 Hook 阶段、执行标志和 trace 名称。

```c
typedef struct {
    AppSpawnHookStage stage;
    uint32_t flags;
    const char *traceName;
} SpawnParentStage;
```

普通 spawn 请求的准备阶段由一个统一执行器完成。

1. `STAGE_PARENT_MSG_DECODE`
2. `STAGE_PARENT_PRE_FORK`

失败策略保持原有语义。消息解码失败直接回复客户端，pre-fork 失败进入 spawn abort 清理。subspawn 两个阶段失败都进入 abort 清理。

## 7. 完整生命周期

```mermaid
sequenceDiagram
    participant Client as Client
    participant Parent as Parent Pipeline
    participant Create as Process Strategy
    participant Child as Child Lifecycle
    participant Watcher as Completion Handler

    Client->>Parent: TLV spawn request
    Parent->>Parent: CreateSpawnRequest
    Parent->>Parent: MSG_DECODE and PRE_FORK hooks
    Parent->>Create: create(content, client, pid)
    Create-->>Parent: child pid
    Parent->>Watcher: register child watcher
    Create->>Child: fork or clone
    Child->>Child: clear environment
    Child->>Child: cold start or child execute hooks
    Child->>Child: pre-reply and post-reply hooks
    Child-->>Parent: result through pipe
    Watcher->>Watcher: read result and register process
    Watcher-->>Client: spawn response
```

## 8. 错误处理和资源所有权

- 子进程阶段失败统一通过 `NotifyResToParent` 写回结果管道。
- 子进程阶段失败后统一执行 `AppSpawnEnvClear`。
- 父进程创建失败、watcher 注册失败和子进程结果失败统一进入 `STAGE_SERVER_SPAWN_ABORT`。
- `AppSpawningCtx` 持有消息、pipe、watcher 和 sandbox 资源，成功登记进程后按现有所有权转移规则处理。
- prefork 的共享内存和 pipe 所有权继续由 prefork 专用逻辑管理。

## 9. 兼容性约束

- 不修改 `STAGE_*` 和 `HOOK_PRIO_*` 的数值及顺序。
- 不改变五种服务模式的入口参数和 socket 名称。
- 不改变消息 TLV、响应格式和结果管道语义。
- 不改变 UID/GID、capability、SELinux、seccomp、沙箱和 FD 设置顺序。
- 不改变 prefork 的复用和失败重建机制。
- lite 路径保持独立，当前重构只覆盖 standard 孵化链路。

## 10. 验证计划

适用测试组为 `test:unittest`，重点目标包括 `AppSpawn_ut` 中的 child、cold run、service 和 common 测试。

适用模块测试目标为 `test:moduletest` 中的 `AppSpawnModuleTest`，用于验证真实消息和模块链路。

需要覆盖以下组合。

- appspawn、nwebspawn、nativespawn、cjappspawn、hybridspawn。
- 普通 fork、NWeb clone、prefork 和 cold run。
- Hook 成功、Hook 失败、目标处理器失败和 watcher 失败。
- subspawn 创建、subspawn 复用和 subspawn 失败清理。
- UID/GID、capability、SELinux、seccomp、沙箱和 FD 结果一致性。

完整构建命令为以下内容。

```text
./build.sh --product-name <product> --build-target appspawn
```

当前 checkout 不包含 OpenHarmony 顶层构建环境和设备，因此本地无法运行完整构建与设备测试。
