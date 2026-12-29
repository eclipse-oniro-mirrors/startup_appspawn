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

#ifndef APPSPAWN_SERVER_H
#define APPSPAWN_SERVER_H
#include <stdint.h>
#include <stdio.h>
#include <stdbool.h>
#include <unistd.h>

#include "appspawn.h"
#include "appspawn_utils.h"

// Forward declaration for permission queue pointer
struct TagSandboxQueue;

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MODE_FOR_APP_SPAWN,
    MODE_FOR_NWEB_SPAWN,
    MODE_FOR_APP_COLD_RUN,
    MODE_FOR_NWEB_COLD_RUN,
    MODE_FOR_NATIVE_SPAWN,
    MODE_FOR_NATIVE_COLD_RUN,
    MODE_FOR_CJAPP_SPAWN,
    MODE_FOR_CJAPP_COLD_RUN,
    MODE_FOR_HYBRID_SPAWN,
    MODE_FOR_HYBRID_COLD_RUN,
    MODE_FOR_SUB_SPAWN,
    MODE_INVALID
} RunMode;

typedef enum {
    PROCESS_FOR_APP_SPAWN,
    PROCESS_FOR_NWEB_SPAWN,
    PROCESS_FOR_APP_COLD_RUN,
    PROCESS_FOR_NWEB_COLD_RUN,
    PROCESS_FOR_NATIVE_SPAWN,
    PROCESS_FOR_NATIVE_COLD_RUN,
    PROCESS_FOR_HYBRID_SPAWN,
    PROCESS_FOR_HYBRID_COLD_RUN,
    PROCESS_FOR_APP_SPAWNDF,
    PROCESS_FOR_SUB_SPAWN,
    PROCESS_INVALID
} RunProcess;

typedef enum {
    CJPROCESS_FOR_APP_SPAWN,
    CJPROCESS_FOR_APP_COLD_RUN,
    CJPROCESS_INVALID
} CJRunProcess;

typedef struct AppSpawnClient {
    uint32_t id;
    uint32_t flags;  // Save negotiated flags
} AppSpawnClient;

/**
 * @brief Prefork message sent from parent to prefork child via pipe.
 * Contains client identification and shared memory message length.
 */
typedef struct AppSpawnPreforkMsg {
    uint32_t id;
    uint32_t flags;  // Save negotiated flags
    uint32_t msgLen;
} AppSpawnPreforkMsg;


typedef struct AppSpawnUnlockMsg {
    int userId;             /**< User ID from the storage manager unlock request */
    int reserved[2];        /**< Reserved field, aligned with AppSpawnPreforkMsg */
} AppSpawnUnlockMsg;
/**
 * @brief Pipe message wrapper with type discriminator.
 * Extensible message format for parent-to-prefork-child communication.
 */
typedef struct AppSpawnPipeMsg {
    AppSpawnMsgType type;   /**< Message type */
    union {
        AppSpawnPreforkMsg preforkMsg;   /**< FORK message body */
        AppSpawnUnlockMsg unlockMsg;     /**< UNLOCK message body */
    } msg;
} AppSpawnPipeMsg;

typedef struct AppSpawnContent {
    char *longProcName;
    uint32_t longProcNameLen;
    uint32_t sandboxNsFlags;
    int wdgOpened;
    bool isLinux;
    int sandboxType;
    RunMode mode;
    int signalFd;
#ifndef OHOS_LITE
    char *propertyBuffer;
    pid_t reservedPid;
    int enablePerfork;
    int currentUnlockUserId; /**< User ID passed to the unlock mount hook */
#endif
    struct TagSandboxQueue *permissionQueue;  /**< Permission queue for SPM module */
    // system
    void (*runAppSpawn)(struct AppSpawnContent *content, int argc, char *const argv[]);
    void (*notifyResToParent)(struct AppSpawnContent *content, AppSpawnClient *client, int result);
    int (*runChildProcessor)(struct AppSpawnContent *content, AppSpawnClient *client);
    // for cold start
    int (*coldStartApp)(struct AppSpawnContent *content, AppSpawnClient *client);
} AppSpawnContent;

typedef struct TagAppSpawnForkArg {
    struct AppSpawnContent *content;
    AppSpawnClient *client;
} AppSpawnForkArg;

AppSpawnContent *AppSpawnCreateContent(const char *socketName, char *longProcName, uint32_t longProcNameLen, int cold);
int AppSpawnExecuteClearEnvHook(AppSpawnContent *content, AppSpawnClient *client);
int AppSpawnExecuteSpawningHook(AppSpawnContent *content, AppSpawnClient *client);
int AppSpawnExecutePreReplyHook(AppSpawnContent *content, AppSpawnClient *client);
int AppSpawnExecutePostReplyHook(AppSpawnContent *content, AppSpawnClient *client);
void AppSpawnEnvClear(AppSpawnContent *content, AppSpawnClient *client);
int AppSpawnProcessMsg(AppSpawnContent *content, AppSpawnClient *client, pid_t *childPid);
void ProcessExit(int code);
int AppSpawnChild(AppSpawnContent *content, AppSpawnClient *client);
int AppSpawnRunChildLifecycle(AppSpawnContent *content, AppSpawnClient *client, bool coldRun);
enum {
    SUBSPAWN_SOCKET_NAME_LENGTH = 108,
};

#define SUBSPAWN_NAME "subspawn"
#define SUBSPAWN_SOCKET_DIR "/data/service/el1/startup"
#define SUBSPAWN_SOCKET_PREFIX SUBSPAWN_SOCKET_DIR "/subspawn_"

// The exec'ed instance reports an int result through the ordinary child-response pipe.
typedef struct {
    int pipeFd;
    int memFd;
    int listenFd;
    uint32_t messageLen;
    uid_t uid;
    char socketName[SUBSPAWN_SOCKET_NAME_LENGTH];
} SubspawnStartInfo;

#ifdef __cplusplus
}
#endif
#endif  // APPSPAWN_SERVER_H
