# 架构设计及约束

> **行号锚说明（适用于 docs/knowledge 各篇）**：文中"路径:行号"锚与行为描述基于生成时的基线提交 `6257d235`（2026-11 快照）；PR 合入时实际 base 已演进至 `08895f67`（其间合入 subspawn、CheckSingleThread 改造等），计数类断言（消息 19 类、控制类 17、导出符号 34、declare_args 25）与 CheckSingleThread 行为已按 08895f67 复核更新；其余行号锚随演进可能漂移，精确定位请以就近的**文件路径与符号名**为主。

## 架构设计

### 设计原则

| 原则 | 描述 | 理由 |
|---|---|---|
| 服务端单线程 | 全部消息处理、fork、信号、定时器在 loop_event（复用 init 仓 loopevent）单事件循环内完成；`StartSpawnService` 末尾 `CheckSingleThread(serviceName)` 遍历 `/proc/self/task`，多线程时 LOGF 打印线程清单并上报关键事件（08895f67 起不再 abort；`standard/appspawn_service.c``） | fork 与 uid/权限设置的正确性依赖单线程时序；多线程 fork 竞态难以审计 |
| Hook 引擎承载一切扩展 | 功能以 `.so` 模块自注册（`MODULE_CONSTRUCTOR` + `AddServerStageHook/AddAppSpawnHook/AddProcessMgrHook`），主流程只按 STAGE_* 顺序执行 hook | 5 个变体共享同一主流程，差异全部下沉到模块与编译宏 |
| 多变体单源码 | appspawn/nwebspawn/nativespawn/cjappspawn/hybridspawn 共用同一组 `.c`，仅靠 define（NWEB_SPAWN/NATIVE_SPAWN/CJAPP_SPAWN/HYBRID_SPAWN）区分（`standard/BUILD.gn`）；运行期再经 `-mode` argv 选模板（`g_appSpawnStartArgTemplate`，`standard/appspawn_main.c:31-45`） | 消除五份孵化逻辑漂移；编译期裁剪 + 运行期模板两层复用 |
| lite/standard 双路径分离 | 小型系统走 `lite/`（samgr_lite + JSON 消息、无 hook/沙箱/SPM），标准系统走 `standard/`；是两套代码路径而非 `#ifdef` | 两类系统内核与 IPC 能力差异过大 |
| 模块导出面固定 | 模块可调用的引擎符号由 `modules/module_engine/stub/libappspawn.stub.json`（18 个符号）限定；可执行链接用 `libappspawn_stub_versionscript` | 模块与主程序的 ABI 契约显式化，防隐式依赖 |
| 冷启动加速分三级 | prefork 预留进程（"apppool"）→ cold run（exec 自身）→ 普通路径；解锁挂载分一级（复用 prefork）/二级（fork）/三级（主进程串行） | 应用启动耗时是核心体验指标（SPAWN_DURATION 阈值 200ms 上报） |
| 安全内建 | 连接白名单（ucred）、UID 下限校验（`MIN_VALID_APP_UID=10000`）、seccomp/SELinux/caps 固定顺序、CFI+PAC 编译加固 | appspawn 持 root 且能任意 setuid，是最敏感的进程之一 |

### 逻辑架构

```plantuml
@startuml
skinparam componentStyle rectangle
package "standard/ 服务端" {
  [appspawn_main.c\nmain/CheckPreload/-mode 模板] as main
  [appspawn_service.c\nStartSpawnService/AppSpawnRun/\nOnConnection/OnReceiveRequest/ProcessRecvMsg] as svc
  [appspawn_msgmgr.c\nTLV 解码/分片拼包/校验] as msgmgr
  [appspawn_appmgr.c\nappQueue/diedQueue/孵化上下文] as appmgr
  [appspawn_fd_manager.c\nspawningFdsQueue] as fdmgr
  [appspawn_kickdog.c\n10s 循环定时器] as dog
}
package "modules/ 功能模块（.so）" {
  [module_engine\nappspawn_hook.h + stub json] as engine
  [modulemgr\nHookMgrCreate("appspawn")\n各 *HookExecute] as mmgr
  [common\n子进程属性/QoS/cgroup/pidns/\nencaps/kill_reason/begetctl] as common
  [sandbox（normal 实现）\nappdata-sandbox*.json 挂载/DEC] as sandbox
  [spm\n内核权限重建+引用计数] as spm
  [ace_adapter / nweb_adapter /\nnative_adapter / asan] as adapters
  [sysevent\nHiSysEvent 上报] as syse
}
package "util/" {
  [appspawn_error.h 错误码打包\nappspawn_utils.h CHECK 宏/日志\nappspawn_msg 常量] as util
}
package "interfaces/innerkits" {
  [client\nappspawn_client.c + appspawn_msg.c\n(34 导出符号)] as client
  [dec_util / hnp] as otherkits
}
package "lite/" {
  [lite/main.c + appspawn_service.c\nsamgr_lite JSON] as lite
}
package "common/" {
  [appspawn_server.c\nAppSpawnChild/fork/clone\nAppSpawnContent 结构] as srvcommon
}

appfwk --> client
client --> svc : TLV over socket
main --> svc
svc --> msgmgr
svc --> appmgr
svc --> fdmgr
svc --> dog
msgmgr --> engine : hook 解码后处理
engine <-- mmgr
mmgr <-- common
mmgr <-- sandbox
mmgr <-- spm
mmgr <-- adapters
mmgr <-- syse
svc --> srvcommon : AppSpawnProcessMsg
srvcommon --> adapters : runChildProcessor
svc --> util
lite ..> srvcommon : AppSpawnProcessMsg(共享)
@enduml
```

启动与请求处理链：

| 阶段 | 流程 | 关键代码 |
|---|---|---|
| 进程启动 | `main` → `InitCommonEnv` → `CheckPreload`（保证 `libappspawn_helper.z.so` 在 LD_PRELOAD，否则 execv 重启自身）→ `StartSpawnService(arg,...)` → `AppSpawnRun`（signalfd + `LE_RunLoop`；appspawn/hybridspawn 模式 `sched_setscheduler(SCHED_FIFO,1)`） | `standard/appspawn_main.c:101-165`、`appspawn_service.c:2084-2131/:1952-1976` |
| 服务初始化 | 加载 `lib/appspawn/common` 模块 → ASAN 模块 → `CreateAppSpawnMgr` 单例 → `CreateAppSpawnServer`（`GetControlSocket` + `LE_CreateStreamServer`）→ 按模式加载模块目录（appspawn/nwebspawn/nativespawn/...）→ STAGE_SERVER_PRELOAD → `CheckSingleThread` → 注册 `STAGE_CHILD_PRE_RUN:AppSpawnClearEnv` → 写 `bootevent.appspawn.started` | `appspawn_service.c:1997-2065` |
| 连接与消息 | `OnConnection`（accept + SO_PEERCRED + uid 白名单）→ `OnReceiveRequest`（分片拼包 + `DecodeAppSpawnMsg` + `ProcessRecvMsg` 按 msgType 分发）；fd 经 recvmsg 辅助数据收（≤`APP_MAX_FD_COUNT=16`）；不完整消息 5 秒超时 | `appspawn_service.c:409-616`、`appspawn_msgmgr.c:126-356` |
| 孵化主链 | `ProcessSpawnReqMsg`：`CheckAppSpawnMsg` → `CreateAppSpawningCtx` → STAGE_PARENT_MSG_DECODE（SPM 重建）→ STAGE_PARENT_PRE_FORK（含 debug 沙箱安装）→ `RunAppSpawnProcessMsg`（prefork 或 `NormalSpawnChild`）→ STAGE_PARENT_POST_FORK → `AddChildWatcher`（3s/10s 超时，ASAN 60s） | `appspawn_service.c:1523-1578/:1503-1513` |
| 子进程链 | fork/clone → `AppSpawnChild`：STAGE_CHILD_PRE_COLDBOOT（清环境/token）→（冷启动标志则 cold run）→ STAGE_CHILD_EXECUTE（沙箱+属性）→ STAGE_CHILD_PRE_RELY + `NotifyResToParent` → STAGE_CHILD_POST_RELY → `runChildProcessor` → 失败 `AppSpawnEnvClear`/`ProcessExit(quick_exit)` | `common/appspawn_server.c:86-137` |
| 进程死亡 | signalfd SIGCHLD → `waitpid(-1,WNOHANG)` 循环 → `HandleDiedPid`（原因判定 → `WriteSignalInfoToFd` → STAGE_SERVER_APP_DIED → APP_CLEANUP → 移除记录）；孵化中连续崩溃 5 次（`MAX_CRASH_TIME`）自重启并上报 `APPSPAWN_MAX_FAILURES_EXCEEDED` | `appspawn_service.c:148-254/:1583-1635` |

### 非功能设计

| 场景类别 | 方案设计 |
|---|---|
| 性能（孵化耗时） | prefork 预留 "apppool" 进程（`persist.sys.prefork.enable`，默认 true；需 `bootevent.boot.completed`）；cold run 用已 exec 的专用进程直接执行；fork 耗时 >30ms 告警（`MAX_FORK_TIME`）；hook 前后计时上报 min/max spawn time（MSG_BEGET_SPAWNTIME 可查询） |
| 性能（预加载） | ace_adapter：NAPI（`appspawn_preload.json` ~90 项）/ETS class/系统库 dlopen/prelink dso（`appspawn_prelink_dso_list` 14 个）预载；nweb_adapter：地址空间预留（`ReserveAddressSpace`）、RELRO、ArkWeb 库预载；加载等级受 STAGE_SERVER_PRELOAD 控制 |
| 可靠性 | kickdog 10s 循环定时器（`appspawn_kickdog.c`）；孵化超时（`WAIT_CHILD_RESPONSE_TIMEOUT=3s`/冷启动 10s）dump 栈并 kill；appspawn.cfg `critical [1,4,240]` 由 init 保活；连续 5 次孵化崩溃自重启 |
| 并发 | 服务端单线程（CheckSingleThread 检查，多线程上报关键事件）；客户端库 per-client mutex + 全局实例 mutex；`ReqMsgHandle` 非线程安全（`interfaces/innerkits/include/appspawn.h:30-45` 注释） |
| 安全 | 连接 uid 白名单 + shell 仅开发者模式；`MIN_VALID_APP_UID/GID=10000` 下限校验；uid≠0 时 `PR_SET_KEEPCAPS`+setresgid/setresuid 后精确 capset（`modules/common/appspawn_common.c:534-595/:166-312`）；seccomp filter（`PreLoadSetSeccompFilter`）、SELinux `HapDomainSetcontext`、XPM 代码签名（`/dev/xpm`）、encaps（`/dev/encaps`）；全目标 CFI + `branch_protector_ret="pac_ret"` |
| 资源治理 | pids-cgroup（`/dev/pids`，按 uid 目录组织，`startup.appspawn.graceful_stop.<uid>` 优雅停止）；QoS（`/dev/qos_sched_ctrl`）；SCHED_FIFO(prio=1)+SCHED_RESET_ON_FORK（appspawn/hybridspawn） |
| 可观测 | `APPSPAWN_LOG*`（HiLog，domain `0xD002C11`，强制 `%{public}` 标记）；HiSysEvent 8 个 SPAWN_* 事件 + PROCESS_EXIT（`startup_events.yaml`）；HiTrace（HITRACE_TAG_APP，`appspawn_trace.cpp`）；MSG_DUMP 进程内 dump |

## 架构约束

- **服务端单线程**
  - **what**：`standard/`、`common/`、`modules/` 内不得引入线程；异步需求用 loopevent timer/watcher/async task；`CheckSingleThread` 在初始化完成点检查（多线程即 LOGF+关键事件上报，不再 abort）。
  - **why**：fork 与 setuid 序列在多线程下不可移植且不安全；破坏后孵化竞态无法审计。
- **模块只依赖 stub 声明的引擎符号**
  - **what**：`modules/**` 可执行代码只可调用 `libappspawn.stub.json` 中 18 个符号（AddServerStageHook/AddAppSpawnHook/... ）；新增导出必须同步 stub json 与 `libappspawn_stub_versionscript`。
  - **why**：stub 是模块 ABI 唯一事实源；绕开将导致版本升级时模块加载失败。
- **STAGE_*/HOOK_PRIO_* 是 ABI**
  - **what**：`modules/module_engine/include/appspawn_hook.h` 的阶段枚举与优先级常量不得重排、改名、复用；hook 按 (stage, prio) 升序执行。
  - **why**：模块加载顺序与 hook 次序是外部模块依赖的稳定契约（如 spm 要求 MSG_DECODE 在 HIGHEST）。
- **5 变体共享源码正确性**
  - **what**：修改共享 `.c` 必须在 5 个编译 define 下保持正确，除非文件是变体专属；`-mode` argv 契约（`g_appSpawnStartArgTemplate`）不可破坏。
  - **why**：单点源码、多变体行为，错误会在某一变体上才暴露（如 nwebspawn 的 clone 路径）。
- **沙箱 JSON 即产品挂载面**
  - **what**：根目录 `appdata-sandbox*.json` 安装为 `/etc/sandbox/appdata-sandbox.json`（64 位/asan 附加配置构建期由 `etc/sandbox/appdata_sandbox_fixer.py` 合入）；不得随意增删挂载项。
  - **why**：坏配置直接破坏应用隔离（目录越权/丢挂载），且影响面是全部应用。
- **权限设置顺序固定**
  - **what**：子进程属性链顺序：umask → KeepCaps → XPM → 进程名 → 调度 → **setgroups→setresgid→seccomp→setresuid** → caps → SELinux（`modules/common/appspawn_common.c` `SpawnSetProperties`）。
  - **why**：与 init 的 SetPerms 同理——先 uid 会丢能力、先 caps 会以错误身份装载过滤器。
- **lite 与 standard 不互相引入**
  - **what**：`lite/**` 不依赖 modules/module_engine；`standard/**` 不含 ohos_lite 分支。
  - **why**：两条产品形态独立演进，混编会破坏裁剪构建。
