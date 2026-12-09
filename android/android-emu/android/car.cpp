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
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <utility>
#include <vector>

#define D(...) VERBOSE_PRINT(car, __VA_ARGS__)

#define DEBUG_TRANSPORT 0

#if DEBUG_TRANSPORT
#define T(...) VERBOSE_PRINT(car, __VA_ARGS__)
#else
#define T(...) ((void)0)
#endif

namespace {

struct CarDataCallback {
    void operator()(const char* msg, int msglen) const {
        func(msg, msglen, context);
    }

    bool operator==(const CarDataCallback& rhs) const {
        return func == rhs.func && context == rhs.context;
    }

    car_callback_t func;
    void* context;
};

struct CarConnectionCallback {
    void operator()(bool connected) const { func(connected, context); }

    bool operator==(const CarConnectionCallback& rhs) const {
        return func == rhs.func && context == rhs.context;
    }

    car_connection_callback_t func;
    void* context;
};

struct HwCarClientState;

// All fields of HwCar (_car) are synchronized under VmLock (BQL).
// Lock ordering: VmLock (BQL) -> g_qemud_client_global_lock (inside QEMUD).
// callbacks, connection_callbacks, and send_callbacks are heap-allocated and
// intentionally leaked so HwCar _car remains trivially destructible during
// process exit.
struct HwCar {
    QemudService* service;
    QemudClient* client;  // represents the Vehicle Hal on guest side
    HwCarClientState* client_state;
    uint64_t connection_gen;  // incremented on each connection state transition
    std::vector<CarDataCallback>*
            callbacks;  // callbacks to invoke when Vehicle Hal sends data.
    std::vector<CarConnectionCallback>*
            connection_callbacks;  // callbacks for VHAL connect/disconnect.
    std::vector<CarDataCallback>*
            send_callbacks;  // observers for outbound host->guest VHAL data.
};
HwCar _car{};

struct HwCarClientState {
    HwCar* car;
    QemudClient* client;
    bool notified_connected;
};

template <typename Entry>
bool isCallbackRegisteredLocked(const std::vector<Entry>& list,
                                const Entry& entry) {
    return entry.func != nullptr &&
           std::find(list.begin(), list.end(), entry) != list.end();
}

bool hasReadyCarClientLocked(const HwCar& hwCar) {
    return hwCar.client != nullptr && hwCar.client_state != nullptr &&
           hwCar.client_state->notified_connected;
}

void _notify_car_connection(HwCar& hwCar, bool connected) {
    const uint64_t gen = ++hwCar.connection_gen;
    if (hwCar.connection_callbacks != nullptr) {
        const auto callbacks_copy = *hwCar.connection_callbacks;
        for (const auto& cb : callbacks_copy) {
            if (hwCar.connection_gen != gen) {
                break;
            }
            if (isCallbackRegisteredLocked(*hwCar.connection_callbacks, cb)) {
                cb(connected);
            }
        }
    }
}

void _hwCarClient_ready(void* opaque) {
    auto* state = static_cast<HwCarClientState*>(opaque);
    if (state == nullptr || state->car == nullptr ||
        state->car->client != state->client || state->notified_connected) {
        return;
    }
    state->notified_connected = true;
    _notify_car_connection(*state->car, true);
}

void _hwCarClient_recv(void* opaque,
                       uint8_t* msg,
                       int msglen,
                       QemudClient* /*car*/) {
    T("%s: msg length %d", __func__, msglen);
    auto* state = static_cast<HwCarClientState*>(opaque);
    if (state == nullptr || state->car == nullptr ||
        state->car->client != state->client) {
        return;
    }
    HwCar* hwCar = state->car;

    if (hwCar->callbacks != nullptr) {
        const auto callbacks_copy = *hwCar->callbacks;
        for (const auto& cb : callbacks_copy) {
            if (isCallbackRegisteredLocked(*hwCar->callbacks, cb)) {
                cb(reinterpret_cast<const char*>(msg), msglen);
            }
        }
    }
}

void _hwCarClient_close(void* opaque) {
    auto* state = static_cast<HwCarClientState*>(opaque);
    if (state == nullptr) {
        return;
    }
    HwCar* car = state->car;
    QemudClient* closing_client = state->client;
    const bool was_notified = state->notified_connected;
    const bool is_active_client = (car != nullptr && closing_client != nullptr &&
                                   car->client == closing_client);
    if (is_active_client) {
        car->client = NULL;
        car->client_state = NULL;
    }
    delete state;
    if (is_active_client && was_notified) {
        _notify_car_connection(*car, false);
    }
}

QemudClient* _hwCar_connect(void* opaque,
                            QemudService* service,
                            int channel,
                            const char* client_param) {
    D("Car client connected");
    HwCar* car = (HwCar*)opaque;
    // Allow only one client -- Vehicle Hal. Loop in case a disconnect listener
    // re-entrantly connects another client before we bind the replacement.
    while (car->client != nullptr) {
        QemudClient* old_client = std::exchange(car->client, nullptr);
        HwCarClientState* old_state =
                std::exchange(car->client_state, nullptr);
        bool was_notified = false;
        if (old_state != nullptr) {
            was_notified = std::exchange(old_state->notified_connected, false);
        }
        qemud_client_close(old_client);
        // Notify disconnect here because detaching old_client above suppresses
        // disconnect notification in _hwCarClient_close, ensuring old_client is
        // completely closed before listeners reset and the replacement notifies
        // ready(true).
        if (was_notified) {
            _notify_car_connection(*car, false);
        }
    }
    auto* state = new HwCarClientState{car, nullptr, false};
    QemudClient* client =
            qemud_client_new(service, channel, client_param, state,
                             _hwCarClient_recv, _hwCarClient_close, NULL, NULL);
    state->client = client;
    qemud_client_set_framing(client, 1);
    qemud_client_set_ready_callback(client, _hwCarClient_ready);
    car->client = client;
    car->client_state = state;
    return client;
}

// Returns true only when a new entry is inserted. Existing registrations update
// |context| in place (when |deduplicateByFuncOnly| is true) and return false.
template <typename Entry, typename Func>
bool registerCallbackLocked(std::vector<Entry>*& list,
                            Func callback,
                            void* context,
                            bool deduplicateByFuncOnly) {
    if (callback == nullptr || context == nullptr) {
        D("%s: callback or context is invalid", __func__);
        return false;
    }
    const Entry entry{callback, context};
    if (list == nullptr) {
        list = new std::vector<Entry>();
    } else if (deduplicateByFuncOnly) {
        auto it = std::find_if(
                list->begin(), list->end(),
                [callback](const Entry& cb) { return cb.func == callback; });
        if (it != list->end()) {
            it->context = context;
            return false;
        }
    } else if (std::find(list->begin(), list->end(), entry) != list->end()) {
        return false;
    }
    list->push_back(entry);
    return true;
}

template <typename Entry, typename Func>
void unregisterCallbackLocked(std::vector<Entry>* list,
                              Func callback,
                              void* context) {
    if (callback == nullptr || list == nullptr) {
        return;
    }
    auto it = (context == nullptr)
                      ? std::remove_if(list->begin(), list->end(),
                                       [callback](const Entry& entry) {
                                           return entry.func == callback;
                                       })
                      : std::remove(list->begin(), list->end(),
                                    Entry{callback, context});
    list->erase(it, list->end());
}

}  // namespace

void android_car_init(void) {
    if (_car.service == nullptr) {
        // Car service have nothing to save and load
        _car.service = qemud_service_register("car", 0, &_car, _hwCar_connect,
                                              NULL, NULL);
        D("%s: car qemud service initialized", __func__);
    } else {
        D("%s: car qemud service already initialized", __func__);
    }
}

void register_car_callback(car_callback_t callback, void* context) {
    android::RecursiveScopedVmLockIfInstance vmlock;
    // Legacy data callbacks deduplicate on |callback| alone and update
    // |context| in place so callers re-registering without unregistering first
    // do not leak stale entries.
    registerCallbackLocked(_car.callbacks, callback, context,
                           /*deduplicateByFuncOnly=*/true);
}

void unregister_car_callback(car_callback_t callback, void* context) {
    android::RecursiveScopedVmLockIfInstance vmlock;
    unregisterCallbackLocked(_car.callbacks, callback, context);
}

void register_car_connection_callback(car_connection_callback_t callback,
                                      void* context) {
    android::RecursiveScopedVmLockIfInstance vmlock;
    if (!registerCallbackLocked(_car.connection_callbacks, callback, context,
                                /*deduplicateByFuncOnly=*/false)) {
        return;
    }
    if (hasReadyCarClientLocked(_car)) {
        callback(true, context);
    }
}

void unregister_car_connection_callback(car_connection_callback_t callback,
                                        void* context) {
    android::RecursiveScopedVmLockIfInstance vmlock;
    unregisterCallbackLocked(_car.connection_callbacks, callback, context);
}

void register_car_send_callback(car_callback_t callback, void* context) {
    android::RecursiveScopedVmLockIfInstance vmlock;
    registerCallbackLocked(_car.send_callbacks, callback, context,
                           /*deduplicateByFuncOnly=*/false);
}

void unregister_car_send_callback(car_callback_t callback, void* context) {
    android::RecursiveScopedVmLockIfInstance vmlock;
    unregisterCallbackLocked(_car.send_callbacks, callback, context);
}

void android_send_car_data(const char* msg, int msgLen) {
    // Lock ordering: Acquire VmLock (BQL) before reading _car.client and
    // calling qemud_client_send() to prevent racing with _hwCarClient_close().
    android::RecursiveScopedVmLockIfInstance vmlock;
    if (msg == nullptr || msgLen <= 0) {
        D("ignoring empty or null car message");
        return;
    }
    if (_car.service == nullptr) {
        D("pipe service is not initialized");
        return;
    }

    if (!hasReadyCarClientLocked(_car)) {
        D("no ready car client is connected");
        return;
    }
    if (_car.send_callbacks != nullptr) {
        const auto callbacks_copy = *_car.send_callbacks;
        for (const auto& cb : callbacks_copy) {
            if (!hasReadyCarClientLocked(_car)) {
                break;
            }
            if (isCallbackRegisteredLocked(*_car.send_callbacks, cb)) {
                cb(msg, msgLen);
            }
        }
    }
    if (!hasReadyCarClientLocked(_car)) {
        D("no ready car client is connected");
        return;
    }
    T("%s: Sent message length of %d", __func__, msgLen);
    qemud_client_send(_car.client, (const uint8_t*)msg, msgLen);
}
