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

#include <stdio.h>
#include <string.h>

#include "appspawn_hook.h"
#include "appspawn_utils.h"

#define OOM_SCORE_ADJ_PATH "/proc/self/oom_score_adj"
#define OOM_SCORE_ADJ_VALUE "0"

static int SpawnSetOomScoreAdj(AppSpawnMgr *content, AppSpawningCtx *property)
{
    FILE *file = fopen(OOM_SCORE_ADJ_PATH, "w");
    if (file == NULL) {
        APPSPAWN_LOGW("Failed to open %{public}s: %{public}d", OOM_SCORE_ADJ_PATH, errno);
        return 0;
    }

    size_t wantLen = strlen(OOM_SCORE_ADJ_VALUE);
    size_t written = fwrite(OOM_SCORE_ADJ_VALUE, 1, wantLen, file);
    if (written != wantLen) {
        APPSPAWN_LOGW("Failed to write oom_score_adj: %{public}d", errno);
    }
    (void)fclose(file);
    return 0;
}

MODULE_CONSTRUCTOR(void)
{
    AddAppSpawnHook(STAGE_CHILD_EXECUTE, HOOK_PRIO_COMMON, SpawnSetOomScoreAdj);
}
