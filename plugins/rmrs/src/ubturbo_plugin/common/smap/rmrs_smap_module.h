/*
 * rmrs is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#ifndef RMRS_SMAP_MODULE_H
#define RMRS_SMAP_MODULE_H

#include <dlfcn.h>
#include <sstream>
#include "rmrs_error.h"
#include "smap_interface.h"

namespace rmrs::smap {
const char *const SMAP_LIBSMAPSO_PATH_RMRS = "/usr/lib64/libsmap.so";
const int RUN_MODE_RMRS = 1;
const int SMAP_RATIO_RMRS = 25;
// rmrs 业务上限：单 pid 最多聚合的远端 NUMA 数（小于 ABI 容量 SMAP_MAX_NUMNODES）
const int REMOTE_NUMA_NUM_RMRS = 18;

// 迁出接口超时返回码
const int MIGRATEOUT_TIMEOUT_RES = -16;

struct RemoteNumaInfo {
    int srcNid;
    int destNid;
    uint64_t size;

    std::string ToString() const
    {
        std::ostringstream oss;
        oss << R"({"srcNid":)" << srcNid << R"(,)";
        oss << R"("destNid":)" << destNid << R"(,)";
        oss << R"("size":)" << size << R"(})";
        return oss.str();
    }
};

using SmapInitFunc = int (*)(const uint32_t, void(int, const char *, const char *));
using SmapMigrateOutFunc = int (*)(MigrateOutMsg *, int);
using SmapMigrateOutSyncFunc = int (*)(MigrateOutMsg *, int, uint64_t);
using SetSmapRemoteNumaInfoFunc = int (*)(RemoteNumaInfo *);
using SetSmapRunModeFunc = int (*)(int);
using SmapRemoveFunc = int (*)(RemoveMsg *, int);
using SmapEnableNodeFunc = int (*)(EnableNodeMsg *);
using SmapMigratePidRemoteNumaFunc = int (*)(MigrateEscapeMsg *);
using SmapEnableProcessMigrateFunc = int (*)(pid_t *, int, int, int);
/* *
 * @brief   查询远端设置为nid的进程
 *
 * @param nid      [IN] 远端NUMA ID
 * @param result   [OUT] 结果数组指针
 * @param inLen    [IN] 结果数组大小
 * @param outLen   [OUT] 返回数组大小
 * @return int  0：操作成功；非0：操作失败
 */
using SmapQueryProcessConfigFunc = int (*)(int, ProcessPayload *, int, int *);

class SmapModule {
public:
    static RmrsResult Init();

    static SmapInitFunc GetSmapInit();

    static SetSmapRemoteNumaInfoFunc GetSetSmapRemoteNumaInfo();

    static SmapMigrateOutFunc GetSmapMigrateOut();

    static SmapMigrateOutSyncFunc GetSmapMigrateOutSync();

    static void CloseSmapHandle();

    static SetSmapRunModeFunc GetSetSmapRunModeFunc();

    static SmapRemoveFunc GetSmapRemoveFunc();

    static SmapEnableNodeFunc GetSmapEnableNodeFunc();

    static SmapMigratePidRemoteNumaFunc GetSmapMigratePidRemoteNumaFunc();

    static SmapEnableProcessMigrateFunc GetSmapEnableProcessMigrateFunc();

    static SmapQueryProcessConfigFunc GetSmapQueryProcessConfigFunc();

private:
    static void *smapHandle;
    static SmapInitFunc smapInitFunc;
    static SmapMigrateOutFunc smapMigrateOutFunc;
    static SmapMigrateOutSyncFunc smapMigrateOutSyncFunc;
    static SetSmapRemoteNumaInfoFunc setSmapRemoteNumaInfoFunc;
    static SetSmapRunModeFunc setSmapRunModeFunc;
    static SmapRemoveFunc smapRemoveFunc;
    static SmapEnableNodeFunc smapEnableNodeFunc;
    static SmapMigratePidRemoteNumaFunc smapMigratePidRemoteNumaFunc;
    static SmapEnableProcessMigrateFunc smapEnableProcessMigrateFunc;
    static SmapQueryProcessConfigFunc smapQueryProcessConfigFunc;
};
} // namespace rmrs::smap
#endif // RMRS_SMAP_MODULE_H
