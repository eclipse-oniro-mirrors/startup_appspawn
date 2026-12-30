/*
 * Copyright (c) 2024 Huawei Device Co., Ltd.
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
#include <grp.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <linux/ioctl.h>
#include <sys/capability.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <dirent.h>

#undef _GNU_SOURCE
#define _GNU_SOURCE
#include <dlfcn.h>
#include <malloc.h>
#include <sched.h>

#include "appspawn_adapter.h"
#include "appspawn_hook.h"
#include "spawn_primitives.h"
#include "spawn_policy.h"
#include "appspawn_service.h"
#include "appspawn_msg.h"
#include "appspawn_manager.h"
#include "appspawn_silk.h"
#include "appspawn_trace.h"
#include "appspawn_utils.h"
#include "init_param.h"
#include "parameter.h"
#include "securec.h"
#include "cJSON.h"
#include "appspawn_error.h"
#ifdef APPSPAWN_HISYSEVENT
#include "hisysevent_adapter.h"
#endif

#ifdef APPSPAWN_HITRACE_OPTION
#include "hitrace_option/hitrace_option.h"
#endif

#ifdef CODE_SIGNATURE_ENABLE  // for xpm
#include "code_sign_attr_utils.h"
#endif
#ifdef SECURITY_COMPONENT_ENABLE
#include "sec_comp_enhance_kit_c.h"
#endif
#ifdef WITH_SELINUX
#include "selinux/selinux.h"
#include "policycoreutils.h"
#endif

#define PROVISION_TYPE_DEBUG "debug"
#define DEVICE_NULL_STR "/dev/null"
#define PROCESS_START_TIME_ENV "PROCESS_START_TIME"
#define BITLEN32 32
#define APPSPAWN_CAP_NONE ((unsigned int)-1)
#define PID_NS_INIT_UID 100000  // reserved for pid_ns_init process, avoid app, render proc, etc.
#define PID_NS_INIT_GID 100000
#define PREINSTALLED_HAP_FLAG 0x01 // hapFlags 0x01: SELINUX_HAP_RESTORECON_PREINSTALLED_APP in selinux
#define MIN_VALID_APP_UID 10000
#define MIN_VALID_SHARED_UID 100
#define MIN_VALID_SHARED_GID 100
#define MIN_VALID_APP_GID 10000
#define MIN_ISOLATED_UID 110000
#define MAX_ISOLATED_UID 119999
#define APP_SIGN_TYPE_DEFAULT "none"
#define XPM_DEV_PATH "/dev/xpm"
#define XPM_SET_JITFORT_ENABLE _IOW('x', 0x3, unsigned long)
#ifdef CODE_SIGNATURE_ENABLE
#define INVALID_XPM_FD (-1)
static int g_xpmFd = INVALID_XPM_FD;
#endif

typedef struct {
    const char *permissionName;
    struct { unsigned int capability; bool setAmbient; } cap;
    struct { const uint32_t *gids; uint32_t gidCount; } gid;
} PermissionAttrMap;

static const uint32_t GID_USBMONS[] = { 7401 };

static const PermissionAttrMap g_permissionAttrMap[] = {
    {"ohos.permission.kernel.NET_RAW", {CAP_NET_RAW, false}, {NULL, 0}},
    {"ohos.permission.kernel.USB_CAPTURE", {APPSPAWN_CAP_NONE, false}, {GID_USBMONS, ARRAY_LENGTH(GID_USBMONS)}},
};

int __attribute__((weak)) SetUserId(char *userIdStr)
{
    APPSPAWN_LOGV("SetUserId called (weak implementation)");
    return 0;
}

static const uint64_t g_subspawnCapabilityMask = CAP_TO_MASK(CAP_SETUID) |
    CAP_TO_MASK(CAP_SETGID);
void __attribute__((weak)) SetAgentIdFromMsg(const AppSpawningCtx *property)
{
    APPSPAWN_LOGV("SetAgentIdFromMsg is not implemented (weak stub), agentId is NOT written to kernel");
    return;
}

void __attribute__((weak)) SetProductivityFlagFromMsg(const AppSpawningCtx *property)
{
    APPSPAWN_LOGV("SetProductivityFlagFromMsg is not implemented (weak stub), "
        "productivity flag is NOT written to kernel");
    return;
}

int __attribute__((weak)) SetAppUid(uint32_t appUid)
{
    APPSPAWN_LOGV("SetAppUid called (weak implementation)");
    return 0;
}

int __attribute__((weak)) GetAppUid(uint32_t *appUid)
{
    APPSPAWN_LOGV("GetAppUid called (weak implementation)");
    return 0;
}

APPSPAWN_STATIC int SetProcessName(const AppSpawnMgr *content, const AppSpawningCtx *property)
{
    char subspawnName[MAX_LEN_SHORT_NAME] = {0};
    const char *processName = GetProcessName(property);
    if (IsSubspawnInstanceCreate(content, property)) {
        const AppSpawnMsgDacInfo *dacInfo = GetAppProperty(property, TLV_DAC_INFO);
        APPSPAWN_CHECK(dacInfo != NULL, return APPSPAWN_TLV_NONE, "Missing subspawn DAC info");
        int ret = snprintf_s(subspawnName, sizeof(subspawnName), sizeof(subspawnName) - 1,
            SUBSPAWN_SERVER_NAME "_%u", dacInfo->uid % UID_BASE);
        APPSPAWN_CHECK(ret > 0, return APPSPAWN_SYSTEM_ERROR, "Failed to format subspawn process name");
        processName = subspawnName;
    }
    APPSPAWN_CHECK(processName != NULL, return -EINVAL, "Can not get process name");
    // 解析时已经检查
    size_t len = strlen(processName);
    char shortName[MAX_LEN_SHORT_NAME] = {0};
    // process short name max length 16 bytes.
    size_t copyLen = len;
    const char *pos = processName;
    if (len >= MAX_LEN_SHORT_NAME) {
        copyLen = MAX_LEN_SHORT_NAME - 1;
        pos += (len - copyLen);
    }
    bool isRet = strncpy_s(shortName, MAX_LEN_SHORT_NAME, pos, copyLen) != EOK;
    APPSPAWN_CHECK(!isRet, return EINVAL, "strncpy_s short name error: %{public}d", errno);

    // set short name
    isRet = prctl(PR_SET_NAME, shortName) == -1;
    APPSPAWN_CHECK(!isRet, return errno, "prctl(PR_SET_NAME) error: %{public}d", errno);

    // reset longProcName
    isRet = memset_s(content->content.longProcName,
        (size_t)content->content.longProcNameLen, 0, (size_t)content->content.longProcNameLen) != EOK;
    APPSPAWN_CHECK(!isRet, return EINVAL, "Failed to memset long process name");

    // set long process name
    isRet = strncpy_s(content->content.longProcName, content->content.longProcNameLen, processName, len) != EOK;
    APPSPAWN_CHECK(!isRet, return EINVAL,
        "strncpy_s long name error: %{public}d longProcNameLen %{public}u", errno, content->content.longProcNameLen);
    return 0;
}

static int SetKeepCapabilities(const AppSpawnMgr *content, const AppSpawningCtx *property)
{
    AppSpawnMsgDacInfo *dacInfo = (AppSpawnMsgDacInfo *)GetAppProperty(property, TLV_DAC_INFO);
    APPSPAWN_CHECK(dacInfo != NULL, return APPSPAWN_TLV_NONE,
        "No tlv %{public}d in msg %{public}s", TLV_DOMAIN_INFO, GetProcessName(property));

    // set keep capabilities when user not root.
    if (dacInfo->uid != 0) {
        bool isRet = prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0) == -1;
        APPSPAWN_CHECK(!isRet,
#ifdef APPSPAWN_HISYSEVENT
            ReportSpawnChildProcessFail(GetProcessName(property), ERR_APPSPAWN_PRCTL_FAIL, errno);
#endif
            return errno, "set keepcaps failed: %{public}d", errno);
    }
    return 0;
}

APPSPAWN_STATIC void MatchPermToCap(const char *permName, uint64_t *caps, uint64_t *ambientCaps)
{
    for (size_t j = 0; j < ARRAY_LENGTH(g_permissionAttrMap); j++) {
        if (strcmp(permName, g_permissionAttrMap[j].permissionName) != 0) {
            continue;
        }
        if (g_permissionAttrMap[j].cap.capability == APPSPAWN_CAP_NONE) {
            break;
        }
        *caps |= CAP_TO_MASK(g_permissionAttrMap[j].cap.capability);
        if (ambientCaps != NULL && g_permissionAttrMap[j].cap.setAmbient) {
            *ambientCaps |= CAP_TO_MASK(g_permissionAttrMap[j].cap.capability);
        }
        APPSPAWN_LOGV("MatchPermToCap Permission %{public}s maps to cap %{public}u setAmbient %{public}d",
            permName, g_permissionAttrMap[j].cap.capability, g_permissionAttrMap[j].cap.setAmbient);
        break;
    }
}

APPSPAWN_STATIC uint64_t GetExtPermCaps(const AppSpawningCtx *property, uint64_t *ambientCaps)
{
    uint64_t caps = 0;
    if (ambientCaps != NULL) {
        *ambientCaps = 0;
    }
    APPSPAWN_CHECK_ONLY_EXPER(property != NULL, return 0);
    uint32_t size = 0;
    char *extInfo = (char *)(GetAppSpawnMsgExtInfo(property->message,
        MSG_EXT_NAME_JIT_PERMISSIONS, &size));
    APPSPAWN_CHECK_ONLY_EXPER(size != 0 && extInfo != NULL, return 0);
    APPSPAWN_LOGV("GetExtPermCaps: %{public}s", extInfo);
    cJSON *extInfoJson = cJSON_Parse(extInfo);
    APPSPAWN_CHECK(extInfoJson != NULL, return 0,
        "GetExtPermCaps: Invalid ext info for %{public}s", MSG_EXT_NAME_JIT_PERMISSIONS);

    cJSON *permissionsArray = cJSON_GetObjectItemCaseSensitive(extInfoJson, "permissions");
    if (permissionsArray == NULL || !cJSON_IsArray(permissionsArray)) {
        cJSON_Delete(extInfoJson);
        return 0;
    }
    int count = cJSON_GetArraySize(permissionsArray);

    for (int i = 0; i < count; i++) {
        cJSON *permItem = cJSON_GetArrayItem(permissionsArray, i);
        APPSPAWN_CHECK_ONLY_EXPER(permItem != NULL && permItem->child != NULL, continue);
        MatchPermToCap(permItem->child->string, &caps, ambientCaps);
    }
    cJSON_Delete(extInfoJson);
    return caps;
}

static int SetAmbientCapability(int cap)
{
    if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, cap, 0, 0)) {
        APPSPAWN_LOGE("prctl PR_CAP_AMBIENT failed: %{public}d", errno);
        return -1;
    }
    return 0;
}

APPSPAWN_STATIC int SetAppAmbientCapabilities(const AppSpawningCtx *property, uint64_t extAmbientCaps)
{
    if (!IsNoShareFsEnable()) {
        return 0;
    }
    // customSandbox app are denied CAP_DAC_OVERRIDE/CAP_KILL ambient to limit cross-app file access.
    if (!CheckAppMsgFlagsSet(property, APP_FLAGS_CUSTOM_SANDBOX)) {
        APPSPAWN_CHECK(SetAmbientCapability(CAP_DAC_OVERRIDE) == 0, return -1,
            "set ambient failed:%{public}d", CAP_DAC_OVERRIDE);
    }

    // Only OHOS_PERMISSION_FOWNER app can set the CAP_FOWNER ambient to 1
    if (CheckAppMsgFlagsSet(property, APP_FLAGS_SET_CAPS_FOWNER)) {
        APPSPAWN_CHECK(SetAmbientCapability(CAP_FOWNER) == 0, return -1, "set ambient failed:%{public}d", CAP_FOWNER);
    }

    // Raise ambient caps configured per-entry in g_permissionAttrMap.
    // Currently a no-op: no map entry has setAmbient=true, so extAmbientCaps is always 0.
    // May overlap with CAP_FOWNER above; PR_CAP_AMBIENT raise is idempotent.
    for (int cap = 0; cap < (int)BITLEN32; cap++) {
        if ((extAmbientCaps & CAP_TO_MASK(cap)) == 0) {
            continue;
        }
        APPSPAWN_CHECK(SetAmbientCapability(cap) == 0, return -1,
            "set ambient failed:%{public}d", cap);
    }
    return 0;
}

static bool NeedExtPerm(const AppSpawnMgr *content, const AppSpawningCtx *property)
{
    return IsNoShareFsEnable() &&
        !CheckAppMsgFlagsSet(property, APP_FLAGS_ISOLATED_SANDBOX_TYPE) &&
        (IsAppSpawnMode(content) || IsNativeSpawnMode(content) || IsSubSpawnMode(content));
}

static int SetSubspawnAmbientCapabilities(void)
{
    APPSPAWN_CHECK(prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0) == 0,
        return APPSPAWN_SUBSPAWN_PRESET_FAILED, "Failed to clear subspawn ambient capabilities");
    const int retained[] = {CAP_SETUID, CAP_SETGID};
    for (size_t i = 0; i < ARRAY_LENGTH(retained); ++i) {
        APPSPAWN_CHECK(SetAmbientCapability(retained[i]) == 0,
            return APPSPAWN_SUBSPAWN_PRESET_FAILED, "Failed to preserve subspawn exec capabilities");
    }
    return 0;
}

APPSPAWN_STATIC int SetAppCapabilities(const AppSpawnMgr *content, const AppSpawningCtx *property)
{
    bool creatingInstance = IsSubspawnInstanceCreate(content, property);
    const SpawnPolicy *pl = ResolvePolicy(property);
    const bool isDaemonCaps = (pl->capsFrom == POLICY_SRC_SUDO) && !creatingInstance;
    bool needExtPerm = !creatingInstance && !isDaemonCaps && NeedExtPerm(content, property);
    uint64_t extAmbientCaps = 0;
    uint64_t extPermCaps = 0;
    if (needExtPerm) {
        extPermCaps = GetExtPermCaps(property, &extAmbientCaps);
    }
    // compute capability mask (app policy); mechanism lives in spawn_primitives.h (same module)
#ifdef GRAPHIC_PERMISSION_CHECK
    u_int64_t baseCaps = 0;
    if (needExtPerm) {
        // customSandbox app are denied CAP_DAC_OVERRIDE/CAP_KILL ambient to limit cross-app file access.
        baseCaps = CheckAppMsgFlagsSet(property, APP_FLAGS_CUSTOM_SANDBOX) ? 0 : CAP_TO_MASK(CAP_DAC_OVERRIDE);
        baseCaps |= CheckAppMsgFlagsSet(property, APP_FLAGS_SET_CAPS_FOWNER) ? CAP_TO_MASK(CAP_FOWNER) : 0;
        baseCaps |= extPermCaps;
    }
    const uint64_t inheriTable = isDaemonCaps ? pl->capsMask : baseCaps;
    const uint64_t permitted = isDaemonCaps ? pl->capsMask : baseCaps;
    const uint64_t effective = isDaemonCaps ? pl->capsMask : baseCaps;
#else
    const uint64_t inheriTable = isDaemonCaps ? pl->capsMask : 0x3fffffffff;
    const uint64_t permitted = isDaemonCaps ? pl->capsMask : 0x3fffffffff;
    const uint64_t effective = isDaemonCaps ? pl->capsMask : 0x3fffffffff;
#endif
    int ret;
    if (creatingInstance) {
        ret = SetCapabilities(g_subspawnCapabilityMask, g_subspawnCapabilityMask, g_subspawnCapabilityMask);
    } else {
        ret = SetCapabilities(inheriTable, permitted, effective);
    }
    APPSPAWN_CHECK(ret == 0, return creatingInstance ? APPSPAWN_SUBSPAWN_PRESET_FAILED : ret,
        "Failed to capset via primitive, ret: %{public}d", ret);

    if (creatingInstance) {
        ret = SetSubspawnAmbientCapabilities();
        APPSPAWN_CHECK_ONLY_EXPER(ret == 0, return ret);
    } else if (needExtPerm) {
        bool isRet = SetAppAmbientCapabilities(property, extAmbientCaps);
        APPSPAWN_CHECK(!isRet, return -1, "Failed to set ambient");
    }
    if (isDaemonCaps) {
        ret = SetAmbientCapabilities(pl->capsMask);
        APPSPAWN_CHECK(ret == 0, return ret, "SetAmbientCapabilities(daemon) failed: %{public}d", ret);
    }
    return 0;
}

static void InitDebugParams(const AppSpawnMgr *content, const AppSpawningCtx *property)
{
#if defined(__aarch64__) || defined(__x86_64__)
    const char *debugSoPath = "/system/lib64/libhidebug.so";
#else
    const char *debugSoPath = "/system/lib/libhidebug.so";
#endif
    const char *processName = GetProcessName(property);
    APPSPAWN_CHECK(processName != NULL, return, "Can not get process name");

    bool isRet = access(debugSoPath, F_OK) != 0;
    APPSPAWN_CHECK(!isRet, return,
        "access failed, errno: %{public}d debugSoPath: %{public}s", errno, debugSoPath);

    void *handle = dlopen(debugSoPath, RTLD_LAZY);
    APPSPAWN_CHECK(handle != NULL, return, "Failed to dlopen libhidebug.so errno: %{public}s", dlerror());

    bool (*initParam)(const char *name);
    initParam = (bool (*)(const char *name))dlsym(handle, "InitEnvironmentParam");
    APPSPAWN_CHECK(initParam != NULL, dlclose(handle);
        return, "Failed to dlsym errno: %{public}s", dlerror());
    (*initParam)(processName);
    dlclose(handle);
}

static void ClearEnvironment(const AppSpawnMgr *content, const AppSpawningCtx *property)
{
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    sigaddset(&mask, SIGTERM);
    sigprocmask(SIG_UNBLOCK, &mask, NULL);
    // close child fd
    AppSpawningCtx *ctx = (AppSpawningCtx *)property;
    close(ctx->forkCtx.fd[0]);
    ctx->forkCtx.fd[0] = -1;
    return;
}

#ifdef CODE_SIGNATURE_ENABLE
static char *GetProvisionType(const AppSpawningCtx *property, uint32_t *len)
{
    char *provisionType = GetAppPropertyExt(property, MSG_EXT_NAME_PROVISION_TYPE, len);
    if (provisionType == NULL) {
        APPSPAWN_LOGE("get provision type failed, defaut is %{public}s", PROVISION_TYPE_DEBUG);
        return PROVISION_TYPE_DEBUG;
    }
    return provisionType;
}

static char *GetXpmDefaultInfo(const AppSpawningCtx *property, const char *name, uint32_t *len,
    const char *defaultValue, const char *logName)
{
    char *value = GetAppPropertyExt(property, name, len);
    if (value == NULL) {
        APPSPAWN_LOGE("get %{public}s failed, default is %{public}s", logName, defaultValue);
        return (char *)defaultValue;
    }
    return value;
}

APPSPAWN_STATIC int PreOpenXpmFd(AppSpawnMgr *content, AppSpawningCtx *property)
{
    if (IsNWebSpawnMode(content)) {
        if (g_xpmFd >= 0) {
            close(g_xpmFd);
            g_xpmFd = INVALID_XPM_FD;
        }
        g_xpmFd = open(XPM_DEV_PATH, O_RDWR);
        if (g_xpmFd < 0) {
            APPSPAWN_LOGE("PreOpenXpmFd: failed to open %{public}s, err=%{public}d", XPM_DEV_PATH, errno);
        }
    }
    return 0;
}

APPSPAWN_STATIC int CloseXpmFdArgs(AppSpawnMgr *content, AppSpawningCtx *property)
{
    if (g_xpmFd >= 0) {
        close(g_xpmFd);
        g_xpmFd = INVALID_XPM_FD;
    }
    return 0;
}

APPSPAWN_STATIC int SetNWebXpmConfig(void)
{
    int fd = g_xpmFd;
    g_xpmFd = INVALID_XPM_FD;
    if (fd < 0) {
        APPSPAWN_LOGE("SetXpmConfig: invalid xpm fd=%{public}d", fd);
        return 0;
    }
    unsigned long jitfortEnable = 1;
    int ret = ioctl(fd, XPM_SET_JITFORT_ENABLE, &jitfortEnable);
    if (ret < 0) {
        APPSPAWN_LOGE("SetXpmConfig: ioctl XPM_SET_JITFORT_ENABLE failed, ret=%{public}d err=%{public}d",
                      ret, errno);
    }
    close(fd);
    return 0;
}
#endif

APPSPAWN_STATIC int SetXpmConfig(const AppSpawnMgr *content, const AppSpawningCtx *property)
{
    const SpawnPolicy *pl = ResolvePolicy(property);
    if (!pl->xpmEnable) {
        return 0;
    }
#ifdef CODE_SIGNATURE_ENABLE
    // nwebspawn no permission set xpm config
    if (IsNWebSpawnMode(content)) {
        return SetNWebXpmConfig();
    }

    uint32_t len = 0;
    char *provisionType = GetProvisionType(property, &len);
    char *appSignType = GetXpmDefaultInfo(
        property, MSG_EXT_NAME_APP_SIGN_TYPE, &len, APP_SIGN_TYPE_DEFAULT, "app sign type");
    char *appDistributionType = GetXpmDefaultInfo(property, MSG_EXT_NAME_APP_DISTRIBUTION_TYPE,
        &len, XPM_DISTRIBUTION_STR_NONE, "app distribution type");
    AppSpawnMsgOwnerId *ownerInfo = (AppSpawnMsgOwnerId *)GetAppProperty(property, TLV_OWNER_INFO);
    const char *ownerId = ownerInfo ? ownerInfo->ownerId : NULL;
    char *apiTargetVersionStr = GetAppPropertyExt(property, MSG_EXT_NAME_API_TARGET_VERSION, &len);
    int jitfortEnable = IsJitFortModeOn(property) ? 1 : 0;
    int idType = PROCESS_OWNERID_APP;
    uint32_t *xpmIdType = (uint32_t *)GetAppPropertyExt(property, MSG_EXT_NAME_XPM_ID_TYPE, &len);
    if (xpmIdType != NULL && len == sizeof(uint32_t)) {
        // Use idType from MSG_EXT_NAME_XPM_ID_TYPE ext TLV (set by SPM)
        idType = (int)*xpmIdType;
        APPSPAWN_LOGV("SetXpmConfig: Using idType=%{public}d from XPM_ID_TYPE ext TLV", idType);
    } else if (strcmp(provisionType, PROVISION_TYPE_DEBUG) == 0) {
        idType = PROCESS_OWNERID_DEBUG;
    } else if (ownerInfo == NULL) {
        idType = PROCESS_OWNERID_COMPAT;
    } else if (CheckAppMsgFlagsSet(property, APP_FLAGS_TEMP_JIT)) {
        idType = PROCESS_OWNERID_APP_TEMP_ALLOW;
    }
#ifdef ALLOW_DEBUG_PLATFORM
    bool enableNativeDebug = (strcmp(provisionType, PROVISION_TYPE_DEBUG) != 0) && (ownerInfo != NULL) &&
        !CheckAppMsgFlagsSet(property, APP_FLAGS_TEMP_JIT) &&
        (GetAppSpawnMsgType(property) == MSG_SPAWN_NATIVE_PROCESS);
    APPSPAWN_ONLY_EXPER(enableNativeDebug, idType = PROCESS_OWNERID_DEBUG_PLATFORM);
#endif
    struct XpmInitParam xpmInitParam = XPM_INIT_PARAM_DEFAULT;
    xpmInitParam.enableJitFort = jitfortEnable;
    xpmInitParam.idType = (uint32_t)idType;
    xpmInitParam.withIntrusionDetection = INTRUSION_DETECTION_ON;
    xpmInitParam.ownerId = ownerId;
    xpmInitParam.apiTargetVersionStr = apiTargetVersionStr;
    xpmInitParam.appSignType = appSignType;
    xpmInitParam.appDistributionType = appDistributionType;

    int ret = InitXpmWithParam(&xpmInitParam);
    APPSPAWN_CHECK(ret == 0, return ret, "set xpm region failed: %{public}d", ret);
#endif
    return 0;
}

static bool IsGidInTable(const uint32_t *gidTable, uint32_t count, uint32_t gid)
{
    for (uint32_t i = 0; i < count; i++) {
        if (gidTable[i] == gid) {
            return true;
        }
    }
    return false;
}

APPSPAWN_STATIC void AppendPermGids(const char *permName,
    uint32_t gidTable[], uint32_t *gidCount, uint32_t maxGids)
{
    APPSPAWN_CHECK(permName != NULL && gidCount != NULL, return, "Invalid perm gid args");
    for (size_t j = 0; j < ARRAY_LENGTH(g_permissionAttrMap); j++) {
        if (strcmp(permName, g_permissionAttrMap[j].permissionName) != 0) {
            continue;
        }
        for (uint32_t k = 0; k < g_permissionAttrMap[j].gid.gidCount; k++) {
            uint32_t gid = g_permissionAttrMap[j].gid.gids[k];
            if (IsGidInTable(gidTable, *gidCount, gid)) {
                continue;
            }
            if (*gidCount >= maxGids) {
                APPSPAWN_LOGW("AppendPermGids: gidTable full, skip gid %{public}u for %{public}s",
                    gid, permName);
                break;
            }
            gidTable[(*gidCount)++] = gid;
        }
        break;
    }
}

APPSPAWN_STATIC void GetExtPermGids(const AppSpawningCtx *property,
    uint32_t gidTable[], uint32_t *gidCount, uint32_t maxGids)
{
    APPSPAWN_CHECK_ONLY_EXPER(property != NULL && gidCount != NULL, return);
    uint32_t size = 0;
    char *extInfo = (char *)(GetAppSpawnMsgExtInfo(property->message,
        MSG_EXT_NAME_JIT_PERMISSIONS, &size));
    APPSPAWN_CHECK_ONLY_EXPER(size != 0 && extInfo != NULL, return);
    APPSPAWN_LOGV("GetExtPermGids: %{public}s", extInfo);
    cJSON *extInfoJson = cJSON_Parse(extInfo);
    APPSPAWN_CHECK(extInfoJson != NULL, return,
        "GetExtPermGids: Invalid ext info for %{public}s", MSG_EXT_NAME_JIT_PERMISSIONS);

    cJSON *permissionsArray = cJSON_GetObjectItemCaseSensitive(extInfoJson, "permissions");
    if (permissionsArray == NULL || !cJSON_IsArray(permissionsArray)) {
        cJSON_Delete(extInfoJson);
        return;
    }
    int count = cJSON_GetArraySize(permissionsArray);
    for (int i = 0; i < count; i++) {
        if (*gidCount >= maxGids) {
            break;
        }
        cJSON *permItem = cJSON_GetArrayItem(permissionsArray, i);
        APPSPAWN_CHECK_ONLY_EXPER(permItem != NULL && permItem->child != NULL, continue);
        AppendPermGids(permItem->child->string, gidTable, gidCount, maxGids);
    }
    cJSON_Delete(extInfoJson);
}

/*
 * @brief Compatibility for the caller not passing appUid: fallback to uid when appUid is 0.
 *        Invalid non-zero values are rejected by SetAppUidGid, not fixed here.
 */

APPSPAWN_STATIC int NormalizeDacAppUid(AppSpawnMgr *content, AppSpawningCtx *property)
{
    UNUSED(content);
    AppSpawnMsgDacInfo *dacInfo = (AppSpawnMsgDacInfo *)GetAppProperty(property, TLV_DAC_INFO);
    if (dacInfo != NULL && dacInfo->appUid == 0) {
        APPSPAWN_LOGI("NormalizeDacAppUid: appUid not set, fallback to uid=%{public}u for %{public}s",
            dacInfo->uid, GetProcessName(property));
        dacInfo->appUid = dacInfo->uid;
    }
    return 0;
}

static bool IsValidDacInfo(const AppSpawningCtx *property, const AppDacInfo *dacInfo)
{
    uint32_t minUid = IsShareUidApp(property) ? MIN_VALID_SHARED_UID : MIN_VALID_APP_UID;
    uint32_t minGid = IsShareUidApp(property) ? MIN_VALID_SHARED_GID : MIN_VALID_APP_GID;
    return (dacInfo->appUid >= MIN_VALID_APP_UID && dacInfo->appUid < UINT32_MAX) &&
        (dacInfo->uid >= minUid && dacInfo->uid < UINT32_MAX) &&
        (dacInfo->gid >= minGid && dacInfo->gid < UINT32_MAX) &&
        (dacInfo->gidCount <= APP_MAX_GIDS);
}

APPSPAWN_STATIC int SetAppUidGid(const AppSpawnMgr *content, const AppSpawningCtx *property)
{
    const char *processName = GetProcessName(property);
    APPSPAWN_CHECK(processName != NULL, return APPSPAWN_TLV_NONE, "Can not get process name");
    AppSpawnMsgDacInfo *dacInfo = (AppSpawnMsgDacInfo *)GetAppProperty(property, TLV_DAC_INFO);
    APPSPAWN_CHECK(dacInfo != NULL, return APPSPAWN_TLV_NONE,
        "No tlv %{public}d in msg %{public}s", TLV_DAC_INFO, processName);
    APPSPAWN_CHECK(IsValidDacInfo(property, dacInfo),
#ifdef APPSPAWN_HISYSEVENT
        ReportSpawnChildProcessFail(processName, ERR_APPSPAWN_MSG_PARAM_INVALID, APPSPAWN_MSG_INVALID);
#endif
        return APPSPAWN_MSG_INVALID,
        "appUid %{public}u uid %{public}u or gid %{public}u gidCount %{public}u is invalid",
        dacInfo->appUid, dacInfo->uid, dacInfo->gid, dacInfo->gidCount);

    bool creatingInstance = IsSubspawnInstanceCreate(content, property);
    if (IsSubSpawnMode(content) && dacInfo->uid != getuid()) {
        uint32_t modUser = dacInfo->uid % UID_BASE;
        APPSPAWN_CHECK(getuid() / UID_BASE == dacInfo->uid / UID_BASE && modUser <= MAX_ISOLATED_UID &&
            modUser >= MIN_ISOLATED_UID,
            return APPSPAWN_MSG_INVALID, "Subspawn uid %{public}u is outside the isolated range", dacInfo->uid);
    }
    // append gids configured per-permission (gated same as cap path)
    if (!creatingInstance && NeedExtPerm(content, property)) {  // SUBSPAWN cerating
        GetExtPermGids(property, dacInfo->gidTable, &dacInfo->gidCount, APP_MAX_GIDS);
    }

    // set gids
    int ret = creatingInstance ? setgroups(0, NULL) :
        setgroups(dacInfo->gidCount, (const gid_t *)(&dacInfo->gidTable[0]));
    APPSPAWN_CHECK(ret == 0, return errno,
        "setgroups failed: %{public}d, gids.size=%{public}u", errno, dacInfo->gidCount);

    const SpawnPolicy *pl = ResolvePolicy(property);
    if (pl->uidFrom == POLICY_SRC_FIXED) {
        // init/services/modules/seccomp/seccomp_policy/spawn.seccomp.policy
        if (pl->uid != getuid() || pl->gid != getgid()) {
            APPSPAWN_LOGE("daemon uid/gid(%{public}u/%{public}u) differs from appspawn identity, "
                "not supported by spawn.seccomp.policy", pl->uid, pl->gid);
            return APPSPAWN_ARG_INVALID;
        }
    }
    if (pl->uidFrom == POLICY_SRC_TLV_DAC) {
        // set gid
        ret = setresgid(dacInfo->gid, dacInfo->gid, dacInfo->gid);
        APPSPAWN_CHECK(ret == 0, return errno, "setgid(%{public}u) failed: %{public}d", dacInfo->gid, errno);
    }

    StartAppspawnTrace("SetSeccompFilter");
    ret = SetSeccompFilter(content, property);
    FinishAppspawnTrace();
    APPSPAWN_CHECK(ret == 0, return ret, "Failed to set setSeccompFilter");

    if (pl->uidFrom == POLICY_SRC_TLV_DAC) {
        /* If the effective user ID is changed from 0 to nonzero,
        * then all capabilities are cleared from the effective set
        */
        ret = setresuid(dacInfo->uid, dacInfo->uid, dacInfo->uid);
        APPSPAWN_CHECK(ret == 0, return errno, "setuid(%{public}u) failed: %{public}d", dacInfo->uid, errno);
    }

    if (creatingInstance) {
        return 0;
    }

    char *userIdStr = (char *)GetAppSpawnMsgExtInfo(property->message, MSG_EXT_NAME_USERID, NULL);
    if (userIdStr != NULL) {
        APPSPAWN_LOGV("Set userId to %{public}s for process %{public}s", userIdStr, processName);
        ret = SetUserId(userIdStr);
        APPSPAWN_CHECK_ONLY_LOGW(ret == 0, "SetUserId(%{public}s) failed", userIdStr);
    }

    if (!IsSubSpawnMode(content)) {
        // Set appUid to kernel after setresuid.
        ret = SetAppUid(dacInfo->appUid);
        APPSPAWN_CHECK_ONLY_LOGW(ret == 0, "SetAppUid(%{public}u) failed", dacInfo->appUid);
    }

    /* The setenv operation should be performed after the final SetProcessName. This is because the HiLog module
     * uses the HAP_DEBUGGABLE env as the basis for determining whether the application process name has been set.
     */
    if ((CheckAppMsgFlagsSet(property, APP_FLAGS_DEBUGGABLE) || property->allowDumpable) &&
         IsDeveloperModeOn(property)) {
        setenv("HAP_DEBUGGABLE", "true", 1);
        if (prctl(PR_SET_DUMPABLE, 1, 0, 0, 0) == -1) {
            APPSPAWN_LOGE("Failed to set app dumpable: %{public}s", strerror(errno));
        }
    } else {
        setenv("HAP_DEBUGGABLE", "false", 1);
    }
    return 0;
}

APPSPAWN_STATIC int SetAppAgentId(AppSpawnMgr *content, AppSpawningCtx *property)
{
    if (!IsNoShareFsEnable()) {
        return 0;
    }
    if (!IsAppSpawnMode(content) && !IsNativeSpawnMode(content)) {
        return 0;
    }
    SetAgentIdFromMsg(property);
    return 0;
}

APPSPAWN_STATIC int SetAppProductivityFlag(AppSpawnMgr *content, AppSpawningCtx *property)
{
    if (!IsNoShareFsEnable()) {
        return 0;
    }
    if (!IsAppSpawnMode(content)) {
        return 0;
    }
    // The subspawn instance create path execs the subspawn server, not the app process.
    if (IsSubspawnInstanceCreate(content, property)) {
        return 0;
    }
    SetProductivityFlagFromMsg(property);
    return 0;
}

#ifndef APPSPAWN_CHANGE_SCHED_ENABLE
typedef struct TaskConfig {
    pid_t pid;
    int32_t value;
} TaskConfig;

#define QOS_CTRL_SET_QOS_PROC_THREAD _IOWR('q', 2, struct TaskConfig)
#define QOS_LEVEL                    7

static void SetProcessQos(void)
{
    int fd = open("/dev/qos_sched_ctrl", O_RDWR | O_CLOEXEC);
    APPSPAWN_CHECK(fd >= 0, return, "Failed to open qos_sched_ctrl file, errno: %{public}d", errno);

    pid_t currPid = getpid();
    APPSPAWN_CHECK(currPid > 0, close(fd);
        return, "Failed to get current pid, errno: %{public}d", errno);

    TaskConfig config = {
        .pid = currPid,
        .value = QOS_LEVEL
    };

    APPSPAWN_CHECK(ioctl(fd, QOS_CTRL_SET_QOS_PROC_THREAD, &config) >= 0, close(fd);
        return, "Failed to set qos proc thread, errno: %{public}d", errno);

    close(fd);
}
#endif

APPSPAWN_STATIC int SetSchedPriority(const AppSpawnMgr *content, const AppSpawningCtx *property)
{
    if (IsSubspawnInstanceCreate(content, property)) {
        return 0;
    }
    const SpawnPolicy *pl = ResolvePolicy(property);
    if (!pl->schedEnable) {
        return 0;  // daemon: no app scheduling
    }
#ifdef APPSPAWN_CHANGE_SCHED_ENABLE
    if (IsAppSpawnMode(content) || IsHybridSpawnMode(content)) {
        struct sched_param param = { 0 };
        param.sched_priority = 0;
        int ret = sched_setscheduler(0, SCHED_OTHER, &param);
        APPSPAWN_CHECK_ONLY_LOG(ret == 0, "UpdateSchedPrio failed ret: %{public}d, %{public}d", ret, errno);
    }
#else
    if (IsAppSpawnMode(content) || IsHybridSpawnMode(content)) {
        struct sched_param param = { 0 };
        param.sched_priority = 1;
        int ret = sched_setscheduler(0, SCHED_FIFO | SCHED_RESET_ON_FORK, &param);
        APPSPAWN_CHECK_ONLY_LOG(ret == 0, "UpdateSchedPrio failed ret: %{public}d, %{public}d", ret, errno);
        SetProcessQos();
    }
#endif
    return 0;
}

APPSPAWN_STATIC int32_t SetFileDescriptors(const AppSpawnMgr *content, const AppSpawningCtx *property)
{
    const SpawnPolicy *pl = ResolvePolicy(property);
    if (!pl->setFileDescriptors) {
        return 0;
    }
    // The body re-points stdin/stdout/stderr of the calling process, so unit tests compile it only
    // when they opt in (APPSPAWN_TEST_SET_FILE_DESCRIPTORS) and call it in a forked child.
#if !defined(APPSPAWN_TEST) || defined(APPSPAWN_TEST_SET_FILE_DESCRIPTORS)
    // redirect stdin stdout stderr to /dev/null
    int devNullFd = open(DEVICE_NULL_STR, O_RDWR);
    if (devNullFd == -1) {
        APPSPAWN_LOGE("open dev_null error: %{public}d", errno);
        return (-errno);
    }

    int32_t ret = 0;
    // stdin
    if (dup2(devNullFd, STDIN_FILENO) == -1) {
        APPSPAWN_LOGE("dup2 STDIN error: %{public}d", errno);
        ret = -errno;
    } else if (dup2(devNullFd, STDOUT_FILENO) == -1) {
        // stdout
        APPSPAWN_LOGE("dup2 STDOUT error: %{public}d", errno);
        ret = -errno;
    } else if (dup2(devNullFd, STDERR_FILENO) == -1) {
        // stderr
        APPSPAWN_LOGE("dup2 STDERR error: %{public}d", errno);
        ret = -errno;
    }

    // close devNullFd on both success and failure paths to avoid fd leak
    if (devNullFd > STDERR_FILENO) {
        close(devNullFd);
    }
    return ret;
#else
    return 0;
#endif
}

static int32_t CheckTraceStatus(void)
{
    int fd = open("/proc/self/status", O_RDONLY);
    APPSPAWN_CHECK(fd >= 0, return errno, "Failed to open /proc/self/status error: %{public}d", errno);

    char data[1024] = {0};  // 1024 is data length
    ssize_t dataNum = read(fd, data, sizeof(data) - 1);
    (void)close(fd);
    APPSPAWN_CHECK(dataNum > 0, return -1, "Failed to read file /proc/self/status error: %{public}d", errno);

    const char *tracerPid = "TracerPid:\t";
    data[dataNum] = '\0';
    char *traceStr = strstr(data, tracerPid);
    APPSPAWN_CHECK(traceStr != NULL, return -1, "Not found %{public}s", tracerPid);

    char *separator = strchr(traceStr, '\n');
    APPSPAWN_CHECK(separator != NULL, return -1, "Not found %{public}s", "\n");

    int len = separator - traceStr - strlen(tracerPid);
    char pid = *(traceStr + strlen(tracerPid));
    if (len > 1 || pid != '0') {
        return 0;
    }
    return -1;
}

static int32_t WaitForDebugger(const AppSpawningCtx *property)
{
    // wait for debugger only debugging is required and process is debuggable
    if (CheckAppMsgFlagsSet(property, APP_FLAGS_NATIVEDEBUG) && CheckAppMsgFlagsSet(property, APP_FLAGS_DEBUGGABLE)) {
        uint32_t count = 0;
        while (CheckTraceStatus() != 0) {
#ifndef APPSPAWN_TEST
            usleep(1000 * 100);  // sleep 1000 * 100 microsecond
#else
            if (count > 0) {
                break;
            }
#endif
            count++;
            // remind users to connect to the debugger every 60 * 10 times
            if (count % (10 * 60) == 0) {
                count = 0;
                APPSPAWN_LOGI("wait for debugger, please attach the process");
            }
        }
    }
    return 0;
}

static int SpawnSetPreInstalledFlag(AppSpawningCtx *property)
{
    const SpawnPolicy *pl = ResolvePolicy(property);
    if (pl->uidFrom == POLICY_SRC_FIXED) {
        return 0;  // daemon: no pre-installed flag
    }
    AppSpawnMsgDomainInfo *msgDomainInfo = (AppSpawnMsgDomainInfo *)GetAppProperty(property, TLV_DOMAIN_INFO);
    APPSPAWN_CHECK(msgDomainInfo != NULL, return APPSPAWN_TLV_NONE, "No domain info in req from %{public}s",
                   GetProcessName(property));
    if ((msgDomainInfo->hapFlags & PREINSTALLED_HAP_FLAG) != 0) {
        int ret = SetAppSpawnMsgFlag(property->message, TLV_MSG_FLAGS, APP_FLAGS_PRE_INSTALLED_HAP);
        if (ret != 0) {
            APPSPAWN_LOGE("Set appspawn msg flag failed");
            return ret;
        }
    }
    return 0;
}

static int SpawnInitSpawningEnv(AppSpawnMgr *content, AppSpawningCtx *property)
{
    APPSPAWN_LOGV("Spawning: clear env");
    int ret = SetProcessName(content, property);
    APPSPAWN_CHECK_ONLY_EXPER(ret == 0, return ret);
    // close socket id and signal for child
    ClearEnvironment(content, property);

    ResetParamSecurityLabel();

    ret = SetAppAccessToken(content, property);
    APPSPAWN_CHECK_ONLY_EXPER(ret == 0, return ret);

    ret = SpawnSetPreInstalledFlag(property);
    APPSPAWN_CHECK_ONLY_EXPER(ret == 0, return ret);
    return 0;
}

static int SpawnInitSubspawnEnv(AppSpawnMgr *content, AppSpawningCtx *property)
{
    // PrepareInstanceChild must run before any token, sandbox or privilege setup.
    APPSPAWN_CHECK(IsSubspawnInstanceCreate(content, property) &&
        property->subspawnFds[SUBSPAWN_MEM_FD_INDEX] >= 0 && property->subspawnFds[SUBSPAWN_PIPE_FD_INDEX] >= 0 &&
        property->subspawnFds[SUBSPAWN_LISTEN_FD_INDEX] >= 0 &&
        property->subspawnFds[SUBSPAWN_PIPE_FD_INDEX] == property->forkCtx.fd[1],
        return APPSPAWN_SUBSPAWN_PRESET_FAILED, "Subspawn bootstrap descriptors were not prepared");
    return SpawnInitSpawningEnv(content, property);
}

APPSPAWN_STATIC int SpawnSetAppEnv(AppSpawnMgr *content, AppSpawningCtx *property)
{
    APPSPAWN_LOGV("Spawning: set appEnv");
    // Order: InitAppCommonEnv (USER var) → SetUserLevelEnvConfig (per-user
    // appenv.conf) → SetEnvInfo (per-app AppEnv JSON, overrides user-level).
    // envEnable policy gate is shared by all three steps: when the policy
    // disables env (e.g. daemon-owned), skip the whole chain. Before
    // InitAppCommonEnv was lifted out of SetEnvInfo it sat behind this same
    // gate (SetEnvInfo checked envEnable, then ran InitAppCommonEnv), so
    // restoring the gate here preserves pre-refactor behavior.
    // SetUserLevelEnvConfig and SetEnvInfo keep their own additional guards
    // (IsAppSpawnMode / APP_FLAGS_CUSTOM_SANDBOX / AppEnv JSON presence).
    const SpawnPolicy *pl = ResolvePolicy(property);
    if (!pl->envEnable) {
        return 0;
    }
    InitAppCommonEnv(property);
#ifdef CUSTOM_SANDBOX
    SetUserLevelEnvConfig(content, property);
#endif
    int ret = SetEnvInfo(content, property);
    APPSPAWN_CHECK_ONLY_EXPER(ret == 0, return ret);
    return 0;
}

static int SpawnEnableCache(AppSpawnMgr *content, AppSpawningCtx *property)
{
    APPSPAWN_LOGV("Spawning: enable cache for app process");
    // enable cache for app process
    mallopt(M_OHOS_CONFIG, M_TCACHE_PERFORMANCE_MODE);
    mallopt(M_OHOS_CONFIG, M_ENABLE_OPT_TCACHE);
    mallopt(M_SET_THREAD_CACHE, M_THREAD_CACHE_ENABLE);
    mallopt(M_DELAYED_FREE, M_DELAYED_FREE_ENABLE);

    int ret = SetInternetPermission(property);
    APPSPAWN_CHECK_ONLY_EXPER(ret == 0, return ret);
    return ret;
}

static void SpawnLoadSilk(const AppSpawnMgr *content, const AppSpawningCtx *property)
{
    if (IsSubspawnInstanceCreate(content, property) || IsSubSpawnMode(content)) {
        APPSPAWN_LOGV("SpawnLoadSilk: subspawn create or SubSpawnMode not support");
        return;
    }
    const SpawnPolicy *pl = ResolvePolicy(property);
    if (!pl->silkEnable) {
        return;  // daemon: no silk
    }
    const char *processName = GetBundleName(property);
    APPSPAWN_CHECK(processName != NULL, return, "Can not get bundle name");
    (void)LoadSilkLibrary(processName);
}

#ifdef APPSPAWN_HITRACE_OPTION
APPSPAWN_STATIC int FilterAppSpawnTrace(AppSpawnMgr *content, AppSpawningCtx *property)
{
    const char *processName = GetProcessName(property);
    if (processName != NULL) {
        pid_t pid = getpid();
        APPSPAWN_LOGV("processName: %{public}s pid: %{public}d", processName, pid);
        FilterAppTrace(processName, pid);
    } else {
        APPSPAWN_LOGI("processName is NULL");
    }

    return 0;
}
#endif

static int SpawnSetProperties(AppSpawnMgr *content, AppSpawningCtx *property)
{
    APPSPAWN_LOGV("Spawning: set child property");
    SpawnLoadSilk(content, property);
    (void)umask(DEFAULT_UMASK);
    int ret = SetKeepCapabilities(content, property);
    APPSPAWN_CHECK_ONLY_EXPER(ret == 0, return ret);
    ret = SetXpmConfig(content, property);
    APPSPAWN_CHECK_ONLY_EXPER(ret == 0, return ret);

    ret = SetProcessName(content, property);
    APPSPAWN_CHECK_ONLY_EXPER(ret == 0, return ret);

    ret = SetSchedPriority(content, property);
    APPSPAWN_CHECK_ONLY_EXPER(ret == 0, return ret);

    ret = SetAppUidGid(content, property);
    APPSPAWN_CHECK_ONLY_EXPER(ret == 0, return ret);

    ret = SetAppAgentId(content, property);
    APPSPAWN_CHECK_ONLY_EXPER(ret == 0, return ret);

    ret = SetAppProductivityFlag(content, property);
    APPSPAWN_CHECK_ONLY_EXPER(ret == 0, return ret);

    ret = SetFileDescriptors(content, property);
    APPSPAWN_CHECK_ONLY_EXPER(ret == 0, return ret);

    ret = SetAppCapabilities(content, property);
    APPSPAWN_CHECK_ONLY_EXPER(ret == 0, return ret);

    StartAppspawnTrace("SetAppSelinuxCon");
    ret = SetAppSelinuxCon(content, property);
    FinishAppspawnTrace();
    APPSPAWN_CHECK_ONLY_EXPER(ret == 0, return ret);

    /* WaitForDebugger and InitSecCompClientEnhance are required on both
       subspawn CREATE and in-instance FORK paths. */
    ret = WaitForDebugger(property);
    APPSPAWN_CHECK_ONLY_EXPER(ret == 0, return ret);

    APPSPAWN_ONLY_EXPER(GetAppSpawnMsgType(property) == MSG_SPAWN_NATIVE_PROCESS, return 0);
#ifdef SECURITY_COMPONENT_ENABLE
    StartAppspawnTrace("InitSecCompClientEnhance");
    InitSecCompClientEnhance();
    FinishAppspawnTrace();
#endif
    return 0;
}

static int PreLoadSetSeccompFilter(AppSpawnMgr *content)
{
    // The CREATE child already installed the dedicated subspawn policy.
    if (IsSubSpawnMode(content)) {
        return 0;
    }
    // set uid gid filetr
    int ret = SetUidGidFilter(content);
    APPSPAWN_CHECK_ONLY_EXPER(ret == 0, return ret);
    return ret;
}

static int SpawnComplete(AppSpawnMgr *content, AppSpawningCtx *property)
{
    InitDebugParams(content, property);
    return 0;
}

static int SpawnGetSpawningFlag(AppSpawnMgr *content, AppSpawningCtx *property)
{
    APPSPAWN_LOGV("Spawning: prepare app %{public}s", GetProcessName(property));
    const SpawnPolicy *pl = ResolvePolicy(property);
    if (pl->uidFrom == POLICY_SRC_FIXED) {
        property->client.flags &= ~APP_COLD_START;
        property->client.flags |= content->flags;
        return 0;
    }
    if (CheckAppMsgFlagsSet(property, APP_FLAGS_COLD_BOOT)) {
        // check cold start
        property->client.flags |= CheckEnabled("startup.appspawn.cold.boot", "true") ? APP_COLD_START : 0;
    }
    if (CheckAppMsgFlagsSet(property, APP_FLAGS_BEGETCTL_BOOT)) {
       // Start app from begetctl for debugging.
        property->client.flags |=  APP_BEGETCTL_BOOT;
        APPSPAWN_LOGI("Spawning: prepare app %{public}s, start from begetctl", GetProcessName(property));
    }
    property->client.flags |= content->flags;
    return 0;
}

// Create per-user appenv dir (deviceinfo-owned) for the SA to write appenv.conf.
// Compiled only for PC products (CUSTOM_SANDBOX); non-PC skip this hook.
#ifdef CUSTOM_SANDBOX
#define APPENV_DIR_USERID_MAX_LEN 16
#define APPENV_DIR_DEDUPE_CAP 8
static const char *g_appenvDirPrefix = "/data/service/el1/";
static const char *g_appenvDirSuffix = "/appenv";
static const mode_t APPENV_DIR_MODE = 0755;
static const uid_t APPENV_DIR_OWNER_UID = 1102;  // deviceinfo
static const gid_t APPENV_DIR_OWNER_GID = 1102;  // deviceinfo

APPSPAWN_STATIC int SpawnEnsureAppenvDir(AppSpawnMgr *content, AppSpawningCtx *property)
{
    if (!IsAppSpawnMode(content)) {
        return 0;
    }
    char *userIdStr = (char *)GetAppSpawnMsgExtInfo(property->message, MSG_EXT_NAME_USERID, NULL);
    if (userIdStr == NULL || userIdStr[0] == '\0') {
        APPSPAWN_LOGW("SpawnEnsureAppenvDir: userId is null, skip");
        return 0;
    }
    // dedupe: scan process-level static array (PRE_FORK is serial, no lock needed)
    static char createdUserIds[APPENV_DIR_DEDUPE_CAP][APPENV_DIR_USERID_MAX_LEN + 1] = {0};
    static int createdCount = 0;
    for (int i = 0; i < createdCount; i++) {
        APPSPAWN_ONLY_EXPER(strcmp(createdUserIds[i], userIdStr) == 0, return 0);
    }
    char dirPath[PATH_MAX] = {0};
    int len = snprintf_s(dirPath, sizeof(dirPath), sizeof(dirPath) - 1, "%s%s%s",
        g_appenvDirPrefix, userIdStr, g_appenvDirSuffix);
    APPSPAWN_CHECK(len > 0 && (size_t)len < sizeof(dirPath), return 0,
        "SpawnEnsureAppenvDir: path too long for userId %{public}s", userIdStr);
    // mkdir (EEXIST ok if a prior boot/restorecon created it); mode is enforced
    // by mkdir's mode arg + process umask, no redundant chmod needed. Then
    // restorecon (relabel to file_contexts-matched type, no-op if no rule),
    // then chown to deviceinfo:deviceinfo. Order: mkdir → restorecon → chown
    // — relabel must happen before chown so chown's label-affecting op (if any)
    // doesn't race with restorecon.
    if (mkdir(dirPath, APPENV_DIR_MODE) != 0 && errno != EEXIST) {
        APPSPAWN_LOGE("SpawnEnsureAppenvDir: mkdir %{public}s failed: %{public}d", dirPath, errno);
        return 0;
    }
#ifdef WITH_SELINUX
    APPSPAWN_CHECK_ONLY_LOGW(Restorecon(dirPath) == 0,
        "SpawnEnsureAppenvDir: Restorecon %{public}s failed: %{public}d", dirPath, errno);
#endif
    APPSPAWN_CHECK_ONLY_LOGW(chown(dirPath, APPENV_DIR_OWNER_UID, APPENV_DIR_OWNER_GID) == 0,
        "SpawnEnsureAppenvDir: chown %{public}s failed: %{public}d", dirPath, errno);
    APPSPAWN_LOGI("SpawnEnsureAppenvDir: ensured %{public}s (mode 0755, owner deviceinfo:deviceinfo)", dirPath);
    if (createdCount < APPENV_DIR_DEDUPE_CAP) {
        int copied = snprintf_s(createdUserIds[createdCount], sizeof(createdUserIds[createdCount]),
            sizeof(createdUserIds[createdCount]) - 1, "%s", userIdStr);
        if (copied > 0) {
            createdCount++;
        }
    }
    return 0;
}
#endif // CUSTOM_SANDBOX

static int SpawnLoadConfig(AppSpawnMgr *content)
{
    LoadSilkConfig();
    // init flags that will not change until next reboot
    content->flags |= CheckEnabled("const.security.developermode.state", "true") ? APP_DEVELOPER_MODE : 0;
    content->flags |= CheckEnabled("persist.security.jitfort.disabled", "true") ? 0 : APP_JITFORT_MODE;
    bool noShareFs = CheckEnabled("const.startup.appspawn_support_nosharefs.enable", "true");
    SetNoShareFsEnable(noShareFs);
    return 0;
}

static int SpawnLoadSeLinuxConfig(AppSpawnMgr *content)
{
    int ret = LoadSeLinuxConfig();
    APPSPAWN_CHECK_LOGV(ret == 0, return -1, "Failed to load selinux config");
    return 0;
}

static int CloseFdArgs(AppSpawnMgr *content, AppSpawningCtx *property)
{
    APPSPAWN_CHECK(property != NULL && property->message != NULL
        && property->message->connection != NULL,
        return -1, "Get connection info failed");
    int fdCount = property->message->connection->receiverCtx.fdCount;
    int *fds = property->message->connection->receiverCtx.fds;
    if (fds != NULL && fdCount > 0) {
        for (int i = 0; i < fdCount; i++) {
            if (fds[i] > 0) {
                close(fds[i]);
                fds[i] = -1;
            }
        }
    }
    property->message->connection->receiverCtx.fdCount = 0;
    return 0;
}

APPSPAWN_STATIC int SetFdEnv(AppSpawnMgr *content, AppSpawningCtx *property)
{
    APPSPAWN_CHECK_ONLY_EXPER(property != NULL, return -1);
    APPSPAWN_CHECK_ONLY_EXPER(!property->isPrefork, return 0);
    AppSpawnMsgNode *message = property->message;
    APPSPAWN_CHECK_ONLY_EXPER(message != NULL && message->buffer != NULL && message->connection != NULL, return -1);
    APPSPAWN_CHECK_ONLY_EXPER(message->tlvOffset != NULL, return -1);
    int findFdIndex = 0;
    AppSpawnMsgReceiverCtx recvCtx = message->connection->receiverCtx;
    APPSPAWN_CHECK_LOGV(recvCtx.fds != NULL && recvCtx.fdCount > 0, return 0,
        "no need set fd info %{public}d, %{public}d", recvCtx.fds != NULL, recvCtx.fdCount);
    char keyBuffer[APP_FDNAME_MAXLEN + sizeof(APP_FDENV_PREFIX)];
    char value[sizeof(int)];

    for (uint32_t index = TLV_MAX; index < (TLV_MAX + message->tlvCount); index++) {
        if (message->tlvOffset[index] == INVALID_OFFSET) {
            return -1;
        }
        uint8_t *data = message->buffer + message->tlvOffset[index];
        if (((AppSpawnTlv *)data)->tlvType != TLV_MAX) {
            continue;
        }
        AppSpawnTlvExt *tlv = (AppSpawnTlvExt *)data;
        if (strcmp(tlv->tlvName, MSG_EXT_NAME_APP_FD) != 0) {
            continue;
        }
        APPSPAWN_CHECK(findFdIndex < recvCtx.fdCount && recvCtx.fds[findFdIndex] > 0, return -1,
            "check set env args failed %{public}d, %{public}d, %{public}d",
            findFdIndex, recvCtx.fdCount, recvCtx.fds[findFdIndex]);
        APPSPAWN_CHECK(snprintf_s(keyBuffer, sizeof(keyBuffer), sizeof(keyBuffer) - 1, APP_FDENV_PREFIX"%s",
            data + sizeof(AppSpawnTlvExt)) >= 0, return -1, "failed print env key %{public}d", errno);
        APPSPAWN_CHECK(snprintf_s(value, sizeof(value), sizeof(value) - 1,
            "%d", recvCtx.fds[findFdIndex++]) >= 0, return -1, "failed print env key %{public}d", errno);
        int ret = setenv(keyBuffer, value, 1);
        APPSPAWN_CHECK(ret == 0, return -1, "failed setenv %{public}s, %{public}s", keyBuffer, value);
        if (findFdIndex >= recvCtx.fdCount) {
            break;
        }
    }
    return 0;
}

APPSPAWN_STATIC int RecordStartTime(AppSpawnMgr *content, AppSpawningCtx *property)
{
    struct timespec ts;
    int ret = clock_gettime(CLOCK_MONOTONIC, &ts);
    APPSPAWN_CHECK(ret == 0, return 0, "clock_gettime failed %{public}d,%{public}d", ret, errno);
    long long startTime = (ts.tv_sec * 1000LL) + (ts.tv_nsec / 1000000);
    char timeChar[32];
    ret = snprintf_s(timeChar, sizeof(timeChar), sizeof(timeChar) - 1, "%lld", startTime);
    APPSPAWN_CHECK(ret > 0, return 0, "failed to snprintf_s %{public}d,%{public}d", ret, errno);
    ret = setenv(PROCESS_START_TIME_ENV, timeChar, 1);
    APPSPAWN_CHECK_ONLY_LOG(ret == 0, "set env failed %{public}d,%{public}d", ret, errno);
    return 0;
}

enum {
    SUBSPAWN_CAP_WORD_BITS = 32,
    SUBSPAWN_CAP_WORDS = 2,
};

MODULE_CONSTRUCTOR(void)
{
    APPSPAWN_LOGV("Load common module ...");
    AddPreloadHook(HOOK_PRIO_COMMON, PreLoadSetSeccompFilter);
    AddPreloadHook(HOOK_PRIO_COMMON, SpawnLoadConfig);
    AddPreloadHook(HOOK_PRIO_COMMON, SpawnLoadSeLinuxConfig);

    // Normalize appUid before the SPM rebuild hook; the image process path
    // only runs BOOT_IMG hooks, so register on both stages. The uninstall
    // debug sandbox path only runs UNINSTALL hooks and carries appUid=0,
    // so register there as well.
    AddAppSpawnHook(STAGE_PARENT_MSG_DECODE, HOOK_PRIO_HIGHEST - 1, NormalizeDacAppUid);
    AddAppSpawnHook(STAGE_PARENT_BOOT_IMG, HOOK_PRIO_HIGHEST - 1, NormalizeDacAppUid);
    AddAppSpawnHook(STAGE_PARENT_UNINSTALL, HOOK_PRIO_HIGHEST - 1, NormalizeDacAppUid);

    AddAppSpawnHook(STAGE_PARENT_PRE_FORK, HOOK_PRIO_HIGHEST, SpawnGetSpawningFlag);
#ifdef CUSTOM_SANDBOX
    AddAppSpawnHook(STAGE_PARENT_PRE_FORK, HOOK_PRIO_HIGHEST + 1, SpawnEnsureAppenvDir);
#endif
#ifdef CODE_SIGNATURE_ENABLE
    AddAppSpawnHook(STAGE_PARENT_PRE_FORK, HOOK_PRIO_COMMON, PreOpenXpmFd);
    AddAppSpawnHook(STAGE_SERVER_EXIT, HOOK_PRIO_HIGHEST, CloseXpmFdArgs);
#endif
    AddAppSpawnHook(STAGE_CHILD_PRE_COLDBOOT, HOOK_PRIO_HIGHEST, SpawnInitSpawningEnv);
    AddAppSpawnHook(STAGE_CHILD_PRE_COLDBOOT, HOOK_PRIO_COMMON + 1, SpawnSetAppEnv);
    AddAppSpawnHook(STAGE_CHILD_EXECUTE, HOOK_PRIO_HIGHEST, SpawnEnableCache);
#ifdef APPSPAWN_HITRACE_OPTION
    AddAppSpawnHook(STAGE_CHILD_EXECUTE, HOOK_PRIO_COMMON, FilterAppSpawnTrace);
#endif
    AddAppSpawnHook(STAGE_CHILD_EXECUTE, HOOK_PRIO_PROPERTY, SpawnSetProperties);
    AddAppSpawnHook(STAGE_CHILD_POST_RELY, HOOK_PRIO_HIGHEST, SpawnComplete);
    AddAppSpawnHook(STAGE_PARENT_POST_FORK, HOOK_PRIO_HIGHEST, CloseFdArgs);
    AddAppSpawnHook(STAGE_CHILD_PRE_COLDBOOT, HOOK_PRIO_HIGHEST, SetFdEnv);
    AddAppSpawnHook(STAGE_CHILD_PRE_RUN, HOOK_PRIO_HIGHEST, RecordStartTime);

    AddAppSpawnHook(STAGE_CREATE_SUBSPAWN_PRE_FORK, HOOK_PRIO_HIGHEST + 1, SpawnGetSpawningFlag);
    AddAppSpawnHook(STAGE_CREATE_SUBSPAWN_EXECUTE, HOOK_PRIO_HIGHEST, SpawnInitSubspawnEnv);
    AddAppSpawnHook(STAGE_CREATE_SUBSPAWN_EXECUTE, HOOK_PRIO_HIGHEST + 1, SpawnEnableCache);

#ifdef APPSPAWN_HITRACE_OPTION
    AddAppSpawnHook(STAGE_CREATE_SUBSPAWN_EXECUTE, HOOK_PRIO_COMMON, FilterAppSpawnTrace);
#endif
    AddAppSpawnHook(STAGE_CREATE_SUBSPAWN_EXECUTE, HOOK_PRIO_PROPERTY, SpawnSetProperties);
}
