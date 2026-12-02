# 编码铁律

## 并发模型

- **禁止**在服务端代码（`standard/`、`common/`、`modules/`）创建线程或做长阻塞调用，采用 loop_event 任务（timer/watcher/async task，复用 init 仓 loopevent，`LE_*` API）。`StartSpawnService` 会执行 `CheckSingleThread(serviceName)`（`standard/appspawn_service.c`）：遍历 `/proc/self/task`，线程数 >1 时 `APPSPAWN_LOGF` 打印各线程 comm 清单并经 `ReportMultiThreadEvent` 上报关键事件（08895f67 起不再 `abort()`；生成基线 6257d235 上为直接 abort）。依据：fork/setuid 序列在多线程进程内不安全，历史缺陷均源于此。
- **禁止**在客户端并发使用同一 `ReqMsgHandle`（非线程安全，`interfaces/innerkits/include/appspawn.h:30-45` 注释），采用"一线程一个 handle"或外部加锁；客户端库自身的实例表（`g_mutex`）与消息管理器（`AppSpawnReqMsgMgr.mutex`）已线程安全，不要另造锁绕开。

## IPC 与消息

- **禁止**修改 IPC 事务处理逻辑（`standard/appspawn_service.c` / `appspawn_msgmgr.c` / `appspawn_appmgr.c`）时不做协议兼容检查：TLV 布局（`modules/module_engine/include/appspawn_msg.h`，`#pragma pack(4)`）、`APPSPAWN_MSG_MAGIC=0xEF201234`、消息类型枚举（`interfaces/innerkits/include/appspawn.h:115-133`）是跨进程/跨版本线上格式，AbilityManagerService 与本仓可能不同版本混布。
- **禁止**绕过连接白名单或放宽 ucred 校验：`OnConnectionUserCheck` 只放行 uid {0, 3350, 5523, 1090} 与开发者模式 shell(2000)；shell 连接只允许 MSG_DEVICE_DEBUG（`MsgDevicedebugCheck`）。appspawn 以 root 运行，任何白名单扩张都是提权面。
- **禁止**构造消息时不做上限检查：单 TLV 块 ≤`MAX_MSG_BLOCK_LEN=4KB`、整消息 ≤`MAX_MSG_TOTAL_LENGTH=64KB`、扩展信息 ≤`EXTRAINFO_TOTAL_LENGTH_MAX=32KB`、TLV 数 ≤`MAX_TLV_COUNT=128`；`bundleName` 不得含 `\` 或 `/`（`CheckAppSpawnMsg`，`standard/appspawn_msgmgr.c:185-214`）。

## 权限与安全顺序

- **禁止**调整 `SpawnSetProperties`（`modules/common/appspawn_common.c`，STAGE_CHILD_EXECUTE @ HOOK_PRIO_PROPERTY）内的设置顺序：umask → `SetKeepCapabilities`（uid≠0 时 PR_SET_KEEPCAPS）→ `SetXpmConfig` → `SetProcessName` → `SetSchedPriority` → `SetUidGid`（setgroups → setresgid → **SetSeccompFilter** → setresuid）→ `SetAppAgentId` → `SetFileDescriptors`（stdin/out/err 重定向）→ `SetCapabilities` → `SetSelinuxCon`。顺序错误=能力丢失或以错误身份装载过滤器。
- **禁止**放宽 uid/gid 合法性下限：消息携带 uid/gid 必须 ≥`MIN_VALID_APP_UID/GID=10000`（`modules/common/appspawn_common.c:80-81`）；lockstatus 的 userId 限 `100~10736`（`USER_ID_MIN_VALUE/USER_ID_MAX_VALUE`）。跳过校验可孵化出任意 uid 进程。
- **禁止**手改根目录 `appdata-sandbox*.json` 而不做全场景核查：这些文件安装为 `/etc/sandbox` 的应用挂载面（`etc/BUILD.gn`），单条挂载错误会破坏全部应用的目录隔离；修改需枚举多消费方/挂载级别/启动顺序组合并自验证完整功能路径。
- **禁止**新增对 `/dev/dec`、`/dev/xpm`、`/dev/encaps`、`/dev/sysload`、`/dev/qos_sched_ctrl` 的越权使用：ioctl 命令与结构已有固定定义（如 DEC 批量每 ioctl ≤8 条路径、`KERNEL_BATCH_SIZE=8`），扩展需内核侧同步。
- **禁止**在 SPM 相关路径吞掉安全错误：`SpmErrorCode` 中 TOKENID_ATTR_MISMATCH(-3)/INVALID_DATA(-4) 必须中止孵化；引用计数清位规则（`modules/spm/spm.c`）：abort 路径（OnSpawnAbortUpdateRefCount）在递减循环后整体清零 `spmRefAdded`；app-exit 路径（OnAppExitUpdateRefCount）逐位在递减成功后清除——两条路径都防双重释放。

## 模块与 Hook

- **禁止**调用 stub 之外的引擎符号：模块可用面 = `modules/module_engine/stub/libappspawn.stub.json` 的 18 个符号；新增引擎 API 必须先更新 stub json（及 `libappspawn_stub_versionscript`），否则模块加载直接失败。
- **禁止**重排/改名/复用 `STAGE_*` 或 `HOOK_PRIO_*`（`modules/module_engine/include/appspawn_hook.h`）：模块加载顺序与 hook 优先级是模块依赖的 ABI；新能力用新枚举值追加。
- **禁止**在模块内手工调用另一个模块的内部函数：模块间协作只经 hook 链与公共数据（如 `AppSpawnContent` 的 `permissionQueue` 字段、`ExtData`）；跨模块直连会破坏加载顺序假设。
- 新模块必须走 `MODULE_CONSTRUCTOR(void)` 自注册 + `ohos_shared_library` 依赖 `libappspawn_module_engine`，安装到 `lib*/appspawn/<type>`（照抄现有 `modules/*/BUILD.gn`）；禁止把模块逻辑硬编码进 `standard/` 主流程。

## 编码与工程规范

- **禁止**使用裸 libc 内存/格式化函数，采用 `securec.h`（bounds_checking_function）的 `sprintf_s/memcpy_s` 等；全仓约定（C/C++ 混合）。
- **禁止**直接调用 `printf`/`HiLog` 原生接口，采用 `APPSPAWN_LOGI/LOGE/LOGV/LOGW/LOGF` 与 `APPSPAWN_CHECK(cond, recovery, fmt, ...)`（`util/include/appspawn_utils.h`）；格式串必须带 `%{public}s`/`%{public}d` 隐私标记，裸 `%s` 会被 CI 拦截。`APPSPAWN_CHECK` 第二参数是恢复动作，不得留空导致错误后继续执行。
- **禁止**自造裸错误码数字，采用 `DECLARE_APPSPAWN_ERRORCODE(module, submodule, error)` 打包（`util/include/appspawn_error.h`：子系统 39 左移 21 位 + 模块 4bit 左移 16 位 + 子模块 4bit 左移 12 位 + 错误 12bit）；HiSysEvent 错误码用 `ERR_APPSPAWN_BASE`/`ERR_INIT_BASE` 基址枚举。
- **禁止**修改 `appspawn.gni` 中 `declare_args` 的仓内默认值：特性开关（25 个，如 `appspawn_support_prefork`、`appspawn_enable_spm`、`appspawn_custom_sandbox`、`appspawn_support_subspawn`）由产品配置层赋值。
- 新文件必须带 Apache-2.0 版权头（从现有文件拷贝）。

## 测试与验证

- **禁止**只按上报场景验证多消费方共享逻辑：修改 cgroup/namespace/isolation 等共享代码时，必须枚举全部消费方/挂载级别/启动顺序组合，并对修复点之外的完整功能路径自验证（AGENTS 架构不变量）。
- 单测依赖链接桩机制：`test/unittest/app_spawn_standard_test/BUILD.gn` 使用 `-Dprivate=public` 与 `capset=CapsetStub`、`mount=MountStub` 等符号替换；新增需 mock 的系统调用时同步登记，不得在测试目标里直接放行危险调用。
- 测试为设备测试（hdc 推送执行）；本地无设备时明确说明"build/test 未执行"并列出应跑命令，不得编造通过标记。
