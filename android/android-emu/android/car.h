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
#include "android/utils/compiler.h"

#include <stdlib.h>

ANDROID_BEGIN_HEADER
typedef void (*car_callback_t)(const char*, int, void* context);

/**
 * Register a callback to receive data from guest Vehicle Hal.
 *
 * |callback| and |context| cannot be null. If |callback| is already
 * registered, its |context| is updated in place.
 *
 * Threading convention:
 * - Acquires VmLock (BQL) internally to synchronize access to HwCar state with
 *   the QEMU main loop / QEMUD callbacks.
 * - Must NOT be called directly from the Qt UI thread while the VM is running,
 *   because the QEMU main loop blocks synchronously on queued Qt UI slots while
 *   holding VmLock; callers on the Qt UI thread must marshal registration onto
 *   the QEMU main looper via ThreadLooper::runOnMainLooper().
 * - Registered |callback| functions are invoked on the QEMU main loop thread
 *   while VmLock is held, and must not block or touch Qt widgets directly.
 */
extern void register_car_callback(car_callback_t callback, void* context);

/**
 * Unregister a previously registered Vehicle Hal data callback.
 *
 * Removes the entry matching |callback| (and |context|, if non-null).
 * Follows the same VmLock threading convention as register_car_callback().
 */
extern void unregister_car_callback(car_callback_t callback, void* context);

/* initialize car data emulation */
extern void android_car_init(void);

/* send data to android vehicle hal */
extern void android_send_car_data(const char* msg, int msgLen);
ANDROID_END_HEADER