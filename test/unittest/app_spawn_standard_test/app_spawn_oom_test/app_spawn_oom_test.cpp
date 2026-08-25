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

#include <fcntl.h>
#include <unistd.h>
#include <gtest/gtest.h>
#include <cerrno>

#include "appspawn_hook.h"
#include "appspawn_manager.h"
#include "appspawn_modulemgr.h"
#include "appspawn_service.h"
#include "appspawn_utils.h"
#include "lib_wrapper.h"
#include "securec.h"

using namespace testing::ext;
using namespace OHOS;

namespace OHOS {
class AppSpawnOomTest : public testing::Test {
public:
    static void SetUpTestCase() {}
    static void TearDownTestCase() {}
    void SetUp()
    {
        UpdateFopenFunc(nullptr);
    }
    void TearDown()
    {
        UpdateFopenFunc(nullptr);
    }
};

// Mock fopen: return nullptr to cover the fopen-fail early-return branch
static FILE *MockFopenFail(const char *filename, const char *mode)
{
    errno = EACCES;
    return nullptr;
}

// Mock fopen: return a read-only stream; fwrite on it fails with a short count,
// covering the written != wantLen branch (fclose still works on the real stream)
static FILE *MockFopenReadOnly(const char *filename, const char *mode)
{
    return __real_fopen("/dev/null", "r");
}

static void ExecuteChildHook()
{
    AppSpawnMgr *mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
    ASSERT_NE(mgr, nullptr);
    AppSpawningCtx *appCtx = CreateAppSpawningCtx();
    ASSERT_NE(appCtx, nullptr);

    AppSpawnContent *content = reinterpret_cast<AppSpawnContent *>(mgr);
    AppSpawnClient *client = reinterpret_cast<AppSpawnClient *>(appCtx);

    // MODULE_CONSTRUCTOR auto-registers SpawnSetOomScoreAdj at STAGE_CHILD_EXECUTE
    int ret = AppSpawnHookExecute(STAGE_CHILD_EXECUTE, 0, content, client);
    EXPECT_EQ(ret, 0);

    DeleteAppSpawningCtx(appCtx);
    DeleteAppSpawnMgr(mgr);
    LE_StopLoop(LE_GetDefaultLoop());
    LE_CloseLoop(LE_GetDefaultLoop());
}

/**
 * @tc.name: Spawn_SetOomScoreAdj_001
 * @tc.desc: Path coverage: real fopen + fwrite succeed (full success path),
 *           then /proc/self/oom_score_adj must be 0.
 * @tc.type: FUNC
*/
HWTEST_F(AppSpawnOomTest, Spawn_SetOomScoreAdj_001, TestSize.Level0)
{
    ExecuteChildHook();

    // Verify the hook really wrote 0 to oom_score_adj
    int adjValue = -1;
    FILE *file = fopen("/proc/self/oom_score_adj", "r");
    ASSERT_NE(file, nullptr);
    const int scanned = fscanf_s(file, "%d", &adjValue);
    (void)fclose(file);
    ASSERT_EQ(scanned, 1);
    EXPECT_EQ(adjValue, 0);
}

/**
 * @tc.name: Spawn_SetOomScoreAdj_002
 * @tc.desc: Path coverage: fopen fails (file = NULL), early return branch.
 * @tc.type: FUNC
*/
HWTEST_F(AppSpawnOomTest, Spawn_SetOomScoreAdj_002, TestSize.Level0)
{
    UpdateFopenFunc(MockFopenFail);
    ExecuteChildHook();
}

/**
 * @tc.name: Spawn_SetOomScoreAdj_003
 * @tc.desc: Path coverage: fopen succeeds but the stream is read-only,
 *           fwrite fails with a short count (written != wantLen branch).
 * @tc.type: FUNC
*/
HWTEST_F(AppSpawnOomTest, Spawn_SetOomScoreAdj_003, TestSize.Level0)
{
    UpdateFopenFunc(MockFopenReadOnly);
    ExecuteChildHook();
}
}  // namespace OHOS
