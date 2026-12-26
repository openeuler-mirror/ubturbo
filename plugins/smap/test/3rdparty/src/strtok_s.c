/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: strtok_s stub function
 * Create: 2026-11-27
 */

#include <string.h>
#include "securec.h"

int strtok_s(char *strToken, const char *strDelimit, char **context)
{
    strtok(strToken, strDelimit);
    return 0;
}
