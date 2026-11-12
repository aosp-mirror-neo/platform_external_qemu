// Copyright (C) 2020 The Android Open Source Project
//
// This software is licensed under the terms of the GNU General Public
// License version 2, as published by the Free Software Foundation, and
// may be copied, distributed, and modified under those terms.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

#include "android/skin/qt/extended-pages/car-rotary-page.h"

#include <QtCore/qglobal.h>                              // for Q_OS_MAC
#include <qcoreevent.h>                                  // for QEvent (ptr only)
#include <qstring.h>                                     // for operator+, operat...

#include <QAbstractButton>                               // for QAbstractButton
#include <QBitmap>                                       // for QBitmap
#include <QCoreApplication>                              // for QCoreApplication
#include <QEvent>       // for QEvent
#include <QHash>        // for QHash
#include <QIcon>        // for QIcon
#include <QLabel>       // for QLabel
#include <QList>        // for QList
#include <QMetaObject>  // for QMetaObject
#include <QPixmap>      // for QPixmap
#include <QPushButton>  // for QPushButton
#include <QScreen>      // for QSettings
#include <QSettings>    // for QSettings
#include <QSize>        // for QSize
#include <QVariant>     // for QVariant
#include <utility>      // for move

#include "aemu/base/async/ThreadLooper.h"                // for ThreadLooper
#include "android/skin/backend-defs.h"
#include "android/base/system/System.h"                  // for System
#include "android/emulation/control/adb/AdbInterface.h"  // for AdbInterface
#include "android/emulation/control/car_data_agent.h"    // for QCarDataAgent
#include "android/emulation/control/ServiceUtils.h"      // for bootCompleted
#include "android/console.h"                             // for android_hw
#include "android/settings-agent.h"                      // for SettingsTheme
#include "android/skin/qt/emulator-qt-window.h"          // for EmulatorQtWindow
#include "android/skin/qt/extended-pages/common.h"       // for getSelectedTheme
#include "android/skin/qt/stylesheet.h"                  // for stylesheetValues

// TODO: (b/120444474) rename ERROR_INVALID_OPERATION & remove this, since it is
// defined in windows.h & redefined in VehicleHalProto.proto, causing conflicts.
#undef ERROR
#undef ERROR_INVALID_OPERATION
#include "VehicleHalProto.pb.h"
#include "android/skin/qt/extended-pages/car-data-emulation/vehicle_constants_generated.h"

class QObject;
class QPushButton;
class QWidget;

using android::base::System;
using android::emulation::AdbInterface;
using emulator::EmulatorMessage;
using std::string;

/* set to 1 for debugging */
#define DEBUG 0

#if DEBUG >= 1
#define D(...) VERBOSE_PRINT(car_rotary, __VA_ARGS__)
#else
#define D(...) (void)0
#endif

static const System::Duration kAdbCommandTimeoutMs = 3000;

// Interval for mCheckTimer in milliseconds.
static const int kCheckTimerIntervalMs = 5000;

CarRotaryPage::CarRotaryPage(QWidget* parent)
        : QWidget(parent), mAdb(nullptr), mUi(new Ui::CarRotaryPage()), mEmulatorWindow(NULL) {
    mUi->setupUi(this);

    // Temporarily hide mouse wheel widgets until mouse wheel scroll is implemented.
    // TODO(agathaman): renable widgets when mouse wheel scroll is implemented.
    mUi->carrotary_enableMouseWheel_label->setVisible(false);
    mUi->carrotary_enableMouseWheel_checkbox->setVisible(false);
    mUi->carrotary_warningMessage->setVisible(false);

    // Start a timer to check whether car rotary service is running.
    // Timer will stop when detected that rotary service is running.
    checkRotaryControllerServiceTimer();

    const struct {
        QPushButton* button;
        int32_t keyCode;
        int32_t rotaryDetents;
        string label;
    } buttons[] {
            {mUi->carrotary_upButton, 280, 0, "Up"},
            {mUi->carrotary_downButton, 281, 0, "Down"},
            {mUi->carrotary_leftButton, 282, 0, "Left"},
            {mUi->carrotary_rightButton, 283, 0, "Right"},
            {mUi->carrotary_clickButton, 23, 0, "Click"},
            {mUi->carrotary_counterclockwiseButton, 0, -1, "CCW rotation"},
            {mUi->carrotary_clockwiseButton, 0, 1, "CW rotation"},
            {mUi->carrotary_backButton, 4, 0, "Back"},
            {mUi->carrotary_homeButton, 3, 0, "Home"}};

    for (const auto& button_info : buttons) {
        QPushButton* button = button_info.button;
        const int32_t keyCode = button_info.keyCode;
        const int32_t rotaryDetents = button_info.rotaryDetents;
        const string& label = button_info.label;
        connect(button, &QPushButton::pressed,
                [button, keyCode, rotaryDetents, label, this]() {
                    toggleButtonPressed(button, keyCode, rotaryDetents, label);
                });
        connect(button, &QPushButton::released,
                [button, keyCode, rotaryDetents, label, this]() {
                    toggleButtonReleased(button, keyCode, rotaryDetents, label);
                });
    }

    QObject::connect(&mLongPressTimer, &QTimer::timeout, this,
                     &CarRotaryPage::executeLastPushButtonCmd);

    remaskButtons();
    installEventFilter(this);
}

CarRotaryPage::~CarRotaryPage() {
    // Turn every pending ADB callback into a no-op: cancel() alone doesn't
    // guarantee that a callback won't run after this.
    mLifeToken.reset();
    mCheckTimer.stop();
    mLongPressTimer.stop();
    if (mCheckCommand) {
        mCheckCommand->cancel();
    }
}

void CarRotaryPage::setCarDataAgent(const QCarDataAgent* agent) {
    if (agent == nullptr) {
        D("car data agent null");
    }
    mCarDataAgent = agent;
}

void CarRotaryPage::setAdbInterface(android::emulation::AdbInterface* adb) {
    mAdb = adb;
}

void CarRotaryPage::setEmulatorWindow(EmulatorQtWindow* eW) {
    mEmulatorWindow = eW;
}

void CarRotaryPage::toggleButtonPressed(
        QPushButton* button,
        int32_t keyCode,
        int32_t rotaryDetents,
        const string& label) {
    D("%s button pressed", label.c_str());
    toggleIconTheme(button, /* pressed= */ true);

    if (keyCode != 0) {
        sendKeyEvent(keyCode,
                     static_cast<int32_t>(
                             emulator::VehicleHwKeyInputAction::ACTION_DOWN));
        return;
    }

    // Only handle long press for rotation buttons. Other buttons are handled by released.
    if (button != mUi->carrotary_counterclockwiseButton &&
            button != mUi->carrotary_clockwiseButton) {
        return;
    }

    int longPressIntervalMs = mUi->carrotary_longPressInterval->text().toInt();

    // If the long-press interval is zero, return since we don't want to be sending rotation
    // events every 0 seconds. Zero could be a result of the parse from carrotary_longPressInterval
    // failing or the user inputting the value 0 into the Qtextedit.
    if (longPressIntervalMs == 0) {
        return;
    }

    mLastRotaryDetents = rotaryDetents;

    mLongPressTimer.setSingleShot(false);
    mLongPressTimer.setInterval(longPressIntervalMs);
    mLongPressTimer.start();
}

void CarRotaryPage::toggleButtonReleased(
        QPushButton* button,
        int32_t keyCode,
        int32_t rotaryDetents,
        const string& label) {
    D("%s button released", label.c_str());
    toggleIconTheme(button, /* pressed= */ false);
    if (mLongPressTimer.isActive()) {
        mLongPressTimer.stop();
    }

    if (rotaryDetents != 0) {
        sendRotaryEvent(rotaryDetents);
        return;
    }
    if (keyCode != 0) {
        sendKeyEvent(keyCode,
                     static_cast<int32_t>(
                             emulator::VehicleHwKeyInputAction::ACTION_UP));
    }
}

void CarRotaryPage::toggleIconTheme(QPushButton* button, const bool pressed) {
    SettingsTheme theme = getSelectedTheme();
    QString iconName =
            button->property(pressed ? "themeIconNamePressed" : "themeIconName").toString();
    if (!iconName.isNull()) {
        QString resName = ":/" + Ui::stylesheetValues(theme)[Ui::THEME_PATH_VAR] + "/" + iconName;
        button->setIcon(QIcon(resName));
    }
}

void CarRotaryPage::executeLastPushButtonCmd() {
    if (mLastRotaryDetents != 0) {
        sendRotaryEvent(mLastRotaryDetents);
    }
}

void CarRotaryPage::sendKeyEvent(int32_t keyCode, int32_t action) {
    sendVhalProperty(
            static_cast<int32_t>(emulator::VehicleProperty::HW_KEY_INPUT),
            {action, keyCode,
             static_cast<int32_t>(emulator::VehicleDisplay::MAIN)});
}

void CarRotaryPage::sendRotaryEvent(int32_t detents) {
    sendVhalProperty(
            static_cast<int32_t>(emulator::VehicleProperty::HW_ROTARY_INPUT),
            {static_cast<int32_t>(emulator::RotaryInputType::
                                          ROTARY_INPUT_TYPE_SYSTEM_NAVIGATION),
             detents, static_cast<int32_t>(emulator::VehicleDisplay::MAIN)});
}

void CarRotaryPage::sendVhalProperty(
        int32_t propId,
        std::initializer_list<int32_t> int32Values) {
    const QCarDataAgent* agent = mCarDataAgent;
    if (agent == nullptr || agent->sendCarData == nullptr) {
        return;
    }
    EmulatorMessage msg;
    msg.set_msg_type(emulator::MsgType::SET_PROPERTY_CMD);
    msg.set_status(emulator::Status::RESULT_OK);
    auto* val = msg.add_value();
    val->set_prop(propId);
    val->set_area_id(0);
    for (int32_t v : int32Values) {
        val->add_int32_values(v);
    }
    // Append a monotonically increasing sequence number to int64_values so
    // AIDL VHAL FakeVehicleHardware (ON_VALUE_CHANGE) does not deduplicate
    // consecutive identical key or rotation events (e.g., repeated rotary
    // detents or a repeated ACTION_DOWN after a missed ACTION_UP).
    val->add_int64_values(static_cast<int64_t>(++mRotaryEventSeq));
    string msgString;
    if (msg.SerializeToString(&msgString)) {
        android::base::ThreadLooper::runOnMainLooper(
                [agent, msgString = std::move(msgString)]() {
                    agent->sendCarData(msgString.c_str(), msgString.length());
                });
    } else {
        D("Failed to serialize rotary emulator message.");
    }
}

void CarRotaryPage::remaskButtons() {
    for (QPushButton* button : findChildren<QPushButton*>()) {
        const QString icon_name = button->property("themeIconName").toString();
        if (!icon_name.isNull()) {
            // Mask the button to only its non-transparent pixels
            // (Note we care only about the shape of the button
            //  here, so :/dark/ and :/light/ are equivalent.)
            //
            // Caution: This requires that the button icon be displayed
            //          at its natural size.
            const QPixmap mask_pixmap(":/light/" + icon_name);

            // HACK: On windows/linux, on normal-density screens,
            // and on OS X with retina display,
            // the mask will end up being too big for the button, so it needs
            // to be scaled down.
            double dpr = 1;
#ifndef Q_OS_MAC
            QScreen* scr = this->screen();
            if (scr) {
                dpr = scr->logicalDotsPerInch() / SizeTweaker::BaselineDpi;
            }
#endif
            button->setMask(QBitmap::fromPixmap(
                    mask_pixmap.mask().scaled(button->size() * dpr)));
            button->setStyleSheet("border: none;");
        }
    }
}

bool CarRotaryPage::eventFilter(QObject* o, QEvent* event) {
    if (event->type() == QEvent::ScreenChangeInternal) {
        // When moved across screens, masks on buttons need to
        // be adjusted according to screen density.
        remaskButtons();
    }
    return QWidget::eventFilter(o, event);
}

void CarRotaryPage::checkRotaryControllerServiceTimer() {
    QObject::connect(&mCheckTimer, &QTimer::timeout, this,
            &CarRotaryPage::checkRotaryControllerService);
    mCheckTimer.setSingleShot(false);
    mCheckTimer.setInterval(kCheckTimerIntervalMs);
    mCheckTimer.start();
}

void CarRotaryPage::checkRotaryControllerService() {
    if (!mAdb) {
        D("ADB interface unavailable");
        return;
    }
    if (mCheckCommand) {
        // The previous check hasn't been handled on the Qt thread yet.
        return;
    }
    if (isBootCompleted()) {
        std::weak_ptr<bool> weakToken = mLifeToken;
        mCheckCommand = mAdb->runAdbCommand(
                {"shell",
                 "ps -A | grep \"com.android.car.rotary\" | awk '{print $9}'"},
                // Runs on the ADB thread: hand the result to the Qt thread
                // instead of touching the page, its widgets or its timers here.
                [this,
                 weakToken](const android::emulation::OptionalAdbCommandResult&
                                    result) {
                    if (weakToken.expired()) {
                        return;
                    }
                    string line;
                    bool isRunning = false;
                    if (result && result->exit_code == 0 && result->output) {
                        while (getline(*(result->output), line)) {
                            if (line.find("com.android.car.rotary") !=
                                std::string::npos) {
                                isRunning = true;
                                break;
                            }
                        }
                    }
                    if (auto* app = QCoreApplication::instance()) {
                        QMetaObject::invokeMethod(
                                app,
                                [this, weakToken, isRunning]() {
                                    if (weakToken.expired()) {
                                        return;
                                    }
                                    mCheckCommand.reset();
                                    mUi->carrotary_warningMessage->setVisible(
                                            !isRunning);
                                    if (isRunning) {
                                        D("car rotary service is running, stopping check timer");
                                        mCheckTimer.stop();
                                    }
                                },
                                Qt::QueuedConnection);
                    }
                },
                kAdbCommandTimeoutMs, true);
    }
}

bool CarRotaryPage::isBootCompleted() {
    if (mBootCompletedCallback) {
        return mBootCompletedCallback();
    }
    // We don't want to block and wait at all for results.
    return android::emulation::control::bootCompleted(std::chrono::milliseconds(0));
}
