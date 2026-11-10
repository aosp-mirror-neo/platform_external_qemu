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
#include "android/car.h"

#include "aemu/base/utils/stream.h"
#include "android/console.h"
#include "android/emulation/android_qemud.h"
#include "android/utils/debug.h"
#include "android/utils/system.h"
#include "host-common/VmLock.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#define D(...) VERBOSE_PRINT(car, __VA_ARGS__)

#define DEBUG_TRANSPORT 0

#if DEBUG_TRANSPORT
#define T(...) VERBOSE_PRINT(car, __VA_ARGS__)
#else
#define T(...) ((void)0)
#endif

struct CarDataCallback {
    car_callback_t func;
    void* context;
};

// All fields of HwCar (_car) are synchronized under VmLock (BQL).
// Lock ordering: VmLock (BQL) -> g_qemud_client_global_lock (inside QEMUD).
// callbacks is heap-allocated and intentionally leaked so static HwCar _car[1]
// remains trivially destructible during process exit.
struct HwCar {
    QemudService* service;
    QemudClient* client;  // represents the Vehicle Hal on guest side
    std::vector<CarDataCallback>*
            callbacks;  // callbacks to invoke when Vehicle Hal sends data.
};
static HwCar _car[1] = {};

static void _hwCarClient_recv(void* opaque,
                              uint8_t* msg,
                              int msglen,
                              QemudClient* car) {
    T("%s: msg length %d", __func__, msglen);
    HwCar* hwCar = (HwCar*)opaque;

    if (hwCar->callbacks != nullptr) {
        const auto callbacks_copy = *hwCar->callbacks;
        for (const auto& cb : callbacks_copy) {
            if (cb.func != nullptr) {
                cb.func((char*)msg, msglen, cb.context);
            }
        }
    }
}

static void _hwCarClient_close(void* opaque) {
    auto car = static_cast<HwCar*>(opaque);
    if (car->client != nullptr) {
        qemud_client_close(car->client);
        car->client = NULL;
    }
}

static QemudClient* _hwCar_connect(void* opaque,
                                   QemudService* service,
                                   int channel,
                                   const char* client_param) {
    D("Car client connected");
    HwCar* car = (HwCar*)opaque;
    // Allow only one client -- Vehical Hal
    if (car->client != nullptr) {
        qemud_client_close(car->client);
    }
    QemudClient* client =
            qemud_client_new(service, channel, client_param, opaque,
                             _hwCarClient_recv, _hwCarClient_close, NULL, NULL);
    qemud_client_set_framing(client, 1);
    car->client = client;
    return client;
}

void android_car_init(void) {
    HwCar* car = _car;
    if (car->service == nullptr) {
        // Car service have nothing to save and load
        car->service = qemud_service_register("car", 0, car, _hwCar_connect,
                                              NULL, NULL);
        D("%s: car qemud service initialized", __func__);
    } else {
        D("%s: car qemud service already initialized", __func__);
    }
}

void register_car_callback(car_callback_t callback, void* context) {
    android::RecursiveScopedVmLockIfInstance vmlock;
    HwCar* car = _car;
    if (callback == nullptr || context == nullptr) {
        D("%s: callback or context is invalid", __func__);
        return;
    }
    if (car->callbacks == nullptr) {
        car->callbacks = new std::vector<CarDataCallback>();
    }
    // Each listener subsystem (CarDataPage, CarImpl) uses a distinct static
    // callback function pointer. Keying deduplication on |callback| and
    // updating |context| in place prevents dangling duplicate entries if a
    // listener instance is re-created without explicitly unregistering first.
    for (auto& cb : *car->callbacks) {
        if (cb.func == callback) {
            cb.context = context;
            return;
        }
    }
    car->callbacks->push_back({callback, context});
}

void unregister_car_callback(car_callback_t callback, void* context) {
    android::RecursiveScopedVmLockIfInstance vmlock;
    HwCar* car = _car;
    if (callback == nullptr || car->callbacks == nullptr) {
        return;
    }
    for (auto it = car->callbacks->begin(); it != car->callbacks->end(); ++it) {
        if (it->func == callback &&
            (context == nullptr || it->context == context)) {
            car->callbacks->erase(it);
            return;
        }
    }
}

void android_send_car_data(const char* msg, int msgLen) {
    // Lock ordering: Acquire VmLock (BQL) before reading _car->client and
    // calling qemud_client_send() to prevent racing with _hwCarClient_close().
    android::RecursiveScopedVmLockIfInstance vmlock;
    if (_car->service == nullptr) {
        D("pipe service is not initialized");
        return;
    }

    if (_car->client == nullptr) {
        D("no car client is connected");
        return;
    }
    T("%s: Sent message length of %d", __func__, );
    qemud_client_send(_car->client, (const uint8_t*)msg, msgLen);
}
