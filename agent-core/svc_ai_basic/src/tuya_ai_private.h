/**
 * @file tuya_ai_private.h
 * @author tuya
 * @brief ai private header
 * @version 0.1
 * @date 2025-04-04
 *
 * @copyright Copyright (c) 2023 Tuya Inc. All Rights Reserved.
 *
 * Permission is hereby granted, to any person obtaining a copy of this software and
 * associated documentation files (the "Software"), Under the premise of complying
 * with the license of the third-party open source software contained in the software,
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software.
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 */
#ifndef __TUYA_AI_PRIVATE_H__
#define __TUYA_AI_PRIVATE_H__

#include "tuya_cloud_com_defs.h"
#include "tuya_cloud_types.h"

#include "core_memory.h"
#include "core_thread.h"
#include "tuya_transporter.h"

#define OS_MALLOC(size)       core_malloc(size)
#define OS_FREE(ptr)          core_free(ptr)

/* Each singleton has one worker. Start and stop are serialized by its owner. */
typedef enum {
    AI_WORKER_CLIENT,
    AI_WORKER_INPUT,
    AI_WORKER_OUTPUT,
    AI_WORKER_BIZ,
    AI_WORKER_COUNT
} AI_WORKER_E;

OPERATE_RET ai_worker_start(AI_WORKER_E id, THREAD_FUNC_CB run, const THREAD_CFG_T *cfg);
BOOL_T ai_worker_wait_stop(AI_WORKER_E id, UINT_T timeout_ms);
VOID ai_worker_stop(AI_WORKER_E id);
BOOL_T ai_worker_is_current(VOID);

BOOL_T ai_client_is_stopping(VOID);
INT_T ai_client_read(tuya_transporter_t transport, UCHAR_T *buf, INT_T len, INT_T timeout_ms);

#endif
