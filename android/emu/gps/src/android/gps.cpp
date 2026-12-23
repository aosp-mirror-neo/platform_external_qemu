/* Copyright (C) 2007-2015 The Android Open Source Project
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
#include "android/gps.h"
#include "aemu/base/ThreadAnnotations.h"
#include "aemu/base/synchronization/Lock.h"
#include "android/emulation/serial_line.h"
#include "android/gps/PassiveGpsUpdater.h"
#include "android/utils/debug.h"
#include "android/utils/stralloc.h"
#include "host-common/VmLock.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

using android::emulation::PassiveGpsUpdater;

CSerialLine* android_gps_serial_line;
// Set to true to ping guest for location updates every few seconds
static bool s_enable_passive_location_update = true;
// Written by the UI and gRPC threads, read by the passive updater thread.
static std::atomic<bool> s_enable_gps_signal{true};
static bool s_enable_gnssgrpcv1 = false;

// The GGA satellite count field holds at most two digits.
static constexpr int kMaxGgaSatellites = 99;
static constexpr int64_t kSecondsPerDay = 86400;

struct UtcDateTime {
    int hour;
    int minute;
    int second;
    int day;
    int month;
    int twoDigitYear;
};

// Converts Unix seconds to UTC time-of-day and proleptic Gregorian calendar
// date using Howard Hinnant's civil_from_days algorithm. This is thread-safe
// and handles negative, post-2038, and far-future timestamps where platform
// gmtime() can fail or overflow.
static UtcDateTime utcDateTimeFromUnixSeconds(int64_t totalSeconds) {
    constexpr int64_t kSecondsPerHour = 3600;
    constexpr int64_t kSecondsPerMinute = 60;
    constexpr int64_t kDaysFromCivilEpochToUnixEpoch = 719468;
    constexpr int64_t kDaysPer400YearEra = 146097;

    const int64_t secOfDay =
            ((totalSeconds % kSecondsPerDay) + kSecondsPerDay) % kSecondsPerDay;
    int64_t days = totalSeconds / kSecondsPerDay;
    if (totalSeconds < 0 && totalSeconds % kSecondsPerDay != 0) {
        --days;
    }

    const int64_t z = days + kDaysFromCivilEpochToUnixEpoch;
    const int64_t era =
            (z >= 0 ? z : z - (kDaysPer400YearEra - 1)) / kDaysPer400YearEra;
    const uint64_t doe = static_cast<uint64_t>(z - era * kDaysPer400YearEra);
    const uint64_t yoe =
            (doe - doe / 1460 + doe / 36524 - doe / (kDaysPer400YearEra - 1)) /
            365;
    const int64_t y = static_cast<int64_t>(yoe) + era * 400;
    const uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const uint64_t mp = (5 * doy + 2) / 153;
    const int day = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
    const int month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    const int64_t year = y + (month <= 2 ? 1 : 0);

    return UtcDateTime{
            static_cast<int>(secOfDay / kSecondsPerHour),
            static_cast<int>((secOfDay / kSecondsPerMinute) %
                             kSecondsPerMinute),
            static_cast<int>(secOfDay % kSecondsPerMinute),
            day,
            month,
            static_cast<int>(((year % 100) + 100) % 100),
    };
}

// Lock hierarchy:
//   VmLock (BQL) -> s_observers_mutex -> s_set_location_mutex ->
//       g_qemud_client_global_lock
// Any function that acquires both VmLock and s_set_location_mutex (including
// functions that call android_gps_send_nmea() -> qemud_service_broadcast()
// while holding s_set_location_mutex) MUST acquire VmLock first to prevent
// ABBA deadlocks with callers invoked from the QEMU main loop under BQL.
// s_observers_mutex is always acquired after releasing s_set_location_mutex,
// so observers may safely call android_gps_get_location() under it.
static android::base::StaticLock s_set_location_mutex;
static android_gps_location_callback_t s_location_callback
        GUARDED_BY(s_set_location_mutex) = nullptr;

void android_gps_register_location_callback(android_gps_location_callback_t callback) {
    const android::base::AutoLock lock(s_set_location_mutex);
    s_location_callback = callback;
}

struct GpsLocationObserver {
    uint64_t id;
    void* context;
    android_gps_location_observer_t callback;
};

// Lock hierarchy:
//   VmLock (BQL) -> s_observers_mutex -> s_set_location_mutex ->
//       g_qemud_client_global_lock
// Always acquired after releasing s_set_location_mutex (callers on QEMU's main
// looper may still hold VmLock, so observers may read via
// android_gps_get_location() / android_gps_get_gps_signal() but must never
// acquire VmLock or call mutating/registration android_gps_* APIs). Held across
// observer dispatch and removal so android_gps_remove_location_observer() acts
// as a synchronous barrier against in-flight callbacks.
static android::base::StaticLock s_observers_mutex;
static uint64_t s_next_observer_id GUARDED_BY(s_observers_mutex) = 1;

// Immortal observer storage matching StaticLock's lifetime to avoid static
// destruction order issues at process exit.
static std::vector<GpsLocationObserver>& location_observers() {
    static auto* observers = new std::vector<GpsLocationObserver>();
    return *observers;
}

static void notify_location_observers() {
    const android::base::AutoLock lock(s_observers_mutex);
    for (const auto& observer : location_observers()) {
        observer.callback(observer.context);
    }
}

uint64_t android_gps_add_location_observer(
        void* context,
        android_gps_location_observer_t callback) {
    if (!callback) {
        return 0;
    }
    const android::base::AutoLock lock(s_observers_mutex);
    const uint64_t id = s_next_observer_id++;
    location_observers().push_back(GpsLocationObserver{id, context, callback});
    return id;
}

void android_gps_remove_location_observer(uint64_t observer_id) {
    if (observer_id == 0) {
        return;
    }
    const android::base::AutoLock lock(s_observers_mutex);
    auto& observers = location_observers();
    observers.erase(
            std::remove_if(observers.begin(), observers.end(),
                           [observer_id](const GpsLocationObserver& obs) {
                               return obs.id == observer_id;
                           }),
            observers.end());
}
std::unique_ptr<PassiveGpsUpdater> s_updater;

// Last state of the gps, initial coordinates point to Googleplex.
double s_latitude GUARDED_BY(s_set_location_mutex) = 39.237256;
double s_longitude GUARDED_BY(s_set_location_mutex) = -123.150032;
double s_metersElevation GUARDED_BY(s_set_location_mutex) = 0;
double s_speedKnots GUARDED_BY(s_set_location_mutex) = 0;
double s_headingDegrees GUARDED_BY(s_set_location_mutex) = 0;
int s_nSatellites GUARDED_BY(s_set_location_mutex) = 4;

#define D(...) VERBOSE_PRINT(gps, __VA_ARGS__)

typedef void (*android_gnssgrpcv1_send_nmea_func)(const char*, int);

static android_gnssgrpcv1_send_nmea_func s_gnssgrpcv1_send_nmea = NULL;

void android_gps_send_nmea(const char* sentence) {
    if (sentence == NULL)
        return;

    D("sending '%s'", sentence);

    // Lock ordering: VmLock (BQL) must be held before writing to the GPS
    // QEMUD serial line.
    android::RecursiveScopedVmLockIfInstance vmlock;
    if (android_gps_serial_line == NULL) {
        D("missing GPS channel, ignored");
        return;
    }

    if (s_enable_gnssgrpcv1) {
        if (s_gnssgrpcv1_send_nmea) {
            s_gnssgrpcv1_send_nmea(sentence, strlen(sentence));
        }
        return;
    }
    android_serialline_write(android_gps_serial_line, (const uint8_t*)sentence,
                             strlen(sentence));
    android_serialline_write(android_gps_serial_line, (const uint8_t*)"\n", 1);
}

void android_gps_send_gnss(const char* sentence) {
    if (sentence == NULL)
        return;

    // Lock ordering: VmLock (BQL) must be held before writing to the GPS
    // QEMUD serial line.
    android::RecursiveScopedVmLockIfInstance vmlock;
    if (android_gps_serial_line == NULL) {
        D("missing GPS channel, ignored");
        return;
    }

    D("sending '%s'", sentence);

    char temp[1024];
    snprintf(temp, sizeof(temp), "$GPGNSSv1,%s", sentence);

    if (s_enable_gnssgrpcv1) {
        // TODO: handle gnss input
        return;
    }

    android_serialline_write(android_gps_serial_line, (const uint8_t*)temp,
                             strlen(temp));
    android_serialline_write(android_gps_serial_line, (const uint8_t*)"\n", 1);
}

// must match
// https://android.googlesource.com/platform/hardware/interfaces/+/refs/heads/master/gnss/common/utils/default/FixLocationParser.cpp
static void send_location_to_device_gnssrpcv1(double latitude,
                                              double longitude,
                                              double metersElevation,
                                              double speedKnots,
                                              double headingDegrees,
                                              const struct timeval* time)
        REQUIRES(s_set_location_mutex) {
    constexpr double kAccuracyMeters = 1;
    constexpr double kAccuracySpeed = .5;
    constexpr double kAccuracyHeading = 2;
    constexpr int kUnused = 0;

    const double speedMetersPerSecond = speedKnots / 1.94384;
    char buf[128];
    const long long int tMs = time->tv_usec / 1000 + time->tv_sec * 1000LL;
    const int len = snprintf(buf, sizeof(buf),
                             "$GnssRpcV1,%d,%g,%g,%g,%g,%g,%g,%lld,%g,%g,%d",
                             kUnused,
                             latitude, longitude, metersElevation,
                             speedMetersPerSecond, kAccuracyMeters,
                             headingDegrees, tMs,
                             kAccuracySpeed, kAccuracyHeading,
                             kUnused);

    if (s_gnssgrpcv1_send_nmea) {
        s_gnssgrpcv1_send_nmea(buf, len);
    }
}

/**
Sends the current location to the device. Callers should have the
s_set_location_mutex.


@param latitude The current latitude, in decimal degrees.
@param longitude The current longitude, in decimal degrees.
@param metersElevation The current elevation, in meters.
@param speedKnots The current speed, in knots.
@param headingDegrees The current heading, in degrees.
@param nSatellites The number of satellites being used to calculate the location.
@param time The current time.
*/
static void send_location_to_device_internal(double latitude,
                                             double longitude,
                                             double metersElevation,
                                             double speedKnots,
                                             double headingDegrees,
                                             int nSatellites,
                                             const struct timeval* time)
        REQUIRES(s_set_location_mutex) {
    STRALLOC_DEFINE(msgStr);
    STRALLOC_DEFINE(elevationStr);
    char* elevStrPtr;

    int latDeg, latMin, latFraction;
    int lngDeg, lngMin, lngFraction;
    char hemiNS, hemiEW;
    // Read once so both sentences agree if the signal is toggled meanwhile.
    const bool hasSignal = s_enable_gps_signal.load();

    // GPGGA format overview:
    //    time of fix      123519     12:35:19 UTC
    //    latitude         4807.038   48 degrees, 07.038 minutes
    //    north/south      N or S
    //    longitude        01131.000  11 degrees, 31. minutes
    //    east/west        E or W
    //    fix quality      1          standard GPS fix
    //    satellites       1 to 12    number of satellites being tracked
    //    HDOP             <dontcare> horizontal dilution
    //    altitude         546.       altitude above sea-level
    //    altitude units   M          to indicate meters
    //    diff             <dontcare> height of sea-level above ellipsoid
    //    diff units       M          to indicate meters (should be <dontcare>)
    //    dgps age         <dontcare> time in seconds since last DGPS fix
    //    dgps sid         <dontcare> DGPS station id

    // time->tv_sec is elapsed seconds since epoch, UTC.
    const UtcDateTime utc =
            utcDateTimeFromUnixSeconds(static_cast<int64_t>(time->tv_sec));

    stralloc_add_format(msgStr, "$GPGGA,%02d%02d%02d", utc.hour, utc.minute,
                        utc.second);

    // Latitude
    hemiNS = 'N';
    if (latitude < 0) {
        hemiNS = 'S';
        latitude = -latitude;
    }
    latDeg = (int)latitude;
    latitude = 60 * (latitude - latDeg);
    latMin = (int)latitude;
    latFraction = 10000 * (latitude - latMin);
    stralloc_add_format(msgStr, ",%02d%02d.%04d,%c", latDeg, latMin,
                        latFraction, hemiNS);

    // Longitude
    hemiEW = 'E';
    if (longitude < 0) {
        hemiEW = 'W';
        longitude = -longitude;
    }
    lngDeg = (int)longitude;
    longitude = 60 * (longitude - lngDeg);
    lngMin = (int)longitude;
    lngFraction = 10000 * (longitude - lngMin);
    stralloc_add_format(msgStr, ",%02d%02d.%04d,%c", lngDeg, lngMin,
                        lngFraction, hemiEW);

    // Fix quality, satellite count and an empty dilution field. Without a
    // signal there is no fix and no satellite in use.
    const int fixQuality = hasSignal ? 1 : 0;
    const int satellites =
            hasSignal ? std::clamp(nSatellites, 0, kMaxGgaSatellites) : 0;
    stralloc_add_format(msgStr, ",%d,%d,", fixQuality, satellites);

    // Altitude (to 0.1 meter precision) + bogus diff
    // Make sure elevation is formatted with a decimal point instead of comma.
    // setlocale isn't used because of thread safety concerns.
    stralloc_add_format(elevationStr, "%.1f", metersElevation);
    for (elevStrPtr = stralloc_cstr(elevationStr); *elevStrPtr; ++elevStrPtr) {
        if (*elevStrPtr == ',') {
            *elevStrPtr = '.';
            break;
        }
    }
    stralloc_add_format(msgStr, ",%s,M,0.,M", stralloc_cstr(elevationStr));
    stralloc_reset(elevationStr);

    // Bogus rest and checksum
    stralloc_add_str(msgStr, ",,,*47");

    // Send it
    android_gps_send_nmea(stralloc_cstr(msgStr));

    // Free it
    stralloc_reset(msgStr);

    // GPRMC format overview:
    // GPRMC,220516,A,5133.82,N,00042.24,W,173.8,231.8,130694,004.2,W*70
    //         1    2    3    4    5     6    7    8      9     10  11 12
    //      1  220516     Time Stamp
    //      2  A          validity - A-ok, V-invalid
    //      3  5133.82    current Latitude
    //      4  N          North/South
    //      5  00042.24   current Longitude
    //      6  W          East/West
    //      7  173.8      Speed in knots
    //      8  231.8      True course
    //      9  130694     Date Stamp (13 June 1994)
    //     10  004.2      Variation
    //     11  W          East/West
    //     12  *70        checksum

    STRALLOC_DEFINE(rmcStr);

    // Time
    stralloc_add_format(rmcStr, "$GPRMC,%02d%02d%02d,A", utc.hour, utc.minute,
                        utc.second);

    // Latitude
    stralloc_add_format(rmcStr, ",%02d%02d.%04d,%c", latDeg, latMin,
                        latFraction, hemiNS);

    // Longitude
    stralloc_add_format(rmcStr, ",%02d%02d.%04d,%c", lngDeg, lngMin,
                        lngFraction, hemiEW);

    // Speed in knots, course
    if (headingDegrees < 0.0)
        headingDegrees += 360.0;
    stralloc_add_format(rmcStr, ",%.2f,%.2f", speedKnots, headingDegrees);

    // Date (DDMMYY UTC)
    stralloc_add_format(rmcStr, ",%02d%02d%02d", utc.day, utc.month,
                        utc.twoDigitYear);

    if (s_enable_gnssgrpcv1) {
        // TODO: fix checksum
        stralloc_add_format(rmcStr, ",,,W*47");
    } else {
        // Magnetic variation, cksum (both bogus)
        stralloc_add_format(rmcStr, ",0.0,W*47");
    }

    // Send it
    if (hasSignal) {
        android_gps_send_nmea(stralloc_cstr(rmcStr));
    }

    // Free it
    stralloc_reset(rmcStr);
}

int android_gps_get_location(double* outLatitude,
                             double* outLongitude,
                             double* outMetersElevation,
                             double* outVelocityKnots,
                             double* outHeading,
                             int* outNSatellites) {
    // Note: This does not retrieve the gps state from the actual device
    // which means that it is possible to observe a gps state that is
    // different from what is actually reported in the device.
    // 2 cases:
    //
    // - Someone managed to fake the gps coordinates from inside the device
    // - Android itself has not yet sampled this value. (Usually 1hz)
    const android::base::AutoLock lock(s_set_location_mutex);
    if (outLatitude)
        *outLatitude = s_latitude;
    if (outLongitude)
        *outLongitude = s_longitude;
    if (outMetersElevation)
        *outMetersElevation = s_metersElevation;
    if (outVelocityKnots)
        *outVelocityKnots = s_speedKnots;
    if (outHeading)
        *outHeading = s_headingDegrees;
    if (outNSatellites)
        *outNSatellites = s_nSatellites;

    return 0;
}

////////////////////////////////////////////////////////////
//
// android_gps_send_location
//
// Send a GPS location to the AVD using an NMEA sentence
//
// Inputs: latitude:        Degrees
//         longitude:       Degrees
//         metersElevation: Meters above sea level
//         speedKnots:      Speed in knots
//         headingDegrees:  Heading -180..+360, 0=north, 90=east
//         nSatellites:     Number of satellites used
//         time:            UTC, in the format provided
//                          by gettimeofday()
void android_gps_send_location(double latitude,
                               double longitude,
                               double metersElevation,
                               double speedKnots,
                               double headingDegrees,
                               int nSatellites,
                               const struct timeval* time) {
    android_gps_location_callback_t location_callback = nullptr;
    {
        // Lock ordering: Always acquire VmLock (BQL) BEFORE
        // s_set_location_mutex.
        android::RecursiveScopedVmLockIfInstance vmlock;
        const android::base::AutoLock lock(s_set_location_mutex);

        s_latitude = latitude;
        s_longitude = longitude;
        s_metersElevation = metersElevation;
        s_speedKnots = speedKnots;
        s_headingDegrees = headingDegrees;
        s_nSatellites = nSatellites;

        if (s_enable_gnssgrpcv1) {
            send_location_to_device_gnssrpcv1(latitude, longitude, metersElevation,
                                            speedKnots, headingDegrees, time);
        } else {
            send_location_to_device_internal(latitude, longitude, metersElevation,
                                            speedKnots, headingDegrees, nSatellites,
                                            time);
        }
        location_callback = s_location_callback;
    }

    // Call outside of the lock to prevent deadlocks
    if (location_callback) {
        location_callback();
    }
    notify_location_observers();
}

void android_gps_refresh() {
    // Lock ordering: Always acquire VmLock (BQL) BEFORE s_set_location_mutex.
    android::RecursiveScopedVmLockIfInstance vmlock;
    const android::base::AutoLock lock(s_set_location_mutex);
    timeval timeVal = {};
    gettimeofday(&timeVal, nullptr);

    if (s_enable_gnssgrpcv1) {
        send_location_to_device_gnssrpcv1(
            s_latitude, s_longitude, s_metersElevation, s_speedKnots,
            s_headingDegrees, &timeVal);
    } else {
        send_location_to_device_internal(
            s_latitude, s_longitude, s_metersElevation, s_speedKnots,
            s_headingDegrees, s_nSatellites, &timeVal);
    }
}

void android_gps_set_passive_update(bool enable) {
    s_enable_passive_location_update = enable;
    if (enable) {
        // Start updater.
        s_updater = std::make_unique<PassiveGpsUpdater>(android_gps_refresh);
    } else {
        s_updater.reset();
    }
}

void android_gps_enable_gnssgrpcv1() {
    s_enable_gnssgrpcv1 = true;
}

bool android_gps_get_passive_update() {
    return s_enable_passive_location_update;
}

void android_gps_set_send_nmea_func(void* fptr) {
    android_gnssgrpcv1_send_nmea_func myf =
            (android_gnssgrpcv1_send_nmea_func)(fptr);
    s_gnssgrpcv1_send_nmea = myf;
}

bool android_gps_get_gps_signal() {
    return s_enable_gps_signal.load();
}

void android_gps_set_gps_signal(bool enable) {
    if (s_enable_gps_signal.exchange(enable) != enable) {
        notify_location_observers();
    }
}
