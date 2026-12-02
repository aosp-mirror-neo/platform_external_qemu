/* Copyright (C) 2017 The Android Open Source Project
 **
 ** This software is licensed under the terms of the GNU General Public
 ** License version 2, as published by the Free Software Foundation, and
 ** may be copied, distributed, and modified under those terms.
 **
 ** This program is distributed in the hope that it will be useful,
 ** but WITHOUT ANY WARRANTY; without even the implied warranty of
 ** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 ** GNU General Public License for more details.
 */

#pragma once

#include <stdbool.h>

#include "android/utils/compiler.h"

ANDROID_BEGIN_HEADER

typedef void (*car_callback_t)(const char*, int, void* context);
typedef void (*car_connection_callback_t)(bool connected, void* context);
typedef struct QCarDataAgent {
    /* called by host UI for registering a callback when Vehicle Hal on guest
       side sends data. */
    void (*setCarCallback)(car_callback_t, void* context);
    /* called by host UI to send data to guest Vehicle Hal */
    void (*sendCarData)(const char* msg, int len);
    /* optional: unregister a previously registered Vehicle Hal data callback */
    void (*unregisterCarCallback)(car_callback_t, void* context);
    /* optional: register a callback for Vehicle Hal connect/disconnect,
       deduplicated by (callback, context) */
    void (*registerCarConnectionCallback)(car_connection_callback_t,
                                          void* context);
    /* optional: unregister a Vehicle Hal connect/disconnect callback */
    void (*unregisterCarConnectionCallback)(car_connection_callback_t,
                                            void* context);
    /* optional: observe outbound host->guest Vehicle Hal messages,
       deduplicated by (callback, context) */
    void (*registerCarSendCallback)(car_callback_t, void* context);
    /* optional: unregister an outbound Vehicle Hal message observer */
    void (*unregisterCarSendCallback)(car_callback_t, void* context);
} QCarDataAgent;

ANDROID_END_HEADER