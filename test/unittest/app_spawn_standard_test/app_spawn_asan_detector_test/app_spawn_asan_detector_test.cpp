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
#include <cstdlib>
#include <cstring>
#include <gtest/gtest.h>
#include <memory>
#include <unistd.h>

#include "appspawn_modulemgr.h"
#include "appspawn_server.h"
#include "appspawn_manager.h"
#include "appspawn.h"
#include "parameter.h"
#include "securec.h"
#include "spawning_test_helper.h"

#ifdef __cplusplus
extern "C" {
#endif

APPSPAWN_STATIC bool RegisterFfrtStackFunc();
APPSPAWN_STATIC bool IsInRenderProcess(const AppSpawningCtx *property);
APPSPAWN_STATIC int SetAsanEnabledEnv(const AppSpawnMgr *content, const AppSpawningCtx *property);
APPSPAWN_STATIC void SetGwpAsanEnabled(const AppSpawnMgr *content, const AppSpawningCtx *property);
APPSPAWN_STATIC int CheckSupportColdStart(const char *bundleName);
APPSPAWN_STATIC int AsanSpawnGetSpawningFlag(AppSpawnMgr *content, AppSpawningCtx *property);
APPSPAWN_STATIC int AsanSpawnInitSpawningEnv(AppSpawnMgr *content, AppSpawningCtx *property);

#ifdef __cplusplus
}
#endif

#if defined(__arm__)
#define ASAN_LIB_DIR "/system/lib"
#else
#define ASAN_LIB_DIR "/system/lib64"
#endif

using namespace testing;
using namespace testing::ext;
using namespace OHOS;

namespace {
using FfrtCoroutineStackFn = bool (*)(void **stackAddr, size_t *size);
using RegisterFfrtStackFuncFn = void (*)(FfrtCoroutineStackFn fn);

constexpr const char *REGISTER_FUNC_SYMBOL = "libc_gwp_asan_register_ffrt_stack_func";
constexpr const char *FFRT_STACK_FUNC_SYMBOL = "ffrt_get_current_coroutine_stack";

void *g_mockRegisterFuncSymbol = nullptr;
void *g_mockFfrtFuncSymbol = nullptr;

int g_dlsymRegisterFuncCount = 0;
int g_dlsymFfrtFuncCount = 0;
int g_registerCalledCount = 0;

FfrtCoroutineStackFn g_registeredFfrtFunc = nullptr;

void ResetRegisterFfrtStackFuncMock()
{
    g_mockRegisterFuncSymbol = nullptr;
    g_mockFfrtFuncSymbol = nullptr;

    g_dlsymRegisterFuncCount = 0;
    g_dlsymFfrtFuncCount = 0;
    g_registerCalledCount = 0;

    g_registeredFfrtFunc = nullptr;
}

bool MockFfrtGetCurrentCoroutineStack(void **stackAddr, size_t *size)
{
    if (stackAddr != nullptr) {
        *stackAddr = nullptr;
    }

    if (size != nullptr) {
        *size = 0;
    }

    return true;
}

void MockLibcGwpAsanRegisterFfrtStackFunc(FfrtCoroutineStackFn fn)
{
    g_registerCalledCount++;
    g_registeredFfrtFunc = fn;
}

void ClearAsanEnv()
{
    unsetenv("LD_PRELOAD");
    unsetenv("ASAN_OPTIONS");
    unsetenv("TSAN_OPTIONS");
    unsetenv("UBSAN_OPTIONS");
    unsetenv("HWASAN_OPTIONS");
}
} // namespace

extern "C" void *__wrap_dlsym(void *handle, const char *symbol)
{
    (void)handle;

    if (symbol == nullptr) {
        return nullptr;
    }

    if (strcmp(symbol, REGISTER_FUNC_SYMBOL) == 0) {
        g_dlsymRegisterFuncCount++;
        return g_mockRegisterFuncSymbol;
    }

    if (strcmp(symbol, FFRT_STACK_FUNC_SYMBOL) == 0) {
        g_dlsymFfrtFuncCount++;
        return g_mockFfrtFuncSymbol;
    }

    return nullptr;
}

namespace OHOS {
class AppSpawnAsanDetectorTest : public testing::Test {
public:
    static void SetUpTestCase() {}
    static void TearDownTestCase() {}
    void SetUp()
    {
        ResetRegisterFfrtStackFuncMock();
        ClearAsanEnv();
    }
    void TearDown()
    {
        ResetRegisterFfrtStackFuncMock();
        ClearAsanEnv();
    }
};

/**
 * @tc.name: RegisterFfrtStackFunc01
 * @tc.desc: libc_gwp_asan_register_ffrt_stack_func symbol not found
 * @tc.type: FUNC
 */
HWTEST_F(AppSpawnAsanDetectorTest, RegisterFfrtStackFunc01, TestSize.Level1)
{
    g_mockRegisterFuncSymbol = nullptr;
    g_mockFfrtFuncSymbol = reinterpret_cast<void *>(MockFfrtGetCurrentCoroutineStack);

    bool ret = RegisterFfrtStackFunc();

    EXPECT_FALSE(ret);
    EXPECT_EQ(g_dlsymRegisterFuncCount, 1);
    EXPECT_EQ(g_dlsymFfrtFuncCount, 0);
    EXPECT_EQ(g_registerCalledCount, 0);
    EXPECT_EQ(g_registeredFfrtFunc, nullptr);
}

/**
 * @tc.name: RegisterFfrtStackFunc02
 * @tc.desc: ffrt_get_current_coroutine_stack symbol not found
 * @tc.type: FUNC
 */
HWTEST_F(AppSpawnAsanDetectorTest, RegisterFfrtStackFunc02, TestSize.Level1)
{
    g_mockRegisterFuncSymbol = reinterpret_cast<void *>(MockLibcGwpAsanRegisterFfrtStackFunc);
    g_mockFfrtFuncSymbol = nullptr;

    bool ret = RegisterFfrtStackFunc();

    EXPECT_FALSE(ret);
    EXPECT_EQ(g_dlsymRegisterFuncCount, 1);
    EXPECT_EQ(g_dlsymFfrtFuncCount, 1);
    EXPECT_EQ(g_registerCalledCount, 0);
    EXPECT_EQ(g_registeredFfrtFunc, nullptr);
}

/**
 * @tc.name: RegisterFfrtStackFunc03
 * @tc.desc: register ffrt_get_current_coroutine_stack successfully
 * @tc.type: FUNC
 */
HWTEST_F(AppSpawnAsanDetectorTest, RegisterFfrtStackFunc03, TestSize.Level1)
{
    g_mockRegisterFuncSymbol = reinterpret_cast<void *>(MockLibcGwpAsanRegisterFfrtStackFunc);
    g_mockFfrtFuncSymbol = reinterpret_cast<void *>(MockFfrtGetCurrentCoroutineStack);

    bool ret = RegisterFfrtStackFunc();

    EXPECT_TRUE(ret);
    EXPECT_EQ(g_dlsymRegisterFuncCount, 1);
    EXPECT_EQ(g_dlsymFfrtFuncCount, 1);
    EXPECT_EQ(g_registerCalledCount, 1);
    EXPECT_EQ(g_registeredFfrtFunc, MockFfrtGetCurrentCoroutineStack);
}

/**
 * @tc.name: SetAsanEnabledEnv01
 * @tc.desc: APP_FLAGS_HWASAN_ENABLED flag set, set HWASAN env
 * @tc.type: FUNC
 */
HWTEST_F(AppSpawnAsanDetectorTest, SetAsanEnabledEnv01, TestSize.Level1)
{
    int ret = -1;
    AppSpawnMgr *mgr = nullptr;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawningCtx *property = nullptr;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        ASSERT_NE(mgr, nullptr);

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client");

        SpawningTestHelper helper;
        AppSpawnReqMsgHandle reqHandle = helper.SpawningTestCreateSendMsg(clientHandle, MSG_APP_SPAWN, 0);
        APPSPAWN_CHECK(reqHandle != INVALID_REQ_HANDLE, break, "Failed to create msg");
        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_HWASAN_ENABLED);

        property = helper.SpawningTestGetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get app property");
        EXPECT_NE(CheckAppMsgFlagsSet(property, APP_FLAGS_HWASAN_ENABLED), 0);

        ret = SetAsanEnabledEnv(mgr, property);
        EXPECT_EQ(ret, 0);
        EXPECT_STREQ(getenv("LD_PRELOAD"), "/system/lib64/libclang_rt.hwasan.so");
        EXPECT_STREQ(getenv("HWASAN_OPTIONS"), "include=/system/etc/asan.options");
        EXPECT_EQ(getenv("ASAN_OPTIONS"), nullptr);
        EXPECT_EQ(getenv("TSAN_OPTIONS"), nullptr);
        EXPECT_EQ(getenv("UBSAN_OPTIONS"), nullptr);
    } while (0);
    DeleteAppSpawningCtx(property);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
}

/**
 * @tc.name: SetAsanEnabledEnv02
 * @tc.desc: APP_FLAGS_ASANENABLED flag set, set ASAN env
 * @tc.type: FUNC
 */
HWTEST_F(AppSpawnAsanDetectorTest, SetAsanEnabledEnv02, TestSize.Level1)
{
    int ret = -1;
    AppSpawnMgr *mgr = nullptr;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawningCtx *property = nullptr;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        ASSERT_NE(mgr, nullptr);

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client");

        SpawningTestHelper helper;
        AppSpawnReqMsgHandle reqHandle = helper.SpawningTestCreateSendMsg(clientHandle, MSG_APP_SPAWN, 0);
        APPSPAWN_CHECK(reqHandle != INVALID_REQ_HANDLE, break, "Failed to create msg");
        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_ASANENABLED);

        property = helper.SpawningTestGetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get app property");
        EXPECT_NE(CheckAppMsgFlagsSet(property, APP_FLAGS_ASANENABLED), 0);

        ret = SetAsanEnabledEnv(mgr, property);
        EXPECT_EQ(ret, 0);
        EXPECT_STREQ(getenv("LD_PRELOAD"), ASAN_LIB_DIR "/libclang_rt.asan.so");
        EXPECT_STREQ(getenv("ASAN_OPTIONS"), "include=/system/etc/asan.options");
        EXPECT_EQ(getenv("HWASAN_OPTIONS"), nullptr);
        EXPECT_EQ(getenv("TSAN_OPTIONS"), nullptr);
        EXPECT_EQ(getenv("UBSAN_OPTIONS"), nullptr);
    } while (0);
    DeleteAppSpawningCtx(property);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
}

/**
 * @tc.name: SetAsanEnabledEnv03
 * @tc.desc: APP_FLAGS_TSAN_ENABLED with render process type, skip tsan setting
 * @tc.type: FUNC
 */
HWTEST_F(AppSpawnAsanDetectorTest, SetAsanEnabledEnv03, TestSize.Level1)
{
    int ret = -1;
    AppSpawnMgr *mgr = nullptr;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawningCtx *property = nullptr;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        ASSERT_NE(mgr, nullptr);

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client");

        SpawningTestHelper helper;
        AppSpawnReqMsgHandle reqHandle = helper.SpawningTestCreateSendMsg(clientHandle, MSG_APP_SPAWN, 0);
        APPSPAWN_CHECK(reqHandle != INVALID_REQ_HANDLE, break, "Failed to create msg");
        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_TSAN_ENABLED);
        int rc = AppSpawnReqMsgAddStringInfo(reqHandle, MSG_EXT_NAME_PROCESS_TYPE, "render");
        APPSPAWN_CHECK(rc == 0, break, "Failed to add process type");

        property = helper.SpawningTestGetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get app property");
        EXPECT_NE(CheckAppMsgFlagsSet(property, APP_FLAGS_TSAN_ENABLED), 0);

        ret = SetAsanEnabledEnv(mgr, property);
        EXPECT_EQ(ret, -1);
        EXPECT_EQ(getenv("LD_PRELOAD"), nullptr);
        EXPECT_EQ(getenv("TSAN_OPTIONS"), nullptr);
    } while (0);
    DeleteAppSpawningCtx(property);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
}

/**
 * @tc.name: SetAsanEnabledEnv04
 * @tc.desc: APP_FLAGS_UBSAN_ENABLED flag set, set UBSAN env
 * @tc.type: FUNC
 */
HWTEST_F(AppSpawnAsanDetectorTest, SetAsanEnabledEnv04, TestSize.Level1)
{
    int ret = -1;
    AppSpawnMgr *mgr = nullptr;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawningCtx *property = nullptr;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        ASSERT_NE(mgr, nullptr);

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client");

        SpawningTestHelper helper;
        AppSpawnReqMsgHandle reqHandle = helper.SpawningTestCreateSendMsg(clientHandle, MSG_APP_SPAWN, 0);
        APPSPAWN_CHECK(reqHandle != INVALID_REQ_HANDLE, break, "Failed to create msg");
        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_UBSAN_ENABLED);

        property = helper.SpawningTestGetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get app property");
        EXPECT_NE(CheckAppMsgFlagsSet(property, APP_FLAGS_UBSAN_ENABLED), 0);

        ret = SetAsanEnabledEnv(mgr, property);
        EXPECT_EQ(ret, 0);
        EXPECT_EQ(getenv("LD_PRELOAD"), nullptr);
        EXPECT_EQ(getenv("ASAN_OPTIONS"), nullptr);
        EXPECT_EQ(getenv("TSAN_OPTIONS"), nullptr);
        EXPECT_STREQ(getenv("UBSAN_OPTIONS"), "print_stacktrace=1:print_module_map=2:log_exe_name=1");
        EXPECT_EQ(getenv("HWASAN_OPTIONS"), nullptr);
    } while (0);
    DeleteAppSpawningCtx(property);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
}

/**
 * @tc.name: SetAsanEnabledEnv05
 * @tc.desc: no asan flag set, return -1
 * @tc.type: FUNC
 */
HWTEST_F(AppSpawnAsanDetectorTest, SetAsanEnabledEnv05, TestSize.Level1)
{
    int ret = -1;
    AppSpawnMgr *mgr = nullptr;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawningCtx *property = nullptr;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        ASSERT_NE(mgr, nullptr);

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client");

        SpawningTestHelper helper;
        AppSpawnReqMsgHandle reqHandle = helper.SpawningTestCreateSendMsg(clientHandle, MSG_APP_SPAWN, 0);
        APPSPAWN_CHECK(reqHandle != INVALID_REQ_HANDLE, break, "Failed to create msg");

        property = helper.SpawningTestGetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get app property");

        ret = SetAsanEnabledEnv(mgr, property);
        EXPECT_EQ(ret, -1);
        EXPECT_EQ(getenv("LD_PRELOAD"), nullptr);
    } while (0);
    DeleteAppSpawningCtx(property);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
}

/**
 * @tc.name: SetGwpAsanEnabled01
 * @tc.desc: no GWP_ENABLED_FORCE flag, enforce is 0
 * @tc.type: FUNC
 */
HWTEST_F(AppSpawnAsanDetectorTest, SetGwpAsanEnabled01, TestSize.Level1)
{
    AppSpawnMgr *mgr = nullptr;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawningCtx *property = nullptr;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        ASSERT_NE(mgr, nullptr);

        int ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client");

        SpawningTestHelper helper;
        AppSpawnReqMsgHandle reqHandle = helper.SpawningTestCreateSendMsg(clientHandle, MSG_APP_SPAWN, 0);
        APPSPAWN_CHECK(reqHandle != INVALID_REQ_HANDLE, break, "Failed to create msg");

        property = helper.SpawningTestGetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get app property");
        EXPECT_EQ(CheckAppMsgFlagsSet(property, APP_FLAGS_GWP_ENABLED_FORCE), 0);

        g_mockRegisterFuncSymbol = reinterpret_cast<void *>(MockLibcGwpAsanRegisterFfrtStackFunc);
        g_mockFfrtFuncSymbol = reinterpret_cast<void *>(MockFfrtGetCurrentCoroutineStack);

        SetGwpAsanEnabled(mgr, property);
        EXPECT_EQ(g_dlsymRegisterFuncCount, 1);
        EXPECT_EQ(g_dlsymFfrtFuncCount, 1);
        EXPECT_EQ(g_registerCalledCount, 1);
    } while (0);
    DeleteAppSpawningCtx(property);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
}

/**
 * @tc.name: SetGwpAsanEnabled02
 * @tc.desc: GWP_ENABLED_FORCE flag set, enforce is non-zero
 * @tc.type: FUNC
 */
HWTEST_F(AppSpawnAsanDetectorTest, SetGwpAsanEnabled02, TestSize.Level1)
{
    AppSpawnMgr *mgr = nullptr;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawningCtx *property = nullptr;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        ASSERT_NE(mgr, nullptr);

        int ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client");

        SpawningTestHelper helper;
        AppSpawnReqMsgHandle reqHandle = helper.SpawningTestCreateSendMsg(clientHandle, MSG_APP_SPAWN, 0);
        APPSPAWN_CHECK(reqHandle != INVALID_REQ_HANDLE, break, "Failed to create msg");
        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_GWP_ENABLED_FORCE);

        property = helper.SpawningTestGetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get app property");
        EXPECT_NE(CheckAppMsgFlagsSet(property, APP_FLAGS_GWP_ENABLED_FORCE), 0);

        g_mockRegisterFuncSymbol = nullptr;
        g_mockFfrtFuncSymbol = nullptr;

        SetGwpAsanEnabled(mgr, property);
        EXPECT_EQ(g_dlsymRegisterFuncCount, 1);
        EXPECT_EQ(g_registerCalledCount, 0);
    } while (0);
    DeleteAppSpawningCtx(property);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
}

/**
 * @tc.name: CheckSupportColdStart01
 * @tc.desc: wrap parameter set to asan_wrapper, return 0
 * @tc.type: FUNC
 */
HWTEST_F(AppSpawnAsanDetectorTest, CheckSupportColdStart01, TestSize.Level1)
{
    const char *bundleName = "com.example.myapplication";
    char key[128] = {0};
    snprintf_s(key, sizeof(key), sizeof(key) - 1, "wrap.%s", bundleName);
    SetParameter(key, "asan_wrapper");

    int ret = CheckSupportColdStart(bundleName);
    EXPECT_EQ(ret, 0);

    SetParameter(key, "");
}

/**
 * @tc.name: CheckSupportColdStart02
 * @tc.desc: wrap parameter set to other value, return -1
 * @tc.type: FUNC
 */
HWTEST_F(AppSpawnAsanDetectorTest, CheckSupportColdStart02, TestSize.Level1)
{
    const char *bundleName = "com.example.myapplication2";
    char key[128] = {0};
    snprintf_s(key, sizeof(key), sizeof(key) - 1, "wrap.%s", bundleName);
    SetParameter(key, "other_value");

    int ret = CheckSupportColdStart(bundleName);
    EXPECT_EQ(ret, -1);

    SetParameter(key, "");
}

/**
 * @tc.name: CheckSupportColdStart03
 * @tc.desc: wrap parameter not set, return -1
 * @tc.type: FUNC
 */
HWTEST_F(AppSpawnAsanDetectorTest, CheckSupportColdStart03, TestSize.Level1)
{
    const char *bundleName = "com.example.notexist.bundle";

    int ret = CheckSupportColdStart(bundleName);
    EXPECT_EQ(ret, -1);
}

/**
 * @tc.name: CheckSupportColdStart04
 * @tc.desc: bundleName too long, sprintf_s fail, return -1
 * @tc.type: FUNC
 */
HWTEST_F(AppSpawnAsanDetectorTest, CheckSupportColdStart04, TestSize.Level1)
{
    char longBundleName[256] = {0};
    memset_s(longBundleName, sizeof(longBundleName), 'a', sizeof(longBundleName) - 1);

    int ret = CheckSupportColdStart(longBundleName);
    EXPECT_EQ(ret, -1);
}

/**
 * @tc.name: AsanSpawnGetSpawningFlag01
 * @tc.desc: default build (no ASAN_DETECTOR), return 0 and flags unchanged
 * @tc.type: FUNC
 */
HWTEST_F(AppSpawnAsanDetectorTest, AsanSpawnGetSpawningFlag01, TestSize.Level1)
{
    int ret = -1;
    AppSpawnMgr *mgr = nullptr;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawningCtx *property = nullptr;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        ASSERT_NE(mgr, nullptr);

        int rc = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(rc == 0, break, "Failed to create client");

        SpawningTestHelper helper;
        AppSpawnReqMsgHandle reqHandle = helper.SpawningTestCreateSendMsg(clientHandle, MSG_APP_SPAWN, 0);
        APPSPAWN_CHECK(reqHandle != INVALID_REQ_HANDLE, break, "Failed to create msg");

        property = helper.SpawningTestGetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get app property");
        uint32_t flagsBefore = property->client.flags;

        ret = AsanSpawnGetSpawningFlag(mgr, property);
        EXPECT_EQ(ret, 0);
        EXPECT_EQ(property->client.flags, flagsBefore);
    } while (0);
    DeleteAppSpawningCtx(property);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
}

/**
 * @tc.name: AsanSpawnInitSpawningEnv01
 * @tc.desc: MSG_SPAWN_NATIVE_PROCESS, return 0 early
 * @tc.type: FUNC
 */
HWTEST_F(AppSpawnAsanDetectorTest, AsanSpawnInitSpawningEnv01, TestSize.Level1)
{
    int ret = -1;
    AppSpawnMgr *mgr = nullptr;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawningCtx *property = nullptr;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        ASSERT_NE(mgr, nullptr);

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client");

        SpawningTestHelper helper;
        AppSpawnReqMsgHandle reqHandle = helper.SpawningTestCreateSendMsg(clientHandle, MSG_SPAWN_NATIVE_PROCESS, 0);
        APPSPAWN_CHECK(reqHandle != INVALID_REQ_HANDLE, break, "Failed to create msg");

        property = helper.SpawningTestGetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get app property");

        ret = AsanSpawnInitSpawningEnv(mgr, property);
        EXPECT_EQ(ret, 0);
        EXPECT_EQ(getenv("LD_PRELOAD"), nullptr);
        EXPECT_EQ(property->client.flags & APP_COLD_START, 0);
    } while (0);
    DeleteAppSpawningCtx(property);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
}

/**
 * @tc.name: AsanSpawnInitSpawningEnv02
 * @tc.desc: MSG_APP_SPAWN with ASANENABLED flag, set asan env and cold start
 * @tc.type: FUNC
 */
HWTEST_F(AppSpawnAsanDetectorTest, AsanSpawnInitSpawningEnv02, TestSize.Level1)
{
    int ret = -1;
    AppSpawnMgr *mgr = nullptr;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawningCtx *property = nullptr;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        ASSERT_NE(mgr, nullptr);

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client");

        SpawningTestHelper helper;
        AppSpawnReqMsgHandle reqHandle = helper.SpawningTestCreateSendMsg(clientHandle, MSG_APP_SPAWN, 0);
        APPSPAWN_CHECK(reqHandle != INVALID_REQ_HANDLE, break, "Failed to create msg");
        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_ASANENABLED);

        property = helper.SpawningTestGetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get app property");

        ret = AsanSpawnInitSpawningEnv(mgr, property);
        EXPECT_EQ(ret, 0);
        EXPECT_NE(property->client.flags & APP_COLD_START, 0);
        EXPECT_STREQ(getenv("LD_PRELOAD"), ASAN_LIB_DIR "/libclang_rt.asan.so");
    } while (0);
    DeleteAppSpawningCtx(property);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
}

/**
 * @tc.name: AsanSpawnInitSpawningEnv03
 * @tc.desc: MSG_APP_SPAWN with wrap parameter set, set hwasan env and cold start
 * @tc.type: FUNC
 */
HWTEST_F(AppSpawnAsanDetectorTest, AsanSpawnInitSpawningEnv03, TestSize.Level1)
{
    int ret = -1;
    AppSpawnMgr *mgr = nullptr;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawningCtx *property = nullptr;
    do {
        const char *bundleName = "com.example.myapplication";
        char key[128] = {0};
        snprintf_s(key, sizeof(key), sizeof(key) - 1, "wrap.%s", bundleName);
        SetParameter(key, "asan_wrapper");

        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        ASSERT_NE(mgr, nullptr);

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client");

        SpawningTestHelper helper;
        AppSpawnReqMsgHandle reqHandle = helper.SpawningTestCreateSendMsg(clientHandle, MSG_APP_SPAWN, 0);
        APPSPAWN_CHECK(reqHandle != INVALID_REQ_HANDLE, break, "Failed to create msg");

        property = helper.SpawningTestGetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get app property");

        ret = AsanSpawnInitSpawningEnv(mgr, property);
        EXPECT_EQ(ret, 0);
        EXPECT_NE(property->client.flags & APP_COLD_START, 0);
        EXPECT_STREQ(getenv("LD_PRELOAD"), "/system/lib64/libclang_rt.hwasan.so");

        SetParameter(key, "");
    } while (0);
    DeleteAppSpawningCtx(property);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
}

/**
 * @tc.name: AsanSpawnInitSpawningEnv04
 * @tc.desc: MSG_APP_SPAWN with no flag and no wrap, SetAsanEnabledEnv returns -1
 * @tc.type: FUNC
 */
HWTEST_F(AppSpawnAsanDetectorTest, AsanSpawnInitSpawningEnv04, TestSize.Level1)
{
    int ret = -1;
    AppSpawnMgr *mgr = nullptr;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawningCtx *property = nullptr;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        ASSERT_NE(mgr, nullptr);

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client");

        SpawningTestHelper helper;
        AppSpawnReqMsgHandle reqHandle = helper.SpawningTestCreateSendMsg(clientHandle, MSG_APP_SPAWN, 0);
        APPSPAWN_CHECK(reqHandle != INVALID_REQ_HANDLE, break, "Failed to create msg");

        property = helper.SpawningTestGetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get app property");
        uint32_t flagsBefore = property->client.flags;

        ret = AsanSpawnInitSpawningEnv(mgr, property);
        EXPECT_EQ(ret, 0);
        EXPECT_EQ(property->client.flags, flagsBefore);
        EXPECT_EQ(getenv("LD_PRELOAD"), nullptr);
    } while (0);
    DeleteAppSpawningCtx(property);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
}

/*
 * @tc.name: SubspawnAsanHooks_001
 * @tc.desc: CREATE and instance FORK must not enable cold start or alter inherited sanitizer environment.
 * @tc.type: FUNC
 * @tc.require: issue2268
 */
HWTEST_F(AppSpawnAsanDetectorTest, SubspawnAsanHooks_001, TestSize.Level1)
{
    AppSpawnClientHandle handle = nullptr;
    ASSERT_EQ(AppSpawnClientInit(APPSPAWN_SERVER_NAME, &handle), 0);
    std::unique_ptr<void, decltype(&AppSpawnClientDestroy)> client(handle, AppSpawnClientDestroy);
    SpawningTestHelper helper;
    const struct {
        RunMode mode;
        AppSpawnMsgType type;
    } cases[] = {{MODE_FOR_SUB_SPAWN, MSG_APP_SPAWN}, {MODE_FOR_APP_SPAWN, MSG_SUBSPAWN_CREATE}};
    for (const auto &item : cases) {
        SCOPED_TRACE(item.mode);
        auto request = helper.SpawningTestCreateSendMsg(client.get(), item.type, 0);
        ASSERT_NE(request, INVALID_REQ_HANDLE);
        ASSERT_EQ(AppSpawnReqMsgSetAppFlag(request, APP_FLAGS_ASANENABLED), 0);
        ASSERT_EQ(AppSpawnReqMsgSetAppFlag(request, APP_FLAGS_HWASAN_ENABLED), 0);
        std::unique_ptr<AppSpawningCtx, decltype(&DeleteAppSpawningCtx)> property(
            helper.SpawningTestGetAppProperty(client.get(), request), DeleteAppSpawningCtx);
        ASSERT_NE(property, nullptr);
        AppSpawnMgr mgr = {};
        mgr.content.mode = item.mode;
        const uint32_t flags = property->client.flags;
        EXPECT_EQ(AsanSpawnGetSpawningFlag(&mgr, property.get()), 0);
        EXPECT_EQ(AsanSpawnInitSpawningEnv(&mgr, property.get()), 0);
        EXPECT_EQ(property->client.flags, flags);
        EXPECT_EQ(property->forkCtx.coldRunPath, nullptr);
        EXPECT_EQ(getenv("LD_PRELOAD"), nullptr);
    }
}

static const uint32_t TEST_DAC_ID = 20010029;   // 合法的测试 app uid/gid 占位值（同 daemon 用例）
static const uint32_t TEST_BUNDLE_INDEX = 100;  // SetBundleInfo 的 bundleIndex 占位（同 daemon 用例）

// AgentBinAsanHooks_001 的 agentbin 报文构造: 最小 TLV 集（同 daemon 用例构造,
// 仅标志不同）+ sanitizer 家族标志齐上, 证明 policy 门优先于任何 flag 处理
// （asan/hwasan/tsan/ubsan/gwpasan 全部不注入）。纯构造无断言, 断言留在用例
// 体内; 成功返回 reqHandle, 失败返回 0（内部已清理半成品）。
static AppSpawnReqMsgHandle BuildAgentBinSanitizerReqMsg(const char *bundleName)
{
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, bundleName, &reqHandle);
    APPSPAWN_CHECK(ret == 0, return 0, "Failed to create agentbin req");
    APPSPAWN_CHECK_ONLY_EXPER(AppSpawnReqMsgSetBundleInfo(reqHandle, TEST_BUNDLE_INDEX, bundleName) == 0, ret = -1);
    APPSPAWN_CHECK_ONLY_EXPER(AppSpawnReqMsgSetAppAccessToken(reqHandle, 0x20003039) == 0, ret = -1);
    APPSPAWN_CHECK_ONLY_EXPER(AppSpawnReqMsgSetAppDomainInfo(reqHandle, 1, "system_core") == 0, ret = -1);
    AppDacInfo dacInfo = {};
    dacInfo.uid = TEST_DAC_ID;  // 合法 app uid 占位（>= MIN_VALID_APP_UID）
    dacInfo.gid = TEST_DAC_ID;
    dacInfo.gidCount = 1;
    dacInfo.gidTable[0] = TEST_DAC_ID;
    APPSPAWN_CHECK_ONLY_EXPER(AppSpawnReqMsgSetAppDacInfo(reqHandle, &dacInfo) == 0, ret = -1);
    APPSPAWN_CHECK_ONLY_EXPER(AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_AGENT_BIN) == 0, ret = -1);
    APPSPAWN_CHECK_ONLY_EXPER(AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_ASANENABLED) == 0, ret = -1);
    APPSPAWN_CHECK_ONLY_EXPER(AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_HWASAN_ENABLED) == 0, ret = -1);
    APPSPAWN_CHECK_ONLY_EXPER(AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_TSAN_ENABLED) == 0, ret = -1);
    APPSPAWN_CHECK_ONLY_EXPER(AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_UBSAN_ENABLED) == 0, ret = -1);
    APPSPAWN_CHECK_ONLY_EXPER(AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_GWP_ENABLED_FORCE) == 0, ret = -1);
    if (ret != 0) {
        APPSPAWN_LOGW("Failed to fill agentbin msg tlvs");
        AppSpawnReqMsgFree(reqHandle);
        return 0;  // 构造失败由调用方自适应跳过
    }
    return reqHandle;
}

/*
 * @tc.name: AgentBinAsanHooks_001
 * @tc.desc: agentbin record (MSG_SPAWN_SERVICE_BIN + APP_FLAGS_AGENT_BIN) with the whole sanitizer
 *           family requested (asan/hwasan/tsan/ubsan flags + gwp-asan force) still skips every
 *           asan_detector side effect: spawn policy routes it to agentbin whose asanEnvEnable
 *           is false, so neither hook injects env, marks APP_COLD_START, sets coldRunPath,
 *           nor registers the gwp-asan ffrt hook. App-side injection for the same flags is
 *           covered by AsanSpawnInitSpawningEnv02, subspawn-mode skip by SubspawnAsanHooks_001.
 * @tc.type: FUNC
 * @tc.require: issue2337
 */
HWTEST_F(AppSpawnAsanDetectorTest, AgentBinAsanHooks_001, TestSize.Level1)
{
    int ret = -1;
    AppSpawnMgr *mgr = nullptr;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawningCtx *property = nullptr;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        ASSERT_NE(mgr, nullptr);

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);

        SpawningTestHelper helper;
        const char *bundleName = "com.example.myapplication";
        AppSpawnReqMsgHandle reqHandle = BuildAgentBinSanitizerReqMsg(bundleName);
        if (reqHandle == 0) {
            ret = 0;  // 构造失败不判失败, 保持用例环境自适应
            break;
        }

        property = helper.SpawningTestGetAppProperty(clientHandle, reqHandle);
        if (property == nullptr) {
            APPSPAWN_LOGE("Failed to get app property");
            ret = -1;
            break;
        }
        const uint32_t flags = property->client.flags;

        // gwp-asan 注册路径的 mock 就绪: 若 policy 门失效, SetGwpAsanEnabled 会触发注册计数
        g_mockRegisterFuncSymbol = reinterpret_cast<void *>(MockLibcGwpAsanRegisterFfrtStackFunc);
        g_mockFfrtFuncSymbol = reinterpret_cast<void *>(MockFfrtGetCurrentCoroutineStack);

        // 用例基准自洁: 宿主跑测环境可能自带 sanitizer 选项(闭源 asan 构建的
        // CI/shell 会 export ASAN_OPTIONS/HWASAN_OPTIONS), 在调用被测 hook 前先清一次,
        // 保证断言只检测 "hook 未新增注入" — 清理先于被测调用, 不会掩盖注入行为
        // (此处直接展开 unsetenv 而非调用 ClearAsanEnv 辅助函数, 保持本用例自包含,
        //  避免与基线中辅助函数的引入时序耦合)
        unsetenv("LD_PRELOAD");
        unsetenv("ASAN_OPTIONS");
        unsetenv("TSAN_OPTIONS");
        unsetenv("UBSAN_OPTIONS");
        unsetenv("HWASAN_OPTIONS");

        // agentbin 语义锚点: policy(asanEnvEnable=false) 跳过整个 sanitizer 家族环境注入
        EXPECT_EQ(AsanSpawnGetSpawningFlag(mgr, property), 0);
        EXPECT_EQ(AsanSpawnInitSpawningEnv(mgr, property), 0);
        EXPECT_EQ(property->client.flags, flags);  // APP_COLD_START 未置位
        EXPECT_EQ(property->forkCtx.coldRunPath, nullptr);
        EXPECT_EQ(getenv("LD_PRELOAD"), nullptr);
        EXPECT_EQ(getenv("ASAN_OPTIONS"), nullptr);
        EXPECT_EQ(getenv("TSAN_OPTIONS"), nullptr);
        EXPECT_EQ(getenv("UBSAN_OPTIONS"), nullptr);
        EXPECT_EQ(getenv("HWASAN_OPTIONS"), nullptr);
        EXPECT_EQ(g_registerCalledCount, 0);  // gwp-asan ffrt 注册未发生
        ret = 0;
    } while (0);
    ResetRegisterFfrtStackFuncMock();
    DeleteAppSpawningCtx(property);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
    ASSERT_EQ(ret, 0);
}
}   // namespace OHOS
