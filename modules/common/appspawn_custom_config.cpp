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

#include <string>
#include <fstream>
#include <climits>
#include <sys/ioctl.h>
#include <fcntl.h>

#include "securec.h"
#include "appspawn_utils.h"
#include "appspawn_msg.h"
#include "appspawn_hook.h"
#include "appspawn_manager.h"

constexpr const char *ENV_FILE_PATH = "/etc/environment";
constexpr size_t MIN_QUOTED_VALUE_LENGTH = 2; // Minimum length for a quoted value (e.g., "x")
constexpr size_t QUOTE_LENGTH = 1; // Length of a single quote character
constexpr size_t TWO_QUOTE_LENGTH = 2 * QUOTE_LENGTH;
constexpr size_t MAX_ENV_LINE_LENGTH = 4096; // Maximum length for a single line
constexpr size_t MAX_ENV_FILE_LINES = 1000; // Maximum number of lines in the file

APPSPAWN_STATIC std::string_view TrimWhitespaceView(std::string_view str)
{
    const char *ws = " \t\n\r";
    auto start = str.find_first_not_of(ws);
    if (start == std::string::npos) {
        return std::string_view();
    }
    auto end = str.find_last_not_of(ws);
    return std::string_view(str.data() + start, end - start + 1);
}

APPSPAWN_STATIC int32_t ParseEnvLine(const std::string &line, std::string &envName, std::string &envValue)
{
    if (line.length() > MAX_ENV_LINE_LENGTH) {
        APPSPAWN_LOGW("Environment line too long: %{public}zu bytes (max: %{public}zu)",
            line.length(), MAX_ENV_LINE_LENGTH);
        return APPSPAWN_ENV_FILE_FORMAT_ERROR;
    }

    std::string_view lineView(line);
    lineView = TrimWhitespaceView(lineView);
    if (lineView.empty() || lineView[0] == '#') {
        return APPSPAWN_ENV_FILE_EMPTY;
    }

    size_t equalsPos = lineView.find('=');
    if (equalsPos == std::string_view::npos) {
        APPSPAWN_LOGW("Invalid environment variable format: %{public}s (missing '=')", line.c_str());
        return APPSPAWN_ENV_FILE_FORMAT_ERROR;
    }

    std::string_view rawName = lineView.substr(0, equalsPos);
    envName = std::string(TrimWhitespaceView(rawName));
    if (envName.empty()) {
        APPSPAWN_LOGW("Invalid environment variable: empty name");
        return APPSPAWN_ENV_FILE_FORMAT_ERROR;
    }
    std::string_view rawValue = lineView.substr(equalsPos + 1);
    std::string trimmedValue = std::string(TrimWhitespaceView(rawValue));
    size_t valueLen = trimmedValue.length();
    if (valueLen >= MIN_QUOTED_VALUE_LENGTH && (trimmedValue[0] == '"' || trimmedValue[0] == '\'') &&
        trimmedValue[valueLen - 1] == trimmedValue[0]) {
        envValue = trimmedValue.substr(QUOTE_LENGTH, valueLen - TWO_QUOTE_LENGTH);
    } else {
        envValue = trimmedValue;
    }
    return APPSPAWN_OK;
}

APPSPAWN_STATIC int32_t LoadCustomSandboxEnv(const char* envFilePath)
{
    APPSPAWN_CHECK(envFilePath != nullptr, return APPSPAWN_ARG_INVALID, "envFilePath is nullptr.");
    char normalizedPath[PATH_MAX] = {0};
    int savedErrno = 0;
    char *tmpPath = realpath(envFilePath, normalizedPath);
    savedErrno = (tmpPath == nullptr) ? errno : 0;
    APPSPAWN_CHECK(savedErrno != ENOENT, return APPSPAWN_OK, "Environment file %{public}s does not exist.",
        envFilePath);
    APPSPAWN_CHECK(tmpPath, return APPSPAWN_ARG_INVALID, "Failed to normalize path %{public}s, errno: %{public}d",
        envFilePath, savedErrno);

    std::ifstream file(normalizedPath);
    bool isOpen = file.is_open();
    savedErrno = (isOpen == false) ? errno : 0;
    APPSPAWN_CHECK(savedErrno != ENOENT, return APPSPAWN_OK, "Environment file %{public}s does not exist.",
        normalizedPath);
    APPSPAWN_CHECK(isOpen, return APPSPAWN_ENV_FILE_READ_ERROR, "Failed to open %{public}s, errno: %{public}d",
        normalizedPath, savedErrno);

    std::string line;
    std::string envName;
    std::string envValue;
    size_t lineCount = 0;
    while (std::getline(file, line)) {
        if (++lineCount > MAX_ENV_FILE_LINES) {
            APPSPAWN_LOGE("Environment file exceeds maximum line count: %{public}zu (max: %{public}zu)",
                lineCount, MAX_ENV_FILE_LINES);
            return APPSPAWN_ENV_FILE_READ_ERROR;
        }

        int32_t parseRet = ParseEnvLine(line, envName, envValue);
        if (parseRet != APPSPAWN_OK) {
            continue;
        }

        // Set environment variable
        int ret = setenv(envName.c_str(), envValue.c_str(), 1);
        APPSPAWN_CHECK_LOGV(ret == 0, continue, "Failed to setenv %{public}s=%{public}s, errno: %{public}d",
            envName.c_str(), envValue.c_str(), errno);
    }

    APPSPAWN_CHECK(!(file.fail() && !file.eof()), return APPSPAWN_ENV_FILE_READ_ERROR,
        "Error reading %{public}s, errno: %{public}d", normalizedPath, errno);
    return APPSPAWN_OK;
}

APPSPAWN_STATIC int SpawnSetCustomSandboxEnv(AppSpawnMgr *content, AppSpawningCtx *property)
{
    APPSPAWN_LOGV("Spawning: set SpawnSetCustomSandboxEnv.");
    APPSPAWN_CHECK_LOGV(!IsDaemonBinProperty(property), return APPSPAWN_OK,
        "SpawnSetCustomSandboxEnv: skip daemon");
    if (CheckAppMsgFlagsSet(property, APP_FLAGS_CUSTOM_SANDBOX)) {
        int32_t ret = LoadCustomSandboxEnv(ENV_FILE_PATH);
        APPSPAWN_LOGV("Finished LoadCustomSandboxEnv result: %{public}d", ret);
    }
    return APPSPAWN_OK;
}

#define HM_ACCESS_TOKEN_ID_IOCTL_BASE 'A'
enum {
    HM_GET_TOKEN_ID = 1,
    HM_SET_TOKEN_ID,
    HM_GET_FTOKEN_ID,
    HM_SET_FTOKEN_ID,
    HM_ADD_PERMISSION,
    HM_REMOVE_PERMISSION,
    HM_GET_PERMISSION,
    HM_SET_PERMISSION,
    HM_GET_CLOSEST_HAP_TOKENID,
    HM_GET_FAMILY_TOKENIDS,
    HM_GET_BINARY_PERMISSIONS,
    HM_SET_USERID,
    HM_GET_USERID,
    HM_SET_SA_TOKEN_ID,
    HM_GET_USERINFO,
    HM_ADD_SPM_ENTRIES,
    HM_SET_SPM_ENTRIES,
    HM_GET_SPM_ENTRY,
    HM_REMOVE_SPM_ENTRY,
    HM_SET_REFCNT_UID,
    HM_GET_REFCNT_UID,
    HM_SET_REFCNT_TOKENID,
    HM_GET_REFCNT_TOKENID,
    HM_SPM_CLEAN_REFCNT,
    HM_SPM_GET_VERSION,
    HM_SET_HAP_PTOKENID,
    HM_SET_BIN_DECLARED_PERM,
    HM_GET_BIN_DECLARED_PERM,
    HM_GET_ENTERPRISE_SPACE_ID,
    HM_SET_ENTERPRISE_SPACE_ID,
    HM_SET_APPUID = 31,
    HM_GET_APPUID = 32,
    HM_SET_PRODUCTIVITY_FLAG = 38,
    HM_ACCESS_TOKENID_MAX_NR
};

#define ACCESS_TOKENID_SET_USERID _IOW(HM_ACCESS_TOKEN_ID_IOCTL_BASE, HM_SET_USERID, uint32_t)
#define ACCESS_TOKENID_GET_USERID _IOR(HM_ACCESS_TOKEN_ID_IOCTL_BASE, HM_GET_USERID, uint32_t)
#define ACCESS_TOKENID_SET_APPUID _IOW(HM_ACCESS_TOKEN_ID_IOCTL_BASE, HM_SET_APPUID, uint32_t)
#define ACCESS_TOKENID_GET_APPUID _IOR(HM_ACCESS_TOKEN_ID_IOCTL_BASE, HM_GET_APPUID, uint32_t)
#define ACCESS_TOKENID_SET_PRODUCTIVITY_FLAG \
    _IOW(HM_ACCESS_TOKEN_ID_IOCTL_BASE, HM_SET_PRODUCTIVITY_FLAG, uint32_t)

constexpr const char* HDAC_DEV = "/dev/access_token_id";

constexpr const char* HKIDS_DEV = "/dev/hkids";
constexpr int HM_HKIDS_IOCTL_BASE = 'h';

struct HkidsIoctlArg {
    uint32_t moduleId;
    uint32_t cmdId;
    void *cmdArgs;
    uint32_t cmdArgsSize;
};

struct AidsSetAInfoArg {
    uint32_t userid;
    uint64_t appidentifier;
    uint32_t pid;
};

constexpr int HM_HKIDS_CMD_SEC_INIT_APPSPAWN_ID = 0x18;
constexpr int HKIDS_CMD_SEC_EXEC_CMD_ID = 0x04;
constexpr int HKIDS_APPSPAWN_MODULE = 0;
constexpr int AGENTID_CMD_SET_AINFO = 0;

#define HKIDS_CMD_SEC_INIT_APPSPAWN \
    _IOW(HM_HKIDS_IOCTL_BASE, HM_HKIDS_CMD_SEC_INIT_APPSPAWN_ID, struct HkidsIoctlArg)
#define HKIDS_CMD_SEC_EXEC_CMD \
    _IOW(HM_HKIDS_IOCTL_BASE, HKIDS_CMD_SEC_EXEC_CMD_ID, struct HkidsIoctlArg)
#ifdef __cplusplus
extern "C" {
#endif

int SetUserId(char *userIdStr)
{
    APPSPAWN_CHECK(userIdStr != nullptr, return -1, "userIdStr == nullptr.");
    APPSPAWN_LOGV("SetUserId called with userId=%{public}s", userIdStr);
    char *endPtr = nullptr;
    errno = 0;
    const int numberBase = 10;
    long long tmpUserId = strtoll(userIdStr, &endPtr, numberBase);
    APPSPAWN_CHECK(endPtr != userIdStr, return -1,
        "Failed to convert userId string '%s': no valid digits", userIdStr);
    APPSPAWN_CHECK(*endPtr == '\0', return -1,
        "Failed to convert userId string '%s': extra characters '%s'", userIdStr, endPtr);
    APPSPAWN_CHECK(errno != ERANGE, return -1,
        "UserId string '%s' causes long integer overflow/underflow", userIdStr);
    if (tmpUserId < 0 || tmpUserId > UINT32_MAX) {
        APPSPAWN_LOGE("UserId value %lld from string '%s' is out of uint32_t range [0, %u]",
            tmpUserId, userIdStr, UINT32_MAX);
        return -1;
    }

    uint32_t userId = static_cast<uint32_t>(tmpUserId);
    int fdIoctl = open(HDAC_DEV, O_WRONLY);
    APPSPAWN_CHECK(fdIoctl >= 0, return -1,
        "Failed to open %{public}s: %{public}s", HDAC_DEV, strerror(errno));
    int rc = ioctl(fdIoctl, ACCESS_TOKENID_SET_USERID, &userId);
    if (rc < 0) {
        APPSPAWN_LOGE("Failed to set userId=%{public}u: %{public}s", userId, strerror(errno));
    }
    close(fdIoctl);
    return rc;
}

int GetUserId(uint32_t *userId)
{
    APPSPAWN_CHECK(userId != nullptr, return -1, "userId == nullptr.");
    errno = 0;
    int fdIoctl = open(HDAC_DEV, O_RDONLY);
    APPSPAWN_CHECK(fdIoctl >= 0, return -1,
        "Failed to open %{public}s: %{public}s", HDAC_DEV, strerror(errno));
    uint32_t userIdTmp = 0;
    int rc = ioctl(fdIoctl, ACCESS_TOKENID_GET_USERID, &userIdTmp);
    if (rc < 0) {
        close(fdIoctl);
        APPSPAWN_LOGE("Failed to get userId: %{public}s", strerror(errno));
        return -1;
    }
    close(fdIoctl);
    *userId = userIdTmp;
    return rc;
}

static int SetHdacAgentId(uint64_t agentId, uint32_t userId, uint32_t pid)
{
    APPSPAWN_CHECK(agentId > 0 && userId > 0 && pid > 0, return -1, "Invalid agentId or userId or pid");
    APPSPAWN_LOGV("SetHdacAgentId called with agentId=%{public}" PRIu64 " userId=%{public}u pid=%{public}u",
        agentId, userId, pid);
    int fd = open(HKIDS_DEV, O_RDWR | O_CLOEXEC);
    APPSPAWN_CHECK_LOGW(fd >= 0, return -1,
        "Failed to open %{public}s: %{public}s", HKIDS_DEV, strerror(errno));
    if (ioctl(fd, HKIDS_CMD_SEC_INIT_APPSPAWN, nullptr) != 0) {
        APPSPAWN_LOGW("hkids appspawn client init failed: %{public}s", strerror(errno));
        close(fd);
        return -1;
    }
    struct AidsSetAInfoArg ainfo;
    (void)memset_s(&ainfo, sizeof(ainfo), 0, sizeof(ainfo));
    ainfo.userid = userId;
    ainfo.appidentifier = agentId;
    ainfo.pid = pid;
    struct HkidsIoctlArg hkArg;
    (void)memset_s(&hkArg, sizeof(hkArg), 0, sizeof(hkArg));
    hkArg.moduleId = HKIDS_APPSPAWN_MODULE;
    hkArg.cmdId = AGENTID_CMD_SET_AINFO;
    hkArg.cmdArgs = &ainfo;
    hkArg.cmdArgsSize = static_cast<uint32_t>(sizeof(ainfo));
    int rc = ioctl(fd, HKIDS_CMD_SEC_EXEC_CMD, &hkArg);
    if (rc != 0) {
        APPSPAWN_LOGW("Failed to set agentId=%{public}" PRIu64 " for userId=%{public}u pid=%{public}u: %{public}s",
            agentId, userId, pid, strerror(errno));
    }
    close(fd);
    return rc;
}

static int ParseAgentIdFromMsg(const AppSpawningCtx *property, uint64_t *agentId)
{
    if (property == nullptr || property->message == nullptr || agentId == nullptr) {
        return APPSPAWN_ARG_INVALID;
    }
    const char *agentIdStr = static_cast<const char *>(GetAppSpawnMsgExtInfo(property->message,
        MSG_EXT_NAME_AGENT_ID, nullptr));
    if (agentIdStr == nullptr || strlen(agentIdStr) >= AGENT_ID_STR_MAX_LEN || agentIdStr[0] == '\0' ||
        strspn(agentIdStr, "0123456789") != strlen(agentIdStr)) {
        return APPSPAWN_MSG_INVALID;
    }

    errno = 0;
    char *endPtr = nullptr;
    unsigned long long value = strtoull(agentIdStr, &endPtr, 10);
    if (endPtr == agentIdStr || *endPtr != '\0' || value == 0) {
        return -1;
    }
    if (errno == ERANGE) {
        return -1;
    }

    *agentId = static_cast<uint64_t>(value);
    return 0;
}

static int ParseUserIdFromMsg(const AppSpawningCtx *property, uint32_t *userId)
{
    if (property == nullptr || property->message == nullptr || userId == nullptr) {
        return APPSPAWN_ARG_INVALID;
    }
    const char *userIdStr = static_cast<const char *>(GetAppSpawnMsgExtInfo(property->message,
        MSG_EXT_NAME_USERID, nullptr));
    if (userIdStr == nullptr || strlen(userIdStr) >= USER_ID_STR_MAX_LEN || userIdStr[0] == '\0') {
        return APPSPAWN_MSG_INVALID;
    }

    errno = 0;
    char *endPtr = nullptr;
    long long tmpUserId = strtoll(userIdStr, &endPtr, 10);
    if (endPtr == userIdStr || *endPtr != '\0' || errno == ERANGE ||
        tmpUserId <= 0 || tmpUserId > UINT32_MAX) {
        return -1;
    }
    *userId = static_cast<uint32_t>(tmpUserId);
    return 0;
}

void SetAgentIdFromMsg(const AppSpawningCtx *property)
{
    if (!CheckAppMsgFlagsSet(property, APP_FLAGS_AGENT)) {
        return;
    }
    uint64_t agentId = 0;
    int ret = ParseAgentIdFromMsg(property, &agentId);
    APPSPAWN_CHECK_LOGW(ret == 0, return,
        "ParseAgentIdFromMsg ret=%{public}d, skip agentId write to kernel", ret);

    uint32_t userId = 0;
    ret = ParseUserIdFromMsg(property, &userId);
    APPSPAWN_CHECK_LOGW(ret == 0, return,
        "ParseUserIdFromMsg ret=%{public}d, skip userId write to kernel", ret);

    pid_t pid = getprocpid();
    APPSPAWN_CHECK(pid > 0, return,
        "Get proc pid failed: %{public}d, skip agentId write to kernel", pid);

    (void)SetHdacAgentId(agentId, userId, static_cast<uint32_t>(pid));
}

static int SetKernelProductivityFlag(void)
{
    int fd = open(HDAC_DEV, O_WRONLY | O_CLOEXEC);
    APPSPAWN_CHECK_LOGW(fd >= 0, return -1,
        "Failed to open %{public}s: %{public}s", HDAC_DEV, strerror(errno));
    uint32_t flag = 1;
    int rc = ioctl(fd, ACCESS_TOKENID_SET_PRODUCTIVITY_FLAG, &flag);
    if (rc != 0) {
        APPSPAWN_LOGW("Failed to set productivity flag: %{public}s", strerror(errno));
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

// Productivity apps are identified by the existing shared-uid or custom-sandbox spawn flags.
void SetProductivityFlagFromMsg(const AppSpawningCtx *property)
{
    bool isShareUid = CheckAppMsgFlagsSet(property, APP_FLAGS_SHAREUID_ENABLED) != 0;
    bool isCustomSandbox = CheckAppMsgFlagsSet(property, APP_FLAGS_CUSTOM_SANDBOX) != 0;
    if (!isShareUid && !isCustomSandbox) {
        return;
    }
    APPSPAWN_LOGV("SetProductivityFlagFromMsg: shareUid=%{public}d, customSandbox=%{public}d",
        isShareUid ? 1 : 0, isCustomSandbox ? 1 : 0);
    (void)SetKernelProductivityFlag();
}

// ioctl only takes effect on the calling thread.
// The setappuid wrapper in musl invokes ioctl for all threads of the process,
// which applies to the whole process.
// If the process has multiple threads, calling ioctl separately only affects the caller thread,
// and causes inconsistent appuid among other threads.
// need to fix this later, use musl setappuid api
int SetAppUid(uint32_t appUid)
{
    APPSPAWN_LOGV("SetAppUid called with appUid=%{public}u", appUid);
    int fdIoctl = open(HDAC_DEV, O_WRONLY);
    APPSPAWN_CHECK(fdIoctl >= 0, return -1,
        "Failed to open %{public}s: %{public}s", HDAC_DEV, strerror(errno));
    int rc = ioctl(fdIoctl, ACCESS_TOKENID_SET_APPUID, &appUid);
    if (rc < 0) {
        APPSPAWN_LOGE("Failed to set appUid=%{public}u: %{public}s", appUid, strerror(errno));
    }
    APPSPAWN_LOGV("SetAppUid result=%{public}d, appUid=%{public}u", rc, appUid);
    close(fdIoctl);
    return rc;
}

int GetAppUid(uint32_t *appUid)
{
    APPSPAWN_CHECK(appUid != nullptr, return -1, "appUid == nullptr.");
    errno = 0;
    int fdIoctl = open(HDAC_DEV, O_RDONLY);
    APPSPAWN_CHECK(fdIoctl >= 0, return -1,
        "Failed to open %{public}s: %{public}s", HDAC_DEV, strerror(errno));
    uint32_t appUidTmp = 0;
    int rc = ioctl(fdIoctl, ACCESS_TOKENID_GET_APPUID, &appUidTmp);
    if (rc < 0) {
        close(fdIoctl);
        APPSPAWN_LOGE("Failed to get appUid: %{public}s", strerror(errno));
        return -1;
    }
    close(fdIoctl);
    *appUid = appUidTmp;
    APPSPAWN_LOGV("GetAppUid success, appUid=%{public}u", *appUid);
    return rc;
}

#ifdef __cplusplus
}
#endif

MODULE_CONSTRUCTOR(void)
{
    const int32_t priority = HOOK_PRIO_COMMON + 2; // after SpawnSetAppEnv
    AddAppSpawnHook(STAGE_CHILD_PRE_COLDBOOT, priority, SpawnSetCustomSandboxEnv);
}
