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

#pragma once

#include <qobjectdefs.h>  // for Q_OBJECT

#include <QTimer>            // for QTimer
#include <QWidget>           // for QWidget
#include <cstdint>           // for int32_t, int64_t, uint64_t
#include <functional>        // for function
#include <initializer_list>  // for initializer_list
#include <memory>            // for shared_ptr, unique_ptr
#include <string>            // for string

#include "android/emulation/control/adb/AdbInterface.h"  // for AdbCommandPtr, AdbInterface
#include "ui_car-rotary-page.h"                          // for CarRotaryPage

class EmulatorQtWindow;
class QEvent;
class QObject;
class QPushButton;
class QWidget;
struct QCarDataAgent;

class CarRotaryPage : public QWidget {
    Q_OBJECT

public:
    explicit CarRotaryPage(QWidget* parent = 0);
    ~CarRotaryPage() override;
    void setCarDataAgent(const QCarDataAgent* agent);
    void setAdbInterface(android::emulation::AdbInterface* adb);
    void setEmulatorWindow(EmulatorQtWindow* eW);

private:
    friend class CarRotaryPageTest;

    void toggleButtonPressed(QPushButton* button,
                             int32_t keyCode,
                             int32_t rotaryDetents,
                             const std::string& label);
    void toggleButtonReleased(QPushButton* button,
                              int32_t keyCode,
                              int32_t rotaryDetents,
                              const std::string& label);
    void toggleIconTheme(QPushButton* button, const bool pressed);
    void executeLastPushButtonCmd();
    void sendKeyEvent(int32_t keyCode, int32_t action);
    void sendRotaryEvent(int32_t detents);
    void sendVhalProperty(int32_t propId,
                          std::initializer_list<int32_t> int32Values);
    void remaskButtons();
    bool eventFilter(QObject*, QEvent*) override;
    void checkRotaryControllerServiceTimer();
    void checkRotaryControllerService();
    bool isBootCompleted();

    std::unique_ptr<Ui::CarRotaryPage> mUi;
    EmulatorQtWindow* mEmulatorWindow;
    android::emulation::AdbInterface* mAdb;
    const QCarDataAgent* mCarDataAgent = nullptr;
    QTimer mLongPressTimer;
    QTimer mCheckTimer;
    int32_t mLastRotaryDetents = 0;
    uint64_t mRotaryEventSeq = 0;
    // The service check whose result hasn't been handled on the Qt thread yet.
    android::emulation::AdbCommandPtr mCheckCommand;
    // Reset by the destructor. ADB callbacks hold a weak_ptr to it and do
    // nothing once it has expired.
    std::shared_ptr<bool> mLifeToken = std::make_shared<bool>(true);
    // Replaces bootCompleted() in tests.
    std::function<bool()> mBootCompletedCallback;
};
