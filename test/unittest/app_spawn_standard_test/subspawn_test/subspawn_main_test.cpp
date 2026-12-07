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
#include <csignal>
#include <string>
#include <gtest/gtest.h>

#include "app_spawn_stub.h"
#include "appspawn_service.h"
#include "subspawn_manager.h"
#include "securec.h"

using namespace testing::ext;

namespace {
struct MainTestState {
    int parseResult = 0;
    int nameResult = 0;
    int startResult = 0;
    bool nullService = false;
    int parseCalls = 0;
    int startCalls = 0;
    int nameCalls = 0;
    int notifyCalls = 0;
    int notifyResult = 0;
    int destroyCalls = 0;
    int runCalls = 0;
    RunMode mode = MODE_INVALID;
};
MainTestState g_mainState;
bool g_testingMain = false;
bool g_realPreload = false;
AppSpawnContent g_mainContent = {};
using SignalHandler = void (*)(int);

void MainRun(AppSpawnContent *, int, char *const[])
{
    ++g_mainState.runCalls;
}
} // namespace

// __wrap_/__real_ names are the linker's test-only interception contract.
extern "C" {
void __real_InitCommonEnv(void);
char *__real_getenv(const char *name);
int __real_unsetenv(const char *name);
SignalHandler __real_signal(int number, SignalHandler handler);
int __real_SubspawnEarlyParse(int argc, char *const argv[]);
AppSpawnContent *__real_StartSpawnService(const AppSpawnStartArg *arg, uint32_t size, int argc, char *const argv[]);
int __real_SubspawnGetStartResult(void);
void __real_SubspawnNotifyReady(int result);
int __real_SubspawnSetProcessName(AppSpawnContent *content);
void __real_AppSpawnDestroyContent(AppSpawnContent *content);

void __wrap_InitCommonEnv(void)
{
    if (!g_testingMain) {
        __real_InitCommonEnv();
    }
}

char *__wrap_getenv(const char *name)
{
    static char preload[] = "libappspawn_helper.z.so";
    return g_testingMain && !g_realPreload && strcmp(name, "LD_PRELOAD") == 0 ? preload : __real_getenv(name);
}

int __wrap_unsetenv(const char *name)
{
    return g_testingMain && !g_realPreload && strcmp(name, "LD_PRELOAD") == 0 ? 0 : __real_unsetenv(name);
}

SignalHandler __wrap_signal(int number, SignalHandler handler)
{
    return g_testingMain && number == SIGPIPE ? SIG_DFL : __real_signal(number, handler);
}

int __wrap_SubspawnEarlyParse(int argc, char *const argv[])
{
    if (!g_testingMain) {
        return __real_SubspawnEarlyParse(argc, argv);
    }
    ++g_mainState.parseCalls;
    return g_mainState.parseResult;
}

AppSpawnContent *__wrap_StartSpawnService(const AppSpawnStartArg *arg, uint32_t size, int argc, char *const argv[])
{
    if (!g_testingMain) {
        return __real_StartSpawnService(arg, size, argc, argv);
    }
    ++g_mainState.startCalls;
    g_mainState.mode = arg->mode;
    g_mainContent.mode = arg->mode;
    g_mainContent.runAppSpawn = MainRun;
    return g_mainState.nullService ? nullptr : &g_mainContent;
}

int __wrap_SubspawnGetStartResult(void)
{
    return g_testingMain ? g_mainState.startResult : __real_SubspawnGetStartResult();
}

void __wrap_SubspawnNotifyReady(int result)
{
    if (!g_testingMain) {
        __real_SubspawnNotifyReady(result);
        return;
    }
    ++g_mainState.notifyCalls;
    g_mainState.notifyResult = result;
}

int __wrap_SubspawnSetProcessName(AppSpawnContent *content)
{
    if (!g_testingMain) {
        return __real_SubspawnSetProcessName(content);
    }
    ++g_mainState.nameCalls;
    return g_mainState.nameResult;
}

void __wrap_AppSpawnDestroyContent(AppSpawnContent *content)
{
    if (!g_testingMain) {
        __real_AppSpawnDestroyContent(content);
        return;
    }
    ++g_mainState.destroyCalls;
}
} // extern "C"

namespace {
class SubspawnMainTest : public testing::Test {
public:
    void SetUp() override
    {
        g_mainState = {};
        const char *value = getenv("LD_PRELOAD");
        hadPreload_ = value != nullptr;
        savedPreload_ = value == nullptr ? "" : value;
    }
    void TearDown() override
    {
        g_testingMain = false;
        g_realPreload = false;
        if (hadPreload_) {
            setenv("LD_PRELOAD", savedPreload_.c_str(), 1);
        } else {
            unsetenv("LD_PRELOAD");
        }
    }

    int Run(const char *mode) const
    {
        constexpr size_t modeOptionOffset = 32;
        constexpr size_t modeValueOffset = 48;
        constexpr size_t paddingOffset = 80;
        constexpr size_t modeCapacity = paddingOffset - modeValueOffset;
        char arguments[APP_LEN_PROC_NAME + 128] = {};
        EXPECT_EQ(strcpy_s(arguments, sizeof(arguments), "appspawn"), EOK);
        EXPECT_EQ(strcpy_s(arguments + modeOptionOffset, sizeof(arguments) - modeOptionOffset, "-mode"), EOK);
        EXPECT_EQ(strcpy_s(arguments + modeValueOffset, modeCapacity, mode), EOK);
        EXPECT_EQ(memset_s(arguments + paddingOffset, sizeof(arguments) - paddingOffset, ' ',
                           sizeof(arguments) - paddingOffset - 1),
                  EOK);
        char *argv[] = {arguments, arguments + modeOptionOffset, arguments + modeValueOffset,
                        arguments + paddingOffset, nullptr};
        g_testingMain = true;
        const int result = TestAppSpawnMain(4, argv);
        g_testingMain = false;
        return result;
    }

private:
    bool hadPreload_ = false;
    std::string savedPreload_;
};

/*
 * @tc.name: SubspawnMain_001
 * @tc.desc: Invalid bootstrap arguments stop startup; failed startup reports the exact ready result.
 * @tc.type: FUNC
 * @tc.require: issue2268
 */
HWTEST_F(SubspawnMainTest, SubspawnMain_001, TestSize.Level2)
{
    g_mainState.parseResult = -1;
    EXPECT_EQ(Run("subspawn"), EXIT_FAILURE);
    EXPECT_EQ(g_mainState.parseCalls, 1);
    EXPECT_EQ(g_mainState.startCalls, 0);
    EXPECT_EQ(g_mainState.notifyCalls, 0);
    g_mainState = {};
    g_mainState.nullService = true;
    g_mainState.startResult = APPSPAWN_SUBSPAWN_PRESET_FAILED;
    EXPECT_EQ(Run("subspawn"), 0);
    EXPECT_EQ(g_mainState.startCalls, 1);
    EXPECT_EQ(g_mainState.notifyCalls, 1);
    EXPECT_EQ(g_mainState.notifyResult, APPSPAWN_SUBSPAWN_PRESET_FAILED);
    EXPECT_EQ(g_mainState.nameCalls, 0);
    EXPECT_EQ(g_mainState.runCalls, 0);
}

/*
 * @tc.name: SubspawnMain_002
 * @tc.desc: Naming failure reports and destroys the service; success runs after naming once.
 * @tc.type: FUNC
 * @tc.require: issue2268
 */
HWTEST_F(SubspawnMainTest, SubspawnMain_002, TestSize.Level1)
{
    g_mainState.nameResult = APPSPAWN_SUBSPAWN_PRESET_FAILED;
    EXPECT_EQ(Run("subspawn"), EXIT_FAILURE);
    EXPECT_EQ(g_mainState.notifyResult, APPSPAWN_SUBSPAWN_PRESET_FAILED);
    EXPECT_EQ(g_mainState.notifyCalls, 1);
    EXPECT_EQ(g_mainState.destroyCalls, 1);
    EXPECT_EQ(g_mainState.runCalls, 0);
    g_mainState = {};
    EXPECT_EQ(Run("subspawn"), 0);
    EXPECT_EQ(g_mainState.mode, MODE_FOR_SUB_SPAWN);
    EXPECT_EQ(g_mainState.parseCalls, 1);
    EXPECT_EQ(g_mainState.nameCalls, 1);
    EXPECT_EQ(g_mainState.runCalls, 1);
    EXPECT_EQ(g_mainState.destroyCalls, 0);
    EXPECT_EQ(g_mainState.notifyCalls, 0);
}

/*
 * @tc.name: SubspawnMain_003
 * @tc.desc: Standard modes retain startup routing without subspawn bootstrap operations.
 * @tc.type: FUNC
 * @tc.require: issue2268
 */
HWTEST_F(SubspawnMainTest, SubspawnMain_003, TestSize.Level1)
{
    const struct {
        const char *name;
        RunMode mode;
    } cases[] = {{"appspawn", MODE_FOR_APP_SPAWN},
                 {"nwebspawn", MODE_FOR_NWEB_SPAWN},
                 {"nativespawn", MODE_FOR_NATIVE_SPAWN},
                 {"hybridspawn", MODE_FOR_HYBRID_SPAWN}};
    for (const auto &item : cases) {
        SCOPED_TRACE(item.name);
        g_mainState = {};
        EXPECT_EQ(Run(item.name), 0);
        EXPECT_EQ(g_mainState.mode, item.mode);
        EXPECT_EQ(g_mainState.startCalls, 1);
        EXPECT_EQ(g_mainState.runCalls, 1);
        EXPECT_EQ(g_mainState.parseCalls, 0);
        EXPECT_EQ(g_mainState.nameCalls, 0);
        EXPECT_EQ(g_mainState.notifyCalls, 0);
    }
}

/*
 * @tc.name: CheckPreload_001
 * @tc.desc: The helper-only preload is removed from the actual environment before subspawn startup.
 * @tc.type: SECU
 * @tc.require: issue2268
 */
HWTEST_F(SubspawnMainTest, CheckPreload_001, TestSize.Level2)
{
    g_realPreload = true;
    ASSERT_EQ(setenv("LD_PRELOAD", "libappspawn_helper.z.so", 1), 0);
    EXPECT_EQ(Run("subspawn"), 0);
    EXPECT_EQ(getenv("LD_PRELOAD"), nullptr);
    EXPECT_EQ(g_mainState.runCalls, 1);
}

/*
 * @tc.name: CheckPreload_002
 * @tc.desc: Removing the helper preserves both other libraries in their original order.
 * @tc.type: FUNC
 * @tc.require: issue2268
 */
HWTEST_F(SubspawnMainTest, CheckPreload_002, TestSize.Level2)
{
    g_realPreload = true;
    ASSERT_EQ(setenv("LD_PRELOAD", "first.so:libappspawn_helper.z.so:last.so", 1), 0);
    EXPECT_EQ(Run("subspawn"), 0);
    EXPECT_STREQ(getenv("LD_PRELOAD"), "first.so::last.so");
    EXPECT_EQ(g_mainState.runCalls, 1);
}
} // namespace
