# appspawn API设计与变更约束

新增或修改本模块API前必读。本页是**API层面的模块铁律**；通用编码约束见 [../knowledge/coding-standards.md](../knowledge/coding-standards.md)，不重复。

> 源码基线：`29e2770c1dc80f67835dde12b4aced065f71e7f0`（基线日期：2026-11-23）。
> 本页规则必须从当前代码/构建配置中核实得出；社区通用规范仅在与本仓实际一致时引用。

## 命名与风格

- 导出符号家族：孵化客户端族 AppSpawnClient*（连接）+ AppSpawnReqMsg*（消息构建）+ SpawnListen*（监听）；模块引擎族 Add*Hook（注册）+ GetAppSpawn*/SetAppSpawn*（消息访问）；HNP族 NativeInstallHnp/NativeUnInstallHnp。新API必须归入对应家族，不得新造前缀。
- 头文件放置：对外承诺声明位于 `interfaces/innerkits` 各子域（client能力在 `interfaces/innerkits/include/appspawn.h`，hnp/dec_util子域独立目录）；模块引擎API在 `modules/module_engine/include/appspawn_hook.h`（AGENTS明确该位置的引擎API即模块开发契约）。
- 协议常量命名：消息扩展字段用 MSG_EXT_NAME_ 前缀宏（`interfaces/innerkits/include/appspawn.h`）；socket名/服务名宏集中在头文件，禁止散落硬编码。
- 导出即登记：appspawn_client新导出符号须同步 `interfaces/innerkits/client/libappspawn_client.versionscript`；模块引擎新符号须同步 `modules/module_engine/stub/libappspawn.stub.json`（漏登=不可链或编译期失败）。

## 错误码

- 错误码以位段宏生成（`util/include/appspawn_error.h`）：DECLARE_APPSPAWN_ERRORCODE(module, submodule, error)——module/submodule/error分位打包；新增错误码必须用宏，禁止裸数字（AGENTS编码约定）。
- HNP子域错误码独立基址（`interfaces/innerkits/hnp/include/hnp_api.h` 的 HNP_API_ERRNO_BASE 0x2000，0x2001~0x2010），新增追加不复用。
- 客户端API错误返回约定：0成功、非0错误（appspawn.h注释风格）；消息构建系列对null/空串/超长输入统一返回错误码而非崩溃。

## 权限与安全

- appspawn是安全关键服务（赋UID/GID、caps、挂沙箱、执行APL/DEC）：SPM/caps/UID-GID赋值链（`modules/spm`）与孵化请求路径的变更属owner评审项（AGENTS红线）。
- 沙箱JSON（`appdata-sandbox*.json`）是应用隔离边界：任何挂载/属主变更需安全评审；src-path-info的uid/gid错误=提权。
- 客户端socket属主root:appspawn 0660（`appspawn.cfg`）；新增客户端消费方需评估appspawn组授权，不得放宽socket权限。
- 消息中的申报值（dac/apl/权限）由服务端SPM链复核——客户端API不做信任假设，服务端校验逻辑不得弱化。
- 敏感信息：日志格式串必须用HiLog隐私标记（%{public}s等，AGENTS编码约定）；devicedebug kill类操作能力按命令面收敛。

## 兼容性与版本

- **孵化协议（最严格约束）**：TLV报文结构与AppSpawnMsgType/AppFlagsIndex/AppDacInfo是appspawn与AbilityManagerService间的跨进程跨版本契约（AGENTS红线：msgmgr/service的IPC事务变更须协议兼容检查）；msgType枚举只追加不删改重排。
- **导出清单**：appspawn_client以versionscript为界（发现既有死条目：AppSpawnReqMsgSetAppRenderCmd/AppSpawnReqMsgSetFlags在清单中但当前源无非测试实现——清理需走兼容评审并确认无外部链接方）。
- **模块ABI**：STAGE_*与HOOK_PRIO_*常量值冻结（模块按值注册，AGENTS红线禁重排改名复用）；stub JSON变更需全模块重编译验证。
- **五二进制共享源码**：`standard/BUILD.gn` 以编译期define（NWEB_SPAWN/NATIVE_SPAWN/CJAPP_SPAWN/HYBRID_SPAWN）产出5个二进制——修改共享代码须在全部define组合下正确（AGENTS不变量）。
- **lite/standard分离**：lite与standard是分离代码路径（非ifdef），API面按 `!defined(ohos_lite)` 条件隔离；lite侧消费方能力差异需在条目注明。
- **HNP包格式**：hnp.json清单与.hnp打包格式变更需与hnpcli（打包侧）和既有存量包兼容。

## syscap与产品适配

- 特性开关集中在 `appspawn.gni` declare_args（appspawn_support_nweb/cj/native/hybrid、appspawn_use_encaps、appspawn_custom_sandbox等18项）；默认值归产品配置管（AGENTS：勿在树内改默认值）。
- HNP安装能力可被产品裁剪（HNP_API_ERRNO_HNP_INSTALL_DISABLED路径）；沙箱新实现由 `modules/sandbox/sandbox.gni` 的 appspawn_sandbox_new 切换normal/modern。
- appspawn无对外C API/NAPI面（d.ts无此部件API），新增应用侧能力须先走跨仓kit评审再回接本仓。

## DFX要求

- 事件定义：`hisysevent.yaml`、`startup_events.yaml`（bundle.json hisysevent_config双声明）；新关键路径事件先登记yaml。
- 日志：APPSPAWN_LOG*宏体系（`util/include/appspawn_utils.h`），格式串带HiLog隐私标记；HNP子域用HNPAPI_LOG族。
- dump：消息与服务状态经AppSpawnDump/DumpAppSpawnMsg（stub清单内），devicedebug/begetctl链路可触达。

## 变更检查清单

### 新增API

- [ ] 声明位置符合"命名与风格"规则；归入既有符号家族与头文件分区
- [ ] 符号已登记对应清单（`interfaces/innerkits/client/libappspawn_client.versionscript` 或 `modules/module_engine/stub/libappspawn.stub.json`）
- [ ] 错误码经 `util/include/appspawn_error.h` 宏或HNP子域宏追加
- [ ] 协议影响评估完成（新TLV字段/msgType需服务端解析与旧版本兼容策略）
- [ ] 模块特有同步点已核对：STAGE_*值冻结、五二进制define组合、bundle.json build.inner_kits、产品特性开关
- [ ] 单测/接口测试已新增（`test/unittest` 对应子目录；客户端API必配 `test/fuzztest` fuzzer）
- [ ] [api-inventory.md](api-inventory.md) 与 [appspawn-Api.md](appspawn-Api.md) 已同步新条目

### 修改API

- [ ] 签名/语义/返回值变化的影响域已核对（消费者视图；协议面5客户端前端）
- [ ] 兼容性评估完成（TLV结构、msgType、STAGE_*、沙箱JSON；AbilityManagerService同步）
- [ ] 错误码/枚举仅追加
- [ ] 五二进制define组合与lite/standard两侧编译验证通过
- [ ] 相关知识条目已更新到新语义（本目录与 [../knowledge/](../knowledge/) 对应文档）

### 删除/废弃API

- [ ] 消费方已确认（全树grep符号+5前端客户端核对）；deprecated标注与替代说明已给出
- [ ] versionscript/stub清单条目与代码删除**同一合入**（发现历史遗留死条目时一并清理）
- [ ] 协议字段删除必须给出旧版本共存策略（跨版本线上契约）
