# appspawn API知识库

面向SDD需求开发的API知识导航，回答四类问题：本模块**提供哪些API**、每个API的**契约与约束**、典型需求场景**如何组合API**、新增/修改API要遵守**什么规范**。模块内部实现机制见兄弟目录 [knowledge/](../knowledge/) ——两者互补：knowledge解释"内部怎么实现"，本目录解释"API怎么用、怎么改"。

> 源码基线：`29e2770c1dc80f67835dde12b4aced065f71e7f0`（基线日期：2026-11-23）。
> 代码路径均相对仓根解析；文档与源码冲突时以源码为准，并应同步更新本目录文档。

## 按问题路由

| 问题 | 先读 |
|---|---|
| 本模块对外有哪些API面？各面的消费者与稳定性？ | [API清单](api-inventory.md) |
| 某个API的签名、语义、错误码、线程与权限约束？ | [API实体知识](appspawn-Api.md) |
| 一类需求场景应组合哪些API？用法骨架是什么？ | [API场景用法](appspawn-Api-Usage.md) |
| 新增/修改API的命名、错误码、兼容性与评审要求？ | [API设计与变更约束](api-conventions.md) |

## 领域速查（本模块特点）

- appspawn 的跨进程契约是**本地socket上的TLV协议**（无IDL/SA、无C API/NAPI面）：消息结构与 AppSpawnMsgType 是与 AbilityManagerService 之间的线上ABI。
- 两份导出真值：客户端 `interfaces/innerkits/client/libappspawn_client.versionscript`；模块引擎 `modules/module_engine/stub/libappspawn.stub.json`（STAGE_* / HOOK_PRIO_* 值为模块ABI，冻结）。
- 一份源码产5个二进制（appspawn/nwebspawn/nativespawn/cjappspawn/hybridspawn），API行为须在全部编译期define组合下成立。

## 与其余知识的关系

| 依赖 | 说明 |
|---|---|
| [docs/knowledge/](../knowledge/) | 六文档代码知识库（术语/架构/实体/机制/编码铁律）；本目录涉及其术语时直接链接，不重复定义 |
| docs/ 模块KB（index/modules） | 另一套按模块组织的生成文档（含hnp_wiki）；机制细节可互为线索 |
| AGENTS.md | 代码修改的路由入口；本目录可作为其"知识路由"的api-knowledge补充章节 |
| bundle.json | build.inner_kits声明appspawn_client/hnpapi/appspawn_dec_util三库；声明与目录不一致时注明差异 |

## 维护规则

- **变更同步**：新增/修改/删除API（头文件、TLV字段、msgType、STAGE_*、配置格式）的代码合入时，同步更新对应条目；[API清单](api-inventory.md)每个大版本后复查一次。
- **基线更新**：整目录重新生成时刷新源码基线与生成日期。
- **禁止编造**：所有条目必须落到真实代码路径；无法定位来源的写"待核实"并说明原因，不得臆测。
