/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#pragma once

#include <functional>

#include <QObject>
#include <QtNetwork/QNetworkInformation>

#include "network/network_status.h"

class QTimer;

class QtNetworkStatusAdapter final : public QObject {
public:
    using Status = ExtraChain::Core::NetworkStatus::Status;
    using Sink   = std::function<void(Status)>;

    explicit QtNetworkStatusAdapter(Sink sink, QObject* parent = nullptr);

private:
    void start();
    void on_reachability_changed(QNetworkInformation::Reachability reachability);
    void set_status(Status status);

    Sink   sink_;
    Status status_ = Status::Offline;
    // The system reports offline for a moment whenever a virtual interface comes or goes; acting on that
    // would drop every peer connection for nothing
    QTimer* offline_delay_ = nullptr;
#ifdef Q_OS_ANDROID
    // Qt's reachability on Android reads offline for minutes while the network works
    QTimer* android_poll_   = nullptr;
    int     android_misses_ = 0;
#endif
};
