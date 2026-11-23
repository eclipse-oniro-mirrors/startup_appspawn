# appspawn API场景用法

面向SDD需求开发的场景知识：**需求场景 → API组合 → 用法骨架 → 约束检查点**。每节回答"要做X需求，用哪些API、怎么组合、坑在哪"。场景选取标准：SDD需求开发中反复出现的调用模式（孵化接入、消息扩展、模块扩展、原生包管理、沙箱配置变更）。

> 源码基线：`29e2770c1dc80f67835dde12b4aced065f71e7f0`（基线日期：2026-11-23）。
> 单API契约见 [API实体知识](appspawn-Api.md)；新增API规范见 [api-conventions.md](api-conventions.md)。

## 场景：系统服务接入孵化服务拉起应用进程

| 子维度 | 内容 |
|---|---|
| 需求描述 | 新系统服务需要请求appspawn孵化一个应用/native进程。SDD设计先确定三件事：目标孵化服务（appspawn/nativespawn/nwebspawn等）、消息类型（AppSpawnMsgType）、应答处理（同步等待pid） |
| 涉及API | [API实体知识](appspawn-Api.md) 孵化客户端与消息协议 → AppSpawnClientInit / AppSpawnReqMsgCreate / Set系列 / AppSpawnClientSendMsg / AppSpawnClientDestroy |
| 用法骨架 | Init→Create（选msgType与进程名）→逐项Set申报信息→SendMsg同步等结果→处理pid→（进程生命周期内复用句柄） |
| 约束检查点 | 服务名取头文件宏（APPSPAWN_SERVER_NAME等）勿硬编码字符串；进程名≤255、bundle名≤255、apl≤31、ownerId≤63；消息构建系列不可多线程并发（单消息）；SendMsg后消息句柄已释放、未发送须Free；默认超时2s（ASAN 10s），长孵化链按2~120s调整；TLV总长≤64KB |
| 常见错误 | SendMsg成功后再次使用消息句柄→已释放→正确做法：每次请求重新Create；多线程共用一个消息构建→内部无锁→正确做法：消息创建-发送在同一线程，客户端句柄可共享；把SendMsg返回0当"进程已exec完成"→应答只保证fork受理与pid分配→完成语义经SpawnListenFdSet管道订阅子进程退出/错误 |

```cpp
AppSpawnClientHandle client = NULL;
AppSpawnClientInit(APPSPAWN_SERVER_NAME, &client); // 或 NATIVESPAWN_SERVER_NAME 等

AppSpawnReqMsgHandle req = NULL;
AppSpawnReqMsgCreate(MSG_APP_SPAWN, "com.example.myapp", &req);
AppSpawnReqMsgSetBundleInfo(req, 0, "com.example.myapp");
AppSpawnReqMsgSetAppDacInfo(req, &dacInfo);        // uid/gid/gidTable/userName
AppSpawnReqMsgSetAppDomainInfo(req, hapFlags, "system_basic");
AppSpawnReqMsgSetAppAccessToken(req, accessTokenIdEx);
AppSpawnClientAddPermission(client, req, "ohos.permission.INTERNET");

AppSpawnResult result = {0};
int ret = AppSpawnClientSendMsg(client, req, &result); // 同步：成功后req已由库释放
if (ret == 0 && result.result == 0) {
    // result.pid 为新进程pid；exec结果异步，异常经监听fd上报
}
AppSpawnClientDestroy(client); // 进程退出前
```

## 场景：为孵化消息附加fd与扩展字段

| 子维度 | 内容 |
|---|---|
| 需求描述 | 孵化时需要向子进程传递fd（如调试通道）或自定义扩展数据（新业务字段）。SDD设计先确定：字段名（既有MSG_EXT_NAME_*优先复用）、值类型（二进制/字符串）、fd所有权（谁关闭） |
| 涉及API | [API实体知识](appspawn-Api.md) 孵化客户端与消息协议 → AppSpawnReqMsgAddExtInfo / AppSpawnReqMsgAddStringInfo / AppSpawnReqMsgAddFd；扩展名宏集（appspawn.h） |
| 用法骨架 | Create消息→AddExtInfo/AddStringInfo（name≤31、值≤32KB）→AddFd（fd名≤20，fd随消息SCM传递）→SendMsg |
| 约束检查点 | name长度≤32（APPSPAWN_TLV_NAME_LEN）、TLV条数≤128；扩展值≤32KB；新扩展字段名需与服务端模块约定（服务端按name取，见stub清单 GetAppSpawnMsgExtInfo）；fd数量≤16（APP_MAX_FD_COUNT）；子进程侧经环境变量 APP_FDENV_PREFIX 取fd |
| 常见错误 | 自造与服务端不认识的字段名→静默忽略→正确做法：先在服务端模块注册消费逻辑（模块引擎）再定义字段名；扩展超32KB→构建失败→正确做法：大数据走文件/共享路径，消息只传引用 |

```cpp
// 二进制扩展（已有约定名）
AppSpawnReqMsgAddExtInfo(req, MSG_EXT_NAME_DATA_GROUP, (uint8_t *)data, dataLen);
// 字符串扩展
AppSpawnReqMsgAddStringInfo(req, MSG_EXT_NAME_ACCOUNT_ID, "100");
// fd传递（子进程经 APPSPAWN_FD_<name> 环境变量取得）
AppSpawnReqMsgAddFd(req, "debugFd", fd);
```

## 场景：编写 appspawn 扩展模块接入孵化阶段

| 子维度 | 内容 |
|---|---|
| 需求描述 | 新特性需要介入孵化管线（如新增安全检查、挂载预处理、属性注入）。SDD设计先确定：介入阶段（STAGE_*）、优先级（HOOK_PRIO_*）、模块类型目录（安装位置）、是否需要新引擎API |
| 涉及API | [API实体知识](appspawn-Api.md) 模块引擎 Hook API → MODULE_CONSTRUCTOR + AddAppSpawnHook / AddServerStageHook / AddProcessMgrHook；消息访问 GetAppSpawnMsgInfo / GetAppSpawnMsgExtInfo / CheckAppSpawnMsgFlag |
| 用法骨架 | 新建ohos_shared_library依赖libappspawn_module_engine→构造期注册hook→按阶段取消息/上下文处理→安装至 lib*/appspawn/<type> 目录 |
| 约束检查点 | 引擎符号必须在 `modules/module_engine/stub/libappspawn.stub.json` 内（编译期校验，AGENTS红线：stub是唯一真值）；STAGE_*/HOOK_PRIO_*值是ABI禁复用重排；服务端hook禁阻塞（单线程）；child阶段hook运行在子进程、错误会触发spawn abort链；新so需在product配置启用 |
| 常见错误 | 模块内调用非stub符号→编译期报错或运行未定义→正确做法：需要新引擎API时同步改stub json并走评审；hook内做同步IO拖慢全链路→孵化时长回归→正确做法：异步化或挪到服务阶段 |

```cpp
// 模块so骨架（参考 modules/ 下既有模块写法）
MODULE_CONSTRUCTOR(void)
{
    AddAppSpawnHook(STAGE_PARENT_PRE_FORK, HOOK_PRIO_COMMON, MyPreForkHook);
    AddServerStageHook(STAGE_SERVER_PRELOAD, HOOK_PRIO_DFX_PRELOAD, MyPreload);
}
static int MyPreForkHook(AppSpawnMgr *content, AppSpawningCtx *property)
{
    if (CheckAppSpawnMsgFlag(property, APP_FLAGS_DEBUGGABLE)) { // 按标志分支
        // 处理...
    }
    return 0; // 非0按阶段语义处理（部分阶段会中断孵化）
}
```

## 场景：应用安装链同步安装/卸载 HNP 原生包

| 子维度 | 内容 |
|---|---|
| 需求描述 | 应用携带HNP原生包，安装/卸载HAP时需同步管理。SDD设计先确定：调用方（bundle framework安装服务）、HNP数据来源（hap路径/abi/独立签名）、是否强制覆盖 |
| 涉及API | [API实体知识](appspawn-Api.md) HNP 原生包管理 → NativeInstallHnp / NativeUnInstallHnp；CLI形态 → hnp install/uninstall（人工/调试） |
| 用法骨架 | 提取HapInfo（包名/hap路径/abi/appIdentifier/独立签名路径）→NativeInstallHnp（含sessionId回执）→按返回码处理 |
| 约束检查点 | 设备须为开发者模式（HNP_API_NOT_IN_DEVELOPER_MODE）；-f强制覆盖旧版本；包名256/hap路径512/abi128/appIdentifier64上限；错误码0x2001~0x2010逐分支处理；产品可裁剪HNP能力（0x2009） |
| 常见错误 | 未传abi导致安装失败（abi必填）；忽略sessionId回执链路→调用方无法对账→正确做法：安装服务侧记录并关联 |

```cpp
HapInfo hapInfo = {0};
// 填充 packageName/hapPath/abi/appIdentifier/independentSignHnpPaths/isSideloadApp
int ret = NativeInstallHnp("100", "/data/service/el1/startup/hnp", &hapInfo, 0, sessionId);
if (ret == HNP_API_NOT_IN_DEVELOPER_MODE) { /* 按产品策略提示 */ }
int ret2 = NativeUnInstallHnp("100", "app_sample");
```

## 场景：调整应用沙箱挂载配置（appdata-sandbox JSON）

| 子维度 | 内容 |
|---|---|
| 需求描述 | 新功能需要应用沙箱内可见新路径/新挂载（如新公共目录、decPath）。SDD设计先确定：目标JSON文件（基础/64/asan/isolated）、挂载级别（common/app专属）、属主uid/gid、是否按需创建 |
| 涉及API | [API实体知识](appspawn-Api.md) 启动与沙箱配置声明格式 → `appdata-sandbox.json` 各节；配套查询 → DEC 配置查询（GetDecPathMap）；变量扩展 → AddVariableReplaceHandler（模块内） |
| 用法骨架 | 编辑对应JSON节（mount-paths/src-path/sandbox-path/src-path-info）→构造沙箱回归用例→验证应用内视图与属主 |
| 约束检查点 | **AGENTS红线：appdata-sandbox*.json变更需owner评审**（应用隔离边界）；src-path-info的uid/gid/mode错误=提权或不可访问；JSON装于 /etc/sandbox 随镜像分发（旧镜像兼容）；decPath变更需与sandbox_manager_service清理链（GetDecPathMap）对齐；新实现开关 `modules/sandbox/sandbox.gni` 的 appspawn_sandbox_new 决定 normal/modern 解析路径 |
| 常见错误 | 只改基础JSON漏改64位变体（appdata-sandbox64.json）→64位设备路径缺失；mount目标写应用可写目录→隔离击穿→正确做法：只读挂载进沙箱、应用数据走应用专属目录 |

```jsonc
// appdata-sandbox.json 追加只读挂载示例（节选结构，勿整段拷贝）
// "mount-paths": [{ "src-path": "/data/service/el1/public/mySvc",
//                   "sandbox-path": "/data/service/el1/public/mySvc" }]
```
