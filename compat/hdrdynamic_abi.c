/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

int get_revision_hdrdynamic(float *arg1, int *arg2, int *arg3, int *arg4)
{
    if (!arg1 || !arg2 || !arg3 || !arg4)
        return -EINVAL;

    *arg1 = 10.0f;
    *arg2 = 1;
    *arg3 = 2;
    *arg4 = 2508;

    return 0;
}
