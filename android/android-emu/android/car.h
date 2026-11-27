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

#include <stdbool.h>
#include <stdlib.h>

ANDROID_BEGIN_HEADER
typedef void (*car_callback_t)(const char*, int, void* context);
typedef void (*car_connection_callback_t)(bool connected, void* context);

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

/**
 * Register a callback invoked when the guest Vehicle Hal connects or
 * disconnects on the qemud:car channel.
 *
 * |callback| and |context| cannot be null. Registrations are deduplicated by
 * (|callback|, |context|), allowing multiple listeners to share the same
 * callback function pointer with distinct contexts. If a guest Vehicle Hal
 * client is already connected when a new registration is added,
 * |callback(true, context)| is invoked immediately before this function
 * returns; duplicate re-registration of an existing (|callback|, |context|)
 * pair is a no-op. Follows the same VmLock threading convention as
 * register_car_callback().
 *
 * Re-entrancy restriction: on the serial QEMUD transport, |connected=false|
 * notifications may run while QemudMultiplexer::lock is held (e.g. during
 * disconnect, client replacement, or serial snapshot load). Listeners must not
 * call back into QEMUD multiplexer operations
 * (qemud_multiplexer_connect/save/load) from a disconnect callback.
 */
extern void register_car_connection_callback(car_connection_callback_t callback,
                                             void* context);

/**
 * Unregister a previously registered Vehicle Hal connection callback.
 *
 * Removes entries matching |callback| (and |context|, if non-null).
 * Follows the same VmLock threading convention as register_car_callback().
 */
extern void unregister_car_connection_callback(
        car_connection_callback_t callback,
        void* context);

/**
 * Register a callback invoked synchronously under VmLock immediately before
 * outbound host->guest messages are sent to a connected Vehicle Hal client via
 * android_send_car_data().
 *
 * |callback| and |context| cannot be null. Registrations are deduplicated by
 * (|callback|, |context|). Follows the same VmLock threading convention as
 * register_car_callback().
 */
extern void register_car_send_callback(car_callback_t callback, void* context);

/**
 * Unregister a previously registered outbound Vehicle Hal send callback.
 *
 * Removes entries matching |callback| (and |context|, if non-null).
 * Follows the same VmLock threading convention as register_car_callback().
 */
extern void unregister_car_send_callback(car_callback_t callback,
                                         void* context);

/* initialize car data emulation */
extern void android_car_init(void);

/* send data to android vehicle hal */
extern void android_send_car_data(const char* msg, int msgLen);
ANDROID_END_HEADER