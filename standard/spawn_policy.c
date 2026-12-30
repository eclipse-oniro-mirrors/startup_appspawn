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

#include "spawn_policy.h"

#include <stddef.h>

#include "appspawn.h"
#include "appspawn_utils.h"
#include "appspawn_manager.h"

#define DEFAULT_SUDO_CAPS_MASK 0x3fffffffff
#define DEFAULT_SUDO_SELINUX_CTX "u:r:sudo_execv_label:s0"

// Policy profiles are immutable data. Matching is kept in the rule registry below so
// adding a profile does not grow a condition chain in ResolvePolicy.
static const SpawnPolicy g_appPolicy = {
        .name = "app",
        .uidFrom = POLICY_SRC_TLV_DAC,
        .gidFrom = POLICY_SRC_TLV_DAC,
        .capsFrom = POLICY_SRC_TLV_CAPS,
        .selinuxFrom = POLICY_SRC_TLV_SELINUX,
        .processNameFrom = POLICY_SRC_TLV_BUNDLE,
        .execFrom = POLICY_SRC_TLV_HAP_ENTRY,
        .setFileDescriptors = true,
        .xpmEnable = true,
        .silkEnable = true,
        .secCompEnable = true,
        .schedEnable = true,
        .envEnable = true,
        .asanEnvEnable = true,
};

// identical for now; differentiated when per-owner sandbox root + system sandbox diverge
static const SpawnPolicy g_daemonPolicy = {
        .name = "daemon-owned",
        .uidFrom = POLICY_SRC_FIXED,
        .uid = 0,
        .gidFrom = POLICY_SRC_FIXED,
        .gid = 0,
        .capsFrom = POLICY_SRC_SUDO,
        .capsMask = DEFAULT_SUDO_CAPS_MASK,
        .selinuxFrom = POLICY_SRC_SELINUX_SUDO,
        .selinuxCtx = DEFAULT_SUDO_SELINUX_CTX,
        .processNameFrom = POLICY_SRC_EXT_BIN_PATH,
        .execFrom = POLICY_SRC_EXT_BIN_PATH,
        .setFileDescriptors = true,
        .xpmEnable = true,
        .silkEnable = false,
        .secCompEnable = true,
        .schedEnable = false,
        .envEnable = false,
        .asanEnvEnable = false,
};

typedef bool (*SpawnPolicyMatcher)(const AppSpawningCtx *ctx);

typedef struct {
    const SpawnPolicy *policy;
    SpawnPolicyMatcher matcher;
} SpawnPolicyRule;

static bool MatchDaemonPolicy(const AppSpawningCtx *ctx)
{
    return ctx != NULL && ctx->message != NULL && IsDaemonBinMsg(ctx->message);
}

static bool MatchDefaultPolicy(const AppSpawningCtx *ctx)
{
    UNUSED(ctx);
    return true;
}

// Rules are ordered from the most specific match to the fallback. This is a
// chain-of-responsibility: the resolver is independent from profile contents and
// each matcher can be tested or replaced in isolation.
static const SpawnPolicyRule g_policyRules[] = {
    { &g_daemonPolicy, MatchDaemonPolicy },
    { &g_appPolicy, MatchDefaultPolicy },
};

const SpawnPolicy *ResolvePolicy(const AppSpawningCtx *ctx)
{
    if (ctx == NULL || ctx->message == NULL) {
        APPSPAWN_LOGV("ResolvePolicy: NULL ctx, fallback app");
        return &g_appPolicy;
    }
    for (size_t i = 0; i < ARRAY_LENGTH(g_policyRules); i++) {
        if (g_policyRules[i].matcher(ctx)) {
            APPSPAWN_LOGV("ResolvePolicy: %{public}s", g_policyRules[i].policy->name);
            return g_policyRules[i].policy;
        }
    }

    // Keep a defensive fallback if the registry is changed incorrectly. The
    // default rule above makes this unreachable in normal builds.
    APPSPAWN_LOGV("ResolvePolicy: empty registry, fallback app");
    return &g_appPolicy;
}

