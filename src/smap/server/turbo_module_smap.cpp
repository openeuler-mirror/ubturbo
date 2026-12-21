/*
 * rmrs is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#include "turbo_module_smap.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <shared_mutex>

#include "client/ulog.h"
#include "smap_handler_msg.h"
#include "turbo_error.h"
#include "turbo_ipc_server.h"
#include "turbo_logger.h"

using namespace turbo::smap::codec;
using namespace turbo::ipc::server;
using namespace turbo::smap::ulog;

namespace turbo::smap {

const std::string FILE_NAME = "/dev/shm/ubturbo_page_type.dat";

// freq查询数组长度上限: 支持 8GB 的 4K 页虚机全量查询(8GB / 4KB = 2M 页),
// 同时防止未校验 lengthIn 造成 GB 级分配
constexpr uint32_t SMAP_QUERY_FREQ_LENGTH_MAX = 2U * 1024 * 1024;

constexpr const char *LIB_SMAP_PATH = "/usr/lib64/libsmap.so";

static void *g_smapHandler = nullptr;
static SmapMigrateOutFunc g_smapMigrateOut = nullptr;
static SmapMigrateOutGroupedFunc g_smapMigrateOutGrouped = nullptr;
static SmapMigrateBackFunc g_smapMigrateBack = nullptr;
static SmapRemoveFunc g_smapRemove = nullptr;
static SmapEnableNodeFunc g_smapEnableNode = nullptr;
static SmapInitFunc g_smapInit = nullptr;
static SmapStopFunc g_smapStop = nullptr;
static SmapUrgentMigrateOutFunc g_smapUrgentMigrateOut = nullptr;
static SetSmapRemoteNumaInfoFunc g_setSmapRemoteNumaInfo = nullptr;
static SmapQueryFreqFunc g_smapQueryVmFreq = nullptr;
static SetSmapRunModeFunc g_setSmapRunMode = nullptr;
static SmapIsRunningFunc g_smapIsRunning = nullptr;
static SmapMigrateOutSyncFunc g_smapMigrateOutSync = nullptr;
static SmapAddProcessTrackingFunc g_smapAddProcessTracking = nullptr;
static SmapRemoveProcessTrackingFunc g_smapRemoveProcessTracking = nullptr;
static SmapEnableProcessMigrateFunc g_smapEnableProcessMigrate = nullptr;
static SmapMigrateRemoteNumaFunc g_smapMigrateRemoteNuma = nullptr;
static SmapMigratePidRemoteNumaFunc g_smapMigratePidRemoteNuma = nullptr;
static SmapQueryProcessConfigFunc g_smapQueryProcessConfig = nullptr;
static SmapQueryRemoteNumaFreqFunc g_smapQueryRemoteNumaFreq = nullptr;

// libsmap.so 延迟加载：启动时缺库不致命，首次 IPC 请求时补充加载函数指针。
// 请求路径持共享锁直至 handler 执行结束，加载/卸载持独占锁，
// 避免 Stop 卸载 so 时仍有在途请求执行已解除映射的代码；g_smapReady 为指针可用的唯一判据
static std::shared_mutex g_smapLoadMutex;
static bool g_smapReady = false;

RetCode SmapMigrateOutHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    int pageType;
    MigrateOutMsg msg{};
    SmapMigrateOutCodec codec;
    int ret = codec.DecodeRequest(inputBuffer, msg, pageType);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] ubturbo_smap_migrate_out DecodeRequest error " << ret;
        return TURBO_ERROR;
    }
    int result = g_smapMigrateOut(&msg, pageType);
    ret = codec.EncodeResponse(outputBuffer, result);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] ubturbo_smap_migrate_out EncodeResponse error " << ret;
        return TURBO_ERROR;
    }
    return TURBO_OK;
}

RetCode SmapMigrateOutGroupedHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    int pageType;
    GroupedMigrateOutMsg msg{};
    SmapMigrateOutGroupedCodec codec;
    int ret = codec.DecodeRequest(inputBuffer, msg, pageType);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE)
            << "[Smap] ubturbo_smap_migrate_out_grouped DecodeRequest error " << ret;
        return TURBO_ERROR;
    }
    int result = g_smapMigrateOutGrouped(&msg, pageType);
    ret = codec.EncodeResponse(outputBuffer, result);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE)
            << "[Smap] ubturbo_smap_migrate_out_grouped EncodeResponse error " << ret;
        return TURBO_ERROR;
    }
    return TURBO_OK;
}

RetCode SmapMigrateBackHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    MigrateBackMsg msg{};
    SmapMigrateBackCodec codec;
    int ret = codec.DecodeRequest(inputBuffer, msg);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] ubturbo_smap_migrate_back DecodeRequest error " << ret;
        return TURBO_ERROR;
    }
    int result = g_smapMigrateBack(&msg);
    ret = codec.EncodeResponse(outputBuffer, result);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] ubturbo_smap_migrate_back EncodeResponse error " << ret;
        return TURBO_ERROR;
    }
    return TURBO_OK;
}

RetCode SmapRemoveHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    int pageType;
    RemoveMsg msg{};
    SmapRemoveCodec codec;
    int ret = codec.DecodeRequest(inputBuffer, msg, pageType);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] SmapRemoveHandler DecodeRequest error " << ret;
        return TURBO_ERROR;
    }
    int result = g_smapRemove(&msg, pageType);
    ret = codec.EncodeResponse(outputBuffer, result);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] SmapRemoveHandler EncodeResponse error " << ret;
        return TURBO_ERROR;
    }
    return TURBO_OK;
}

RetCode SmapEnableNodeHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    EnableNodeMsg msg{};
    SmapEnableNodeCodec codec;
    int ret = codec.DecodeRequest(inputBuffer, msg);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] SmapEnableNodeHandler DecodeRequest error " << ret;
        return TURBO_ERROR;
    }
    int result = g_smapEnableNode(&msg);
    ret = codec.EncodeResponse(outputBuffer, result);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] SmapEnableNodeHandler EncodeResponse error " << ret;
        return TURBO_ERROR;
    }
    return TURBO_OK;
}

void SmapToTurboLog(int level, const char *str, const char *moduleName)
{
    LoggerLevel logLevel = static_cast<LoggerLevel>(level);
    turbo::log::TurboLogLevel turboLevel;
    switch (logLevel) {
        case LoggerLevel::LOGGER_INFO_LEVEL:
            turboLevel = turbo::log::TurboLogLevel::INFO;
            break;
        case LoggerLevel::LOGGER_WARNING_LEVEL:
            turboLevel = turbo::log::TurboLogLevel::WARN;
            break;
        case LoggerLevel::LOGGER_ERROR_LEVEL:
            turboLevel = turbo::log::TurboLogLevel::ERROR;
            break;
        default:
            turboLevel = turbo::log::TurboLogLevel::DEBUG;
            break;
    }
    if (!turbo::log::TurboIsLog(turboLevel)) {
        return;
    }
    turbo::log::TurboLoggerEntry entry(MODULE_NAME, turboLevel, nullptr, nullptr, 0);
    entry << "[" << moduleName << "]" << str;
    turbo::log::TurboLog() == entry;
}

const std::string SMAP_LOG_MODULE = "[Smap]";
void SmapHandlerMsgToTurboLog(int level, const char *str, const char *moduleName)
{
    LoggerLevel logLevel = static_cast<LoggerLevel>(level);
    turbo::log::TurboLogLevel turboLevel;
    switch (logLevel) {
        case LoggerLevel::LOGGER_INFO_LEVEL:
            turboLevel = turbo::log::TurboLogLevel::INFO;
            break;
        case LoggerLevel::LOGGER_WARNING_LEVEL:
            turboLevel = turbo::log::TurboLogLevel::WARN;
            break;
        case LoggerLevel::LOGGER_ERROR_LEVEL:
            turboLevel = turbo::log::TurboLogLevel::ERROR;
            break;
        default:
            turboLevel = turbo::log::TurboLogLevel::DEBUG;
            break;
    }
    if (!turbo::log::TurboIsLog(turboLevel)) {
        return;
    }
    turbo::log::TurboLoggerEntry entry(MODULE_NAME, turboLevel, nullptr, nullptr, 0);
    entry << SMAP_LOG_MODULE << str;
    turbo::log::TurboLog() == entry;
}

RetCode SmapInitHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    uint32_t pageType;
    SmapInitCodec codec;
    int retDecode = codec.DecodeRequest(inputBuffer, pageType);
    if (retDecode) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] SmapInitHandler DecodeRequest error " << retDecode;
        return TURBO_ERROR;
    }
    RetCode ret = TurboModuleSmap::SavePageType(pageType);
    if (ret != TURBO_OK) {
        UBTURBO_LOG_WARN(MODULE_NAME, MODULE_CODE) << "[Smap] PageType could not be saved to file.";
    }
    int result = g_smapInit(pageType, SmapToTurboLog);
    int retEncode = codec.EncodeResponse(outputBuffer, result);
    if (retEncode) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] SmapInitHandler EncodeResponse error " << retEncode;
        return TURBO_ERROR;
    }
    return TURBO_OK;
}

RetCode SmapStopHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    SmapStopCodec codec;
    int result = g_smapStop();
    int ret = codec.EncodeResponse(outputBuffer, result);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] SmapStopHandler EncodeResponse error " << ret;
        return TURBO_ERROR;
    }
    return TURBO_OK;
}

RetCode SmapUrgentMigrateOutHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    uint64_t size;
    SmapUrgentMigrateOutCodec codec;
    int ret = codec.DecodeRequest(inputBuffer, size);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] SmapUrgentMigrateOutHandler DecodeRequest error " << ret;
        return TURBO_ERROR;
    }
    g_smapUrgentMigrateOut(size);
    codec.EncodeResponse(outputBuffer);
    return TURBO_OK;
}

RetCode SmapAddProcessTrackingHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    int len;
    int ret;
    int scanType;
    pid_t pidArr[MAX_NR_TRACKING];
    uint32_t scanTime[MAX_NR_TRACKING];
    uint32_t duration[MAX_NR_TRACKING];
    SmapAddProcessTrackingCodec codec;
    ret = codec.DecodeRequest(inputBuffer, pidArr, scanTime, duration, len, scanType);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE)
            << "[Smap] SmapAddProcessTrackingHandler DecodeRequest error " << ret;
        return TURBO_ERROR;
    }
    int result = g_smapAddProcessTracking(pidArr, scanTime, duration, len, scanType);
    ret = codec.EncodeResponse(outputBuffer, result);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE)
            << "[Smap] SmapAddProcessTrackingHandler EncodeResponse error " << ret;
        return TURBO_ERROR;
    }
    return TURBO_OK;
}

RetCode SmapRemoveProcessTrackingHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    int len;
    int flag;
    int ret;
    pid_t pidArr[MAX_NR_TRACKING];
    SmapRemoveProcessTrackingCodec codec;
    ret = codec.DecodeRequest(inputBuffer, pidArr, len, flag);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE)
            << "[Smap] SmapRemoveProcessTrackingHandler DecodeRequest error " << ret;
        return TURBO_ERROR;
    }
    int result = g_smapRemoveProcessTracking(pidArr, len, flag);
    ret = codec.EncodeResponse(outputBuffer, result);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE)
            << "[Smap] SmapRemoveProcessTrackingHandler EncodeResponse error " << ret;
        return TURBO_ERROR;
    }
    return TURBO_OK;
}

RetCode SmapEnableProcessMigrateHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    int len;
    int enable;
    int flags;
    int ret;
    pid_t pidArr[MAX_NR_TRACKING];
    SmapEnableProcessMigrateCodec codec;
    ret = codec.DecodeRequest(inputBuffer, pidArr, len, enable, flags);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE)
            << "[Smap] SmapEnableProcessMigrateHandler DecodeRequest error " << ret;
        return TURBO_ERROR;
    }
    int result = g_smapEnableProcessMigrate(pidArr, len, enable, flags);
    ret = codec.EncodeResponse(outputBuffer, result);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE)
            << "[Smap] SmapEnableProcessMigrateHandler EncodeResponse error " << ret;
        return TURBO_ERROR;
    }
    return TURBO_OK;
}

RetCode SetSmapRemoteNumaInfoHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    SetRemoteNumaInfoMsg msg{};
    SetSmapRemoteNumaInfoCodec codec;
    int ret = codec.DecodeRequest(inputBuffer, msg);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE)
            << "[Smap] SetSmapRemoteNumaInfoHandler DecodeRequest error " << ret;
        return TURBO_ERROR;
    }
    int result = g_setSmapRemoteNumaInfo(&msg);
    ret = codec.EncodeResponse(outputBuffer, result);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE)
            << "[Smap] SetSmapRemoteNumaInfoHandler EncodeResponse error " << ret;
        return TURBO_ERROR;
    }
    return TURBO_OK;
}

RetCode SmapQueryFreqHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    int pid;
    uint32_t lengthIn;
    int dataSource;
    SmapQueryVmFreqCodec codec;
    int ret = codec.DecodeRequest(inputBuffer, pid, lengthIn, dataSource);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] SmapQueryFreqHandler DecodeRequest error " << ret;
        return TURBO_ERROR;
    }
    if (lengthIn == 0 || lengthIn > SMAP_QUERY_FREQ_LENGTH_MAX) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] SmapQueryFreqHandler invalid lengthIn " << lengthIn;
        return TURBO_ERROR;
    }
    uint16_t *data = (uint16_t *)malloc(sizeof(uint16_t) * lengthIn);
    if (!data) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] SmapQueryFreqHandler malloc date error ";
        return TURBO_ERROR;
    }
    uint32_t lengthOut = lengthIn;
    int result = g_smapQueryVmFreq(pid, data, lengthIn, &lengthOut, dataSource);
    ret = codec.EncodeResponse(outputBuffer, data, lengthOut, result);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] SmapQueryFreqHandler EncodeResponse error " << ret;
        free(data);
        return TURBO_ERROR;
    }
    free(data);
    return TURBO_OK;
}

RetCode SetSmapRunModeHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    int runMode;
    SetSmapRunModeCodec codec;
    int ret = codec.DecodeRequest(inputBuffer, runMode);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] SetSmapRunModeHandler DecodeRequest error " << ret;
        return TURBO_ERROR;
    }
    int result = g_setSmapRunMode(runMode);
    ret = codec.EncodeResponse(outputBuffer, result);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] SetSmapRunModeHandler EncodeResponse error " << ret;
        return TURBO_ERROR;
    }
    return TURBO_OK;
}

RetCode SmapIsRunningHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    SmapIsRunningCodec codec;
    bool result = g_smapIsRunning();
    int ret = codec.EncodeResponse(outputBuffer, result);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] SmapIsRunningHandler EncodeResponse error " << ret;
        return TURBO_ERROR;
    }
    return TURBO_OK;
}

RetCode SmapMigrateOutSyncHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    int pageType;
    uint64_t maxWaitTime;
    MigrateOutMsg msg{};
    SmapMigrateOutSyncCodec codec;
    int ret = codec.DecodeRequest(inputBuffer, msg, pageType, maxWaitTime);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] SmapMigrateOutSyncHandler DecodeRequest error " << ret;
        return TURBO_ERROR;
    }
    int result = g_smapMigrateOutSync(&msg, pageType, maxWaitTime);
    ret = codec.EncodeResponse(outputBuffer, result);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] SmapMigrateOutSyncHandler EncodeResponse error " << ret;
        return TURBO_ERROR;
    }
    return TURBO_OK;
}

RetCode SmapMigrateRemoteNumaHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    MigrateNumaMsg msg{};
    SmapMigrateRemoteNumaCodec codec;
    int ret = codec.DecodeRequest(inputBuffer, msg);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE)
            << "[Smap] SmapMigrateRemoteNumaHandler DecodeRequest error " << ret;
        return TURBO_ERROR;
    }
    int result = g_smapMigrateRemoteNuma(&msg);
    ret = codec.EncodeResponse(outputBuffer, result);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE)
            << "[Smap] SmapMigrateRemoteNumaHandler EncodeResponse error " << ret;
        return TURBO_ERROR;
    }
    return TURBO_OK;
}

RetCode SmapMigratePidRemoteNumaHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    MigrateEscapeMsg msg{};
    SmapMigratePidRemoteNumaCodec codec;
    int ret = codec.DecodeRequest(inputBuffer, msg);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE)
            << "[Smap] SmapMigratePidRemoteNumaHandler DecodeRequest error " << ret;
        return TURBO_ERROR;
    }
    int result = g_smapMigratePidRemoteNuma(&msg);
    ret = codec.EncodeResponse(outputBuffer, result);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE)
            << "[Smap] SmapMigratePidRemoteNumaHandler EncodeResponse error " << ret;
        return TURBO_ERROR;
    }
    return TURBO_OK;
}

RetCode SmapQueryProcessConfigHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    int nid;
    int inLen;
    SmapQueryProcessConfigCodec codec;
    int ret = codec.DecodeRequest(inputBuffer, nid, inLen);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE)
            << "[Smap] SmapQueryProcessConfigHandler DecodeRequest error " << ret;
        return TURBO_ERROR;
    }
    // inLen 上限与客户端 SDK 侧校验保持一致，防止超大值 VLA 导致栈溢出
    if (inLen <= 0 || inLen > MAX_4K_PROCESSES_CNT) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE)
            << "[Smap] SmapQueryProcessConfigHandler DecodeRequest invalid inLen " << inLen;
        return TURBO_ERROR;
    }
    int outLen = 0;
    struct ProcessPayload payload[inLen];
    int result = g_smapQueryProcessConfig(nid, payload, inLen, &outLen);
    ret = codec.EncodeResponse(outputBuffer, payload, outLen, result);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE)
            << "[Smap] SmapQueryProcessConfigHandler EncodeResponse error " << ret;
        return TURBO_ERROR;
    }
    return TURBO_OK;
}

RetCode SmapQueryRemoteNumaFreqHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    uint16_t len;
    uint16_t *numa;
    SmapQueryRemoteNumaFreqCodec codec;
    int ret = codec.DecodeRequest(inputBuffer, numa, len);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE)
            << "[Smap] SmapQueryRemoteNumaFreqHandler DecodeRequest error " << ret;
        return TURBO_ERROR;
    }
    // len 上限与客户端 SDK 侧校验保持一致，防止超大值 VLA 导致栈溢出
    if (len == 0 || len > SMAP_MAX_NUMNODES) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] SmapQueryRemoteNumaFreqHandler invalid len " << len;
        delete[] numa;
        return TURBO_ERROR;
    }
    uint64_t freq[len];
    int result = g_smapQueryRemoteNumaFreq(numa, freq, len);
    UBTURBO_LOG_INFO(MODULE_NAME, MODULE_CODE) << "[Smap] SmapQueryRemoteNumaFreqHandler result " << result;
    delete[] numa;
    ret = codec.EncodeResponse(outputBuffer, freq, len, result);
    if (ret) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE)
            << "[Smap] SmapQueryRemoteNumaFreqHandler EncodeResponse error " << ret;
        return TURBO_ERROR;
    }
    return TURBO_OK;
}

#ifdef DT_CONFIG
int StubSmapMigrateOut(struct MigrateOutMsg *msg, int pageType)
{
    return 0; // 模拟成功
}

int StubSmapMigrateOutGrouped(struct GroupedMigrateOutMsg *msg, int pageType)
{
    return 0;
}

int StubSmapMigrateBack(struct MigrateBackMsg *msg)
{
    return 0;
}

int StubSmapRemove(struct RemoveMsg *msg, int pageType)
{
    return 0;
}

int StubSmapEnableNode(struct EnableNodeMsg *msg)
{
    return 0;
}

int StubSmapInit(uint32_t pageType, Logfunc extlog)
{
    return 0;
}

int StubSmapStop(void)
{
    return 0;
}

void StubSmapUrgentMigrateOut(uint64_t size)
{
    return;
}

int StubSetSmapRemoteNumaInfo(struct SetRemoteNumaInfoMsg *msg)
{
    return 0;
}

int StubSmapQueryVmFreq(int pid, uint16_t *data, uint32_t lengthIn, uint32_t *lengthOut, int dataSource)
{
    return 0;
}

int StubSetSmapRunMode(int runMode)
{
    return 0;
}

bool StubSmapIsRunning()
{
    return true;
}

int StubSmapMigrateOutSync(struct MigrateOutMsg *msg, int pageType, uint64_t maxWaitTime)
{
    return 0;
}

int StubSmapAddProcessTracking(pid_t *pidArr, uint32_t *scanTime, uint32_t *dataSource, int len, int scanType)
{
    return 0;
}

int StubSmapRemoveProcessTracking(pid_t *pidArr, int len, int flag)
{
    return 0;
}

int StubSmapEnableProcessMigrate(pid_t *pidArr, int len, int enable, int flags)
{
    return 0;
}

int StubSmapMigrateRemoteNuma(struct MigrateNumaMsg *msg)
{
    return 0;
}

int StubSmapMigratePidRemoteNuma(struct MigrateEscapeMsg *msg)
{
    return 0;
}

int StubSmapQueryProcessConfig(int nid, struct ProcessPayload *result, int inLen, int *outLen)
{
    return 0;
}

int StubSmapQueryRemoteNumaFreq(uint16_t *numa, uint64_t *freq, uint16_t length)
{
    return 0;
}

void StubSmapPtr()
{
    g_smapMigrateOut = StubSmapMigrateOut;
    g_smapMigrateOutGrouped = StubSmapMigrateOutGrouped;
    g_smapMigrateBack = StubSmapMigrateBack;
    g_smapRemove = StubSmapRemove;
    g_smapEnableNode = StubSmapEnableNode;
    g_smapInit = StubSmapInit;
    g_smapStop = StubSmapStop;
    g_smapUrgentMigrateOut = StubSmapUrgentMigrateOut;
    g_setSmapRemoteNumaInfo = StubSetSmapRemoteNumaInfo;
    g_smapQueryVmFreq = StubSmapQueryVmFreq;
    g_setSmapRunMode = StubSetSmapRunMode;
    g_smapIsRunning = StubSmapIsRunning;
    g_smapMigrateOutSync = StubSmapMigrateOutSync;
    g_smapAddProcessTracking = StubSmapAddProcessTracking;
    g_smapRemoveProcessTracking = StubSmapRemoveProcessTracking;
    g_smapEnableProcessMigrate = StubSmapEnableProcessMigrate;
    g_smapMigrateRemoteNuma = StubSmapMigrateRemoteNuma;
    g_smapMigratePidRemoteNuma = StubSmapMigratePidRemoteNuma;
    g_smapQueryProcessConfig = StubSmapQueryProcessConfig;
    g_smapQueryRemoteNumaFreq = StubSmapQueryRemoteNumaFreq;
    g_smapReady = true;
}
#endif

int OpenSmapHandler()
{
    bool flag;
    g_smapHandler = dlopen(LIB_SMAP_PATH, RTLD_LAZY);
    if (!g_smapHandler) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] Cannot load library";
        g_smapReady = false;
        return -ENOENT;
    }

    g_smapMigrateOut = (SmapMigrateOutFunc)dlsym(g_smapHandler, "ubturbo_smap_migrate_out");
    g_smapMigrateOutGrouped = (SmapMigrateOutGroupedFunc)dlsym(g_smapHandler, "ubturbo_smap_migrate_out_grouped");
    g_smapMigrateBack = (SmapMigrateBackFunc)dlsym(g_smapHandler, "ubturbo_smap_migrate_back");
    g_smapRemove = (SmapRemoveFunc)dlsym(g_smapHandler, "ubturbo_smap_remove");
    g_smapEnableNode = (SmapEnableNodeFunc)dlsym(g_smapHandler, "ubturbo_smap_node_enable");
    g_smapInit = (SmapInitFunc)dlsym(g_smapHandler, "ubturbo_smap_start");
    g_smapStop = (SmapStopFunc)dlsym(g_smapHandler, "ubturbo_smap_stop");
    g_smapUrgentMigrateOut = (SmapUrgentMigrateOutFunc)dlsym(g_smapHandler, "ubturbo_smap_urgent_migrate_out");
    g_setSmapRemoteNumaInfo = (SetSmapRemoteNumaInfoFunc)dlsym(g_smapHandler, "ubturbo_smap_remote_numa_info_set");
    g_smapQueryVmFreq = (SmapQueryFreqFunc)dlsym(g_smapHandler, "ubturbo_smap_freq_query");
    g_setSmapRunMode = (SetSmapRunModeFunc)dlsym(g_smapHandler, "ubturbo_smap_run_mode_set");
    g_smapIsRunning = (SmapIsRunningFunc)dlsym(g_smapHandler, "ubturbo_smap_is_running");
    g_smapMigrateOutSync = (SmapMigrateOutSyncFunc)dlsym(g_smapHandler, "ubturbo_smap_migrate_out_sync");
    g_smapAddProcessTracking = (SmapAddProcessTrackingFunc)dlsym(g_smapHandler, "ubturbo_smap_process_tracking_add");
    g_smapRemoveProcessTracking =
        (SmapRemoveProcessTrackingFunc)dlsym(g_smapHandler, "ubturbo_smap_process_tracking_remove");
    g_smapEnableProcessMigrate =
        (SmapEnableProcessMigrateFunc)dlsym(g_smapHandler, "ubturbo_smap_process_migrate_enable");
    g_smapMigrateRemoteNuma = (SmapMigrateRemoteNumaFunc)dlsym(g_smapHandler, "ubturbo_smap_remote_numa_migrate");
    g_smapMigratePidRemoteNuma =
        (SmapMigratePidRemoteNumaFunc)dlsym(g_smapHandler, "ubturbo_smap_pid_remote_numa_migrate");
    g_smapQueryProcessConfig = (SmapQueryProcessConfigFunc)dlsym(g_smapHandler, "ubturbo_smap_process_config_query");
    g_smapQueryRemoteNumaFreq =
        (SmapQueryRemoteNumaFreqFunc)dlsym(g_smapHandler, "ubturbo_smap_remote_numa_freq_query");
    flag = !g_smapMigrateOut || !g_smapMigrateOutGrouped || !g_smapMigrateBack || !g_smapRemove || !g_smapEnableNode ||
           !g_smapInit || !g_smapStop || !g_smapUrgentMigrateOut || !g_setSmapRemoteNumaInfo || !g_smapQueryVmFreq ||
           !g_setSmapRunMode || !g_smapIsRunning || !g_smapMigrateOutSync || !g_smapAddProcessTracking ||
           !g_smapRemoveProcessTracking || !g_smapEnableProcessMigrate || !g_smapMigrateRemoteNuma ||
           !g_smapMigratePidRemoteNuma || !g_smapQueryProcessConfig || !g_smapQueryRemoteNumaFreq;
    if (flag) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] Smap function not found";
        dlclose(g_smapHandler);
        g_smapHandler = nullptr;
        g_smapReady = false;
        return -EINVAL;
    }
    g_smapReady = true;
    return 0;
}

void CloseSmapHandler()
{
    g_smapReady = false;
    if (g_smapHandler) {
        dlclose(g_smapHandler);
        g_smapHandler = nullptr;
        UBTURBO_LOG_DEBUG(MODULE_NAME, MODULE_CODE) << "[Smap] Close smap handler";
    }
}

// 卸载 libsmap.so 前先停止 smap，join 掉内部扫描线程，避免残留线程跳进已解除映射的代码段导致 SIGSEGV
// 仅在 smap 已成功加载时调用；若之前已停止，ubturbo_smap_stop 返回 -EPERM 属正常情况
static void StopAndCloseSmap()
{
    if (g_smapHandler != nullptr && g_smapStop != nullptr) {
        int res = g_smapStop();
        UBTURBO_LOG_INFO(MODULE_NAME, MODULE_CODE) << "[Smap] ubturbo_smap_stop before unload, ret: " << res;
    }
    CloseSmapHandler();
}

// 按 pageType 状态文件恢复 SMAP 初始化，启动与延迟加载共用
static RetCode InitSmapFromPageTypeFile()
{
    if (!TurboModuleSmap::PageTypeFileExists()) {
        UBTURBO_LOG_INFO(MODULE_NAME, MODULE_CODE) << "[Smap] PageType file does not exist, not initializating smap.";
        return TURBO_OK;
    }
    uint32_t pageType;
    RetCode ret = TurboModuleSmap::LoadPageType(pageType);
    if (ret != TURBO_OK) {
        UBTURBO_LOG_INFO(MODULE_NAME, MODULE_CODE)
            << "[Smap] PageType file exists but could not be loaded, not initializating smap.";
        return TURBO_OK;
    }

    int res = g_smapInit(pageType, SmapToTurboLog);
    if (res == 0) {
        UBTURBO_LOG_INFO(MODULE_NAME, MODULE_CODE) << "[Smap] ubturbo_smap_start scucess from pageType file.";
    } else if (res == -1) {
        UBTURBO_LOG_WARN(MODULE_NAME, MODULE_CODE) << "[Smap] ubturbo_smap_start already initialized.";
    } else if (res < -1) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] ubturbo_smap_start failed, ret : " << res;
        return TURBO_ERROR;
    }

    return TURBO_OK;
}

// 首次请求时补充加载 libsmap.so 并解析函数指针；已加载则直接放行。
// 调用方须持有共享锁；加载时升级为独占锁，完成后恢复共享锁，
// 使互斥范围覆盖整个 handler 执行期，Stop 的独占锁不会与在途请求重叠
static bool EnsureSmapLoaded(std::shared_lock<std::shared_mutex> &lock)
{
    if (g_smapReady) {
        return true;
    }
    lock.unlock();
    std::unique_lock<std::shared_mutex> uniqueLock(g_smapLoadMutex);
    if (!g_smapReady) {
        if (OpenSmapHandler() != 0) {
            UBTURBO_LOG_WARN(MODULE_NAME, MODULE_CODE)
                << "[Smap] libsmap.so still not available, retry on next request.";
            return false;
        }
        UBTURBO_LOG_INFO(MODULE_NAME, MODULE_CODE) << "[Smap] libsmap.so loaded on demand.";
        if (InitSmapFromPageTypeFile() != TURBO_OK) {
            // 初始化失败前可能已产生内部线程，与 Stop 约定一致：先停止 smap 再卸载
            StopAndCloseSmap();
            return false;
        }
    }
    uniqueLock.unlock();
    lock.lock();
    return true;
}

// IPC 注册包装器：请求到达时确保函数指针已加载，再转发给真实 handler
template <RetCode (*Handler)(const TurboByteBuffer &, TurboByteBuffer &)>
RetCode SmapLazyLoadHandler(const TurboByteBuffer &inputBuffer, TurboByteBuffer &outputBuffer)
{
    // 共享锁覆盖 handler 执行全程，阻止 Stop 在请求执行期间 dlclose
    std::shared_lock<std::shared_mutex> lock(g_smapLoadMutex);
    if (!EnsureSmapLoaded(lock)) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] libsmap.so not loaded, request rejected.";
        return TURBO_ERROR;
    }
    return Handler(inputBuffer, outputBuffer);
}

void RegSmapHandler()
{
    uint32_t ret = UBTurboRegIpcService("ubturbo_smap_migrate_out", SmapLazyLoadHandler<SmapMigrateOutHandler>);
    ret |= UBTurboRegIpcService("ubturbo_smap_migrate_out_grouped", SmapLazyLoadHandler<SmapMigrateOutGroupedHandler>);
    ret |= UBTurboRegIpcService("ubturbo_smap_migrate_back", SmapLazyLoadHandler<SmapMigrateBackHandler>);
    ret |= UBTurboRegIpcService("ubturbo_smap_remove", SmapLazyLoadHandler<SmapRemoveHandler>);
    ret |= UBTurboRegIpcService("ubturbo_smap_node_enable", SmapLazyLoadHandler<SmapEnableNodeHandler>);
    ret |= UBTurboRegIpcService("ubturbo_smap_start", SmapLazyLoadHandler<SmapInitHandler>);
    ret |= UBTurboRegIpcService("ubturbo_smap_stop", SmapLazyLoadHandler<SmapStopHandler>);
    ret |= UBTurboRegIpcService("ubturbo_smap_urgent_migrate_out", SmapLazyLoadHandler<SmapUrgentMigrateOutHandler>);
    ret |=
        UBTurboRegIpcService("ubturbo_smap_process_tracking_add", SmapLazyLoadHandler<SmapAddProcessTrackingHandler>);
    ret |= UBTurboRegIpcService("ubturbo_smap_process_tracking_remove",
                                SmapLazyLoadHandler<SmapRemoveProcessTrackingHandler>);
    ret |= UBTurboRegIpcService("ubturbo_smap_process_migrate_enable",
                                SmapLazyLoadHandler<SmapEnableProcessMigrateHandler>);
    ret |= UBTurboRegIpcService("ubturbo_smap_remote_numa_info_set", SmapLazyLoadHandler<SetSmapRemoteNumaInfoHandler>);
    ret |= UBTurboRegIpcService("ubturbo_smap_freq_query", SmapLazyLoadHandler<SmapQueryFreqHandler>);
    ret |= UBTurboRegIpcService("ubturbo_smap_run_mode_set", SmapLazyLoadHandler<SetSmapRunModeHandler>);
    ret |= UBTurboRegIpcService("ubturbo_smap_is_running", SmapLazyLoadHandler<SmapIsRunningHandler>);
    ret |= UBTurboRegIpcService("ubturbo_smap_migrate_out_sync", SmapLazyLoadHandler<SmapMigrateOutSyncHandler>);
    ret |= UBTurboRegIpcService("ubturbo_smap_remote_numa_migrate", SmapLazyLoadHandler<SmapMigrateRemoteNumaHandler>);
    ret |= UBTurboRegIpcService("ubturbo_smap_pid_remote_numa_migrate",
                                SmapLazyLoadHandler<SmapMigratePidRemoteNumaHandler>);
    ret |=
        UBTurboRegIpcService("ubturbo_smap_process_config_query", SmapLazyLoadHandler<SmapQueryProcessConfigHandler>);
    ret |= UBTurboRegIpcService("ubturbo_smap_remote_numa_freq_query",
                                SmapLazyLoadHandler<SmapQueryRemoteNumaFreqHandler>);
    if (ret != 0) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] UBTurboRegIpcService failed.";
    }
}

void UnRegSmapHandler()
{
    uint32_t ret = UBTurboUnRegIpcService("ubturbo_smap_migrate_out");
    ret |= UBTurboUnRegIpcService("ubturbo_smap_migrate_out_grouped");
    ret |= UBTurboUnRegIpcService("ubturbo_smap_migrate_back");
    ret |= UBTurboUnRegIpcService("ubturbo_smap_remove");
    ret |= UBTurboUnRegIpcService("ubturbo_smap_node_enable");
    ret |= UBTurboUnRegIpcService("ubturbo_smap_start");
    ret |= UBTurboUnRegIpcService("ubturbo_smap_stop");
    ret |= UBTurboUnRegIpcService("ubturbo_smap_urgent_migrate_out");
    ret |= UBTurboUnRegIpcService("ubturbo_smap_process_tracking_add");
    ret |= UBTurboUnRegIpcService("ubturbo_smap_process_tracking_remove");
    ret |= UBTurboUnRegIpcService("ubturbo_smap_process_migrate_enable");
    ret |= UBTurboUnRegIpcService("ubturbo_smap_remote_numa_info_set");
    ret |= UBTurboUnRegIpcService("ubturbo_smap_freq_query");
    ret |= UBTurboUnRegIpcService("ubturbo_smap_run_mode_set");
    ret |= UBTurboUnRegIpcService("ubturbo_smap_is_running");
    ret |= UBTurboUnRegIpcService("ubturbo_smap_migrate_out_sync");
    ret |= UBTurboUnRegIpcService("ubturbo_smap_remote_numa_migrate");
    ret |= UBTurboUnRegIpcService("ubturbo_smap_pid_remote_numa_migrate");
    ret |= UBTurboUnRegIpcService("ubturbo_smap_process_config_query");
    ret |= UBTurboUnRegIpcService("ubturbo_smap_remote_numa_freq_query");
    if (ret != 0) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] UBTurboUnRegIpcService failed.";
    }
}

RetCode TurboModuleSmap::Init()
{
    return TURBO_OK;
}

RetCode TurboModuleSmap::Start()
{
    if (OpenSmapHandler()) {
        // 缺库时降级启动：IPC 服务照常注册，首次请求时由 SmapLazyLoadHandler 补充加载
        UBTURBO_LOG_WARN(MODULE_NAME, MODULE_CODE)
            << "[Smap] libsmap.so not available at startup, smap handlers will load it on first request.";
    }
    RegSmapHandler();
    UpstreamSubscribeLogger(SmapHandlerMsgToTurboLog);

    if (!g_smapReady) {
        return TURBO_OK;
    }
    return InitSmapFromPageTypeFile();
}

void TurboModuleSmap::Stop()
{
    UnRegSmapHandler();
    // 独占锁等待所有在途请求执行结束，再停止并卸载，避免 handler 跳进已解除映射的代码段
    std::unique_lock<std::shared_mutex> lock(g_smapLoadMutex);
    StopAndCloseSmap();
}

void TurboModuleSmap::UnInit() {}

std::string TurboModuleSmap::Name()
{
    return "Smap";
}

RetCode TurboModuleSmap::SavePageType(uint32_t pageType)
{
    /*
     * 文件位于 world-writable 的 /dev/shm，必须走 fd 级安全写入：
     * - O_NOFOLLOW: 目标是符号链接时直接失败（ELOOP），消除链接跟随攻击；
     * - O_CREAT|0600: 创建即 600，消除"先 0644 后收紧"的权限窗口；
     * - fchmod(fd): 对已存在的旧文件（历史版本可能遗留 0644）在 fd 上纠正权限，
     *   不经过路径，免疫"检查后替换"竞态。
     */
    int fd = open(FILE_NAME.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, S_IRUSR | S_IWUSR);
    if (fd < 0) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] Error opening file for writing: " << strerror(errno);
        return TURBO_ERROR;
    }
    (void)fchmod(fd, S_IRUSR | S_IWUSR);

    ssize_t written = write(fd, &pageType, sizeof(pageType));
    close(fd);
    if (written != sizeof(pageType)) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] Error writing pageType.";
        return TURBO_ERROR;
    }

    UBTURBO_LOG_INFO(MODULE_NAME, MODULE_CODE) << "[Smap] PageType saved to file with permissions 600.";
    return TURBO_OK;
}

RetCode TurboModuleSmap::LoadPageType(uint32_t &pageType)
{
    pageType = 0;
    /* 与写入侧一致：O_NOFOLLOW 拒绝符号链接，避免读取被替换的文件内容 */
    int fd = open(FILE_NAME.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] Error opening file for reading or file does not exist.";
        return TURBO_ERROR;
    }

    ssize_t bytesRead = read(fd, &pageType, sizeof(pageType));
    close(fd);
    if (bytesRead != sizeof(pageType)) {
        UBTURBO_LOG_ERROR(MODULE_NAME, MODULE_CODE) << "[Smap] Error reading pageType.";
        return TURBO_ERROR;
    }

    UBTURBO_LOG_INFO(MODULE_NAME, MODULE_CODE) << "[Smap] PageType loaded from file: " << pageType;
    return TURBO_OK;
}

bool TurboModuleSmap::PageTypeFileExists()
{
    std::ifstream inFile(FILE_NAME);
    return inFile.good();
}
} // namespace turbo::smap
