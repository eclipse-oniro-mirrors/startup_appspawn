/*
 * Copyright (c) 2026 Huawei Device Co., Ltd.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unistd.h>

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "appspawn_modulemgr.h"
#include "appspawn_server.h"
#include "appspawn_manager.h"
#include "appspawn.h"
#include "parameter.h"

#include "dfx_preload_stub.h"
#include "dfx_preload_test_helper.h"

APPSPAWN_STATIC int SetDfxPreloadSpawningFlag(AppSpawnMgr *content, AppSpawningCtx *property);
APPSPAWN_STATIC int SetDfxPreloadEnableEnv(AppSpawnMgr *content, AppSpawningCtx *property);

using namespace testing;
using namespace testing::ext;
using namespace OHOS;

namespace OHOS {
static const char *DFX_ROOT_PRELOAD_PARAM = "startup.appspawn.dfx.root.preload";

class AppSpawnDfxPreloadTest : public testing::Test {
public:
    static void SetUpTestCase() {}
    static void TearDownTestCase() {}
    /* 每个用例共用：appspawn上下文 + 客户端连接；失败时TearDown兜底清理 */
    void SetUp()
    {
        /* 起点复位：env / 系统参数 / so列表桩，断言不依赖进程继承与系统默认值 */
        unsetenv("LD_PRELOAD");
        SetParameter(DFX_ROOT_PRELOAD_PARAM, "false");
        SetDfxPreloadSoListStub(nullptr);
        const TestInfo *info = UnitTest::GetInstance()->current_test_info();
        GTEST_LOG_(INFO) << info->test_suite_name() << "." << info->name() << " start";
        APPSPAWN_LOGI("%{public}s.%{public}s start", info->test_suite_name(), info->name());
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        ASSERT_NE(mgr, nullptr);
        ASSERT_EQ(AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle), 0);
    }
    void TearDown()
    {
        DeleteAppSpawningCtx(property);
        AppSpawnClientDestroy(clientHandle);
        DeleteAppSpawnMgr(mgr);
        /* 复位用例内可能修改的全局状态（含断言失败路径） */
        SetNoShareFsEnable(false);
        SetParameter(DFX_ROOT_PRELOAD_PARAM, "false");
        unsetenv("LD_PRELOAD");
        SetDfxPreloadSoListStub(nullptr);
        const TestInfo *info = UnitTest::GetInstance()->current_test_info();
        GTEST_LOG_(INFO) << info->test_suite_name() << "." << info->name() << " end";
        APPSPAWN_LOGI("%{public}s.%{public}s end", info->test_suite_name(), info->name());
    }

protected:
    AppSpawnMgr *mgr = nullptr;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawningCtx *property = nullptr;
};

static AppSpawningCtx *DfxPreloadCreateProperty(AppSpawnClientHandle &clientHandle, uint32_t appMsgFlags)
{
    DfxPreloadTestHelper dfxPreloadTestHelper;
    AppSpawnReqMsgHandle reqHandle = dfxPreloadTestHelper.DfxPreloadTestCreateMsg(clientHandle, MSG_APP_SPAWN);
    APPSPAWN_CHECK(reqHandle != INVALID_REQ_HANDLE, return nullptr,
        "Failed to create msg type %{public}d", MSG_APP_SPAWN);
    if (appMsgFlags != 0) {
        AppSpawnReqMsgSetAppFlag(reqHandle, static_cast<AppFlagsIndex>(appMsgFlags));
    }
    AppSpawningCtx *property = dfxPreloadTestHelper.DfxPreloadTestGetAppProperty(clientHandle, reqHandle);
    APPSPAWN_CHECK(property != nullptr, return nullptr, "Failed to get app property");
    return property;
}

static AppSpawningCtx *DfxPreloadCreateNoBundleProperty(AppSpawnClientHandle &clientHandle)
{
    DfxPreloadTestHelper dfxPreloadTestHelper;
    /* IMAGE 类型不触发 helper 的 bundle TLV 塞入（DfxPreloadTestCreateMsg 守卫仅对
       APP_SPAWN/NATIVE 进入 do 块调用 AppSpawnReqMsgSetBundleInfo），构造出真正
       无 bundle TLV 的合法消息 */
    AppSpawnReqMsgHandle reqHandle =
        dfxPreloadTestHelper.DfxPreloadTestCreateMsg(clientHandle, MSG_SPAWN_IMAGE_PROCESS);
    APPSPAWN_CHECK(reqHandle != INVALID_REQ_HANDLE, return nullptr, "Failed to create image msg");
    AppSpawningCtx *property = dfxPreloadTestHelper.DfxPreloadTestGetAppProperty(clientHandle, reqHandle);
    APPSPAWN_CHECK(property != nullptr && property->message != nullptr, return nullptr, "Failed to get app property");
    /* 消息未携带bundle TLV，改回应用类型后即构造出GetBundleName为空的场景 */
    property->message->msgHeader.msgType = MSG_APP_SPAWN;
    return property;
}

/**
 * @brief 携带APP_FLAGS_DEBUG_SIGN标记的debug应用测试SetDfxPreloadSpawningFlag
 * @tc.desc: DEBUG_SIGN路径依赖developermode/hiprofiler设备参数，仅校验返回值
 *
 */
HWTEST_F(AppSpawnDfxPreloadTest, SetDfxPreloadSpawningFlag_01, TestSize.Level0)
{
    property = DfxPreloadCreateProperty(clientHandle, APP_FLAGS_DEBUG_SIGN);
    ASSERT_NE(property, nullptr);
    EXPECT_NE(CheckAppMsgFlagsSet(property, APP_FLAGS_DEBUG_SIGN), 0);
    EXPECT_EQ(SetDfxPreloadSpawningFlag(mgr, property), 0);
}

/**
 * @brief 已标记APP_COLD_START的asan应用测试SetDfxPreloadSpawningFlag
 * @tc.desc: 冷启动名额已被占用时父阶段避让，不置APP_DFX_PRELOAD
 *
 */
HWTEST_F(AppSpawnDfxPreloadTest, SetDfxPreloadSpawningFlag_02, TestSize.Level0)
{
    property = DfxPreloadCreateProperty(clientHandle, APP_FLAGS_ASANENABLED);
    ASSERT_NE(property, nullptr);
    EXPECT_NE(CheckAppMsgFlagsSet(property, APP_FLAGS_ASANENABLED), 0);
    property->client.flags |= APP_COLD_START;

    EXPECT_EQ(SetDfxPreloadSpawningFlag(mgr, property), 0);
    EXPECT_EQ((property->client.flags & APP_DFX_PRELOAD), 0);
    EXPECT_NE((property->client.flags & APP_COLD_START), 0);
}

/**
 * @brief 未携带APP_FLAGS_DEBUG_SIGN标记的非debug应用测试SetDfxPreloadSpawningFlag
 * @tc.desc: 非debug应用且配置项关闭时不置APP_DFX_PRELOAD
 *
 */
HWTEST_F(AppSpawnDfxPreloadTest, SetDfxPreloadSpawningFlag_03, TestSize.Level0)
{
    SetParameter(DFX_ROOT_PRELOAD_PARAM, "false");
    property = DfxPreloadCreateProperty(clientHandle, 0);
    ASSERT_NE(property, nullptr);
    EXPECT_EQ(CheckAppMsgFlagsSet(property, APP_FLAGS_DEBUG_SIGN), 0);

    EXPECT_EQ(SetDfxPreloadSpawningFlag(mgr, property), 0);
    EXPECT_EQ((property->client.flags & APP_DFX_PRELOAD), 0);
}

/**
 * @brief 测试新增代码：配置项启用时允许dfx冷启动
 * @tc.desc: 当startup.appspawn.dfx.root.preload设置为true时，非debug应用也允许dfx冷启动
 *
 */
HWTEST_F(AppSpawnDfxPreloadTest, SetDfxPreloadSpawningFlag_04, TestSize.Level0)
{
    SetParameter(DFX_ROOT_PRELOAD_PARAM, "true");
    property = DfxPreloadCreateProperty(clientHandle, 0);
    ASSERT_NE(property, nullptr);
    EXPECT_EQ((property->client.flags & APP_COLD_START), 0);

    EXPECT_EQ(SetDfxPreloadSpawningFlag(mgr, property), 0);
    EXPECT_NE((property->client.flags & APP_COLD_START), 0);
    EXPECT_NE((property->client.flags & APP_DFX_PRELOAD), 0);
}

/**
 * @brief 测试新增代码：配置项启用时asan冷启动应用不允许dfx冷启动
 * @tc.desc: 当应用已标记APP_COLD_START时，即使配置项为true，也不允许dfx冷启动
 *
 */
HWTEST_F(AppSpawnDfxPreloadTest, SetDfxPreloadSpawningFlag_05, TestSize.Level0)
{
    SetParameter(DFX_ROOT_PRELOAD_PARAM, "true");
    property = DfxPreloadCreateProperty(clientHandle, APP_FLAGS_ASANENABLED);
    ASSERT_NE(property, nullptr);
    property->client.flags |= APP_COLD_START;

    EXPECT_EQ(SetDfxPreloadSpawningFlag(mgr, property), 0);
    EXPECT_EQ((property->client.flags & APP_DFX_PRELOAD), 0);
    EXPECT_NE((property->client.flags & APP_COLD_START), 0);
}

/**
 * @brief 测试新增代码：sanitizer应用不启用dfx冷启动
 * @tc.desc: 普通版本（非ASAN_DETECTOR）下asan的LD_PRELOAD注入与APP_COLD_START置位
 *           发生在子进程hook，父阶段不可见；父阶段必须对ubsan/asan/tsan/hwasan
 *           msg标志避让，否则子进程dfx的setenv会覆盖sanitizer运行库
 *
 */
HWTEST_F(AppSpawnDfxPreloadTest, SetDfxPreloadSpawningFlag_06, TestSize.Level0)
{
    SetParameter(DFX_ROOT_PRELOAD_PARAM, "true");
    const uint32_t sanitizerFlags[] = {
        APP_FLAGS_UBSAN_ENABLED,
        APP_FLAGS_ASANENABLED,
        APP_FLAGS_TSAN_ENABLED,
        APP_FLAGS_HWASAN_ENABLED,
    };
    for (uint32_t flag : sanitizerFlags) {
        property = DfxPreloadCreateProperty(clientHandle, flag);
        ASSERT_NE(property, nullptr);
        EXPECT_NE(CheckAppMsgFlagsSet(property, flag), 0);

        EXPECT_EQ(SetDfxPreloadSpawningFlag(mgr, property), 0);
        EXPECT_EQ((property->client.flags & APP_DFX_PRELOAD), 0);
        EXPECT_EQ((property->client.flags & APP_COLD_START), 0);
        DeleteAppSpawningCtx(property);
        property = nullptr;
    }
}

/**
 * @brief 测试新增代码：native进程消息不走dfx冷启动
 * @tc.desc: MSG_SPAWN_NATIVE_PROCESS消息在配置项为true时也被守卫拦截，不置任何标志
 *
 */
HWTEST_F(AppSpawnDfxPreloadTest, SetDfxPreloadSpawningFlag_07, TestSize.Level0)
{
    SetParameter(DFX_ROOT_PRELOAD_PARAM, "true");
    DfxPreloadTestHelper dfxPreloadTestHelper;
    AppSpawnReqMsgHandle reqHandle =
        dfxPreloadTestHelper.DfxPreloadTestCreateMsg(clientHandle, MSG_SPAWN_NATIVE_PROCESS);
    ASSERT_NE(reqHandle, INVALID_REQ_HANDLE);
    property = dfxPreloadTestHelper.DfxPreloadTestGetAppProperty(clientHandle, reqHandle);
    ASSERT_NE(property, nullptr);
    EXPECT_EQ(GetAppSpawnMsgType(property), MSG_SPAWN_NATIVE_PROCESS);

    EXPECT_EQ(SetDfxPreloadSpawningFlag(mgr, property), 0);
    EXPECT_EQ((property->client.flags & APP_DFX_PRELOAD), 0);
    EXPECT_EQ((property->client.flags & APP_COLD_START), 0);
}

/**
 * @brief 测试新增代码：daemon bin消息不走dfx冷启动
 * @tc.desc: MSG_SPAWN_SERVICE_BIN+APP_FLAGS_DAEMON_BIN消息在配置项为true时也被守卫拦截
 *
 */
HWTEST_F(AppSpawnDfxPreloadTest, SetDfxPreloadSpawningFlag_08, TestSize.Level0)
{
    SetParameter(DFX_ROOT_PRELOAD_PARAM, "true");
    SetNoShareFsEnable(true);
    property = DfxPreloadCreateProperty(clientHandle, APP_FLAGS_DAEMON_BIN);
    ASSERT_NE(property, nullptr);
    EXPECT_NE(CheckAppMsgFlagsSet(property, APP_FLAGS_DAEMON_BIN), 0);
    property->message->msgHeader.msgType = MSG_SPAWN_SERVICE_BIN;

    EXPECT_EQ(SetDfxPreloadSpawningFlag(mgr, property), 0);
    EXPECT_EQ((property->client.flags & APP_DFX_PRELOAD), 0);
    EXPECT_EQ((property->client.flags & APP_COLD_START), 0);
}

/**
 * @brief 测试新增代码：subspawn创建消息不走dfx冷启动
 * @tc.desc: MSG_SUBSPAWN_CREATE消息触发IsSubspawnInstanceCreate守卫，配置项为true时也不置标志
 *
 */
HWTEST_F(AppSpawnDfxPreloadTest, SetDfxPreloadSpawningFlag_09, TestSize.Level0)
{
    SetParameter(DFX_ROOT_PRELOAD_PARAM, "true");
    property = DfxPreloadCreateProperty(clientHandle, 0);
    ASSERT_NE(property, nullptr);
    property->message->msgHeader.msgType = MSG_SUBSPAWN_CREATE;

    EXPECT_EQ(SetDfxPreloadSpawningFlag(mgr, property), 0);
    EXPECT_EQ((property->client.flags & APP_DFX_PRELOAD), 0);
    EXPECT_EQ((property->client.flags & APP_COLD_START), 0);
}

/**
 * @brief 测试新增代码：取不到bundleName时不启用dfx冷启动
 * @tc.desc: 配置项为true但消息无bundle TLV（GetBundleName为空），决策终止且不置标志
 *
 */
HWTEST_F(AppSpawnDfxPreloadTest, SetDfxPreloadSpawningFlag_10, TestSize.Level0)
{
    SetParameter(DFX_ROOT_PRELOAD_PARAM, "true");
    property = DfxPreloadCreateNoBundleProperty(clientHandle);
    ASSERT_NE(property, nullptr);
    EXPECT_EQ(GetAppSpawnMsgType(property), MSG_APP_SPAWN);
    EXPECT_EQ(GetBundleName(property), nullptr);

    EXPECT_EQ(SetDfxPreloadSpawningFlag(mgr, property), 0);
    EXPECT_EQ((property->client.flags & APP_DFX_PRELOAD), 0);
    EXPECT_EQ((property->client.flags & APP_COLD_START), 0);
}

/**
 * @brief 父阶段未判定（无APP_DFX_PRELOAD标记）时子hook不注入
 * @tc.desc: SetDfxPreloadEnableEnv仅处理父阶段判定过的请求，未置标记时直接返回
 *
 */
HWTEST_F(AppSpawnDfxPreloadTest, SetDfxPreloadEnableEnv_01, TestSize.Level0)
{
    property = DfxPreloadCreateProperty(clientHandle, 0);
    ASSERT_NE(property, nullptr);
    EXPECT_EQ((property->client.flags & APP_DFX_PRELOAD), 0);

    EXPECT_EQ(SetDfxPreloadEnableEnv(mgr, property), 0);
    EXPECT_EQ(getenv("LD_PRELOAD"), nullptr);
}

/**
 * @brief 已标记APP_DFX_PRELOAD的子hook测试SetDfxPreloadEnableEnv降级路径
 * @tc.desc: 父阶段已判定（置APP_DFX_PRELOAD/APP_COLD_START标记），子进程取不到
 *           有效so列表时清除双标记回退普通孵化；三种无效形态由桩逐一构造
 *
 */
HWTEST_F(AppSpawnDfxPreloadTest, SetDfxPreloadEnableEnv_02, TestSize.Level0)
{
    property = DfxPreloadCreateProperty(clientHandle, APP_FLAGS_DEBUG_SIGN);
    ASSERT_NE(property, nullptr);

    /* nullptr=连接失败；""=空列表；含".."=路径穿越 */
    const char *invalidLists[] = {
        nullptr,
        "",
        "/data/lib/../lib/evil.so",
    };
    for (const char *soList : invalidLists) {
        property->client.flags |= (APP_COLD_START | APP_DFX_PRELOAD);
        SetDfxPreloadSoListStub(soList);

        EXPECT_EQ(SetDfxPreloadEnableEnv(mgr, property), 0);
        EXPECT_EQ((property->client.flags & APP_DFX_PRELOAD), 0);
        EXPECT_EQ((property->client.flags & APP_COLD_START), 0);
    }
}

/**
 * @brief 测试新增代码：asan wrap流程已注入LD_PRELOAD时子hook不覆盖env
 * @tc.desc: 仅wrap.<bundle>=asan_wrapper配置（无sanitizer msg标志）的asan应用，
 *           其LD_PRELOAD注入发生在子hook 2000优先级，父阶段不可见；dfx子hook
 *           取不到有效so列表（桩默认为不可达）时走统一降级路径：清除APP_COLD_START与APP_DFX_PRELOAD
 *           双标记回退普通孵化，且setenv未执行故不覆盖已有LD_PRELOAD
 *
 */
HWTEST_F(AppSpawnDfxPreloadTest, SetDfxPreloadEnableEnv_03, TestSize.Level0)
{
    setenv("LD_PRELOAD", "/system/lib64/libclang_rt.hwasan.so", 1);
    property = DfxPreloadCreateProperty(clientHandle, APP_FLAGS_DEBUG_SIGN);
    ASSERT_NE(property, nullptr);
    property->client.flags |= (APP_COLD_START | APP_DFX_PRELOAD);

    EXPECT_EQ(SetDfxPreloadEnableEnv(mgr, property), 0);
    EXPECT_EQ((property->client.flags & APP_DFX_PRELOAD), 0);
    EXPECT_EQ((property->client.flags & APP_COLD_START), 0);
    EXPECT_STREQ(getenv("LD_PRELOAD"), "/system/lib64/libclang_rt.hwasan.so");
}

/**
 * @brief 测试新增代码：子hook空参数守卫
 * @tc.desc: content/property为NULL时直接返回0，不访问任何字段
 *
 */
HWTEST_F(AppSpawnDfxPreloadTest, SetDfxPreloadEnableEnv_04, TestSize.Level0)
{
    EXPECT_EQ(SetDfxPreloadEnableEnv(nullptr, nullptr), 0);
}

/**
 * @brief 测试新增代码：daemon bin消息在子hook直接返回
 * @tc.desc: 守卫位于marker门控之前，daemon bin消息（即使已置标记）直接返回，标志与环境不变
 *
 */
HWTEST_F(AppSpawnDfxPreloadTest, SetDfxPreloadEnableEnv_05, TestSize.Level0)
{
    SetNoShareFsEnable(true);
    property = DfxPreloadCreateProperty(clientHandle, APP_FLAGS_DAEMON_BIN);
    ASSERT_NE(property, nullptr);
    property->message->msgHeader.msgType = MSG_SPAWN_SERVICE_BIN;
    property->client.flags |= (APP_COLD_START | APP_DFX_PRELOAD);

    EXPECT_EQ(SetDfxPreloadEnableEnv(mgr, property), 0);
    EXPECT_NE((property->client.flags & APP_DFX_PRELOAD), 0);
    EXPECT_NE((property->client.flags & APP_COLD_START), 0);
    EXPECT_EQ(getenv("LD_PRELOAD"), nullptr);
}

/**
 * @brief 测试新增代码：取不到bundleName时子hook降级
 * @tc.desc: 已置标记但消息无bundle TLV时，与 so 列表无效/setenv 失败的降级
 *           语义对齐：清除双标记回退普通孵化，且不注入
 *
 */
HWTEST_F(AppSpawnDfxPreloadTest, SetDfxPreloadEnableEnv_06, TestSize.Level0)
{
    property = DfxPreloadCreateNoBundleProperty(clientHandle);
    ASSERT_NE(property, nullptr);
    EXPECT_EQ(GetBundleName(property), nullptr);
    property->client.flags |= (APP_COLD_START | APP_DFX_PRELOAD);

    EXPECT_EQ(SetDfxPreloadEnableEnv(mgr, property), 0);
    EXPECT_EQ((property->client.flags & APP_DFX_PRELOAD), 0);
    EXPECT_EQ((property->client.flags & APP_COLD_START), 0);
    EXPECT_EQ(getenv("LD_PRELOAD"), nullptr);
}

/**
 * @brief 已标记APP_DFX_PRELOAD且so列表有效时子hook注入LD_PRELOAD
 * @tc.desc: 桩返回有效so列表（多so以冒号分隔，路径无需真实存在——实现仅做
 *           字符串校验），setenv注入生效且注入内容与列表一致，双标志保留
 *           （与降级路径清双标志形成对照）
 *
 */
HWTEST_F(AppSpawnDfxPreloadTest, SetDfxPreloadEnableEnv_07, TestSize.Level0)
{
    property = DfxPreloadCreateProperty(clientHandle, APP_FLAGS_DEBUG_SIGN);
    ASSERT_NE(property, nullptr);
    property->client.flags |= (APP_COLD_START | APP_DFX_PRELOAD);
    const char *validSoList = "/data/local/tmp/fake_dfx_a.so:/data/local/tmp/fake_dfx_b.so";
    SetDfxPreloadSoListStub(validSoList);

    EXPECT_EQ(SetDfxPreloadEnableEnv(mgr, property), 0);
    EXPECT_NE((property->client.flags & APP_DFX_PRELOAD), 0);
    EXPECT_NE((property->client.flags & APP_COLD_START), 0);
    EXPECT_STREQ(getenv("LD_PRELOAD"), validSoList);
}

}   // namespace OHOS
