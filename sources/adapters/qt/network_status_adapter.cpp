/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#include "adapters/qt/network_status_adapter.h"

#include <QTimer>

#ifdef Q_OS_ANDROID
    #include <QJniEnvironment>
    #include <QJniObject>
    #include <QtCore/qcoreapplication_platform.h>
#endif

namespace {
    constexpr int kOfflineDelayMs = 2000;

#ifdef Q_OS_ANDROID
    // A physical network Android itself validated: a Wi-Fi with no uplink counts as none, and an overlay network
    // an app lays on top neither helps nor hurts. An answer it cannot give counts as yes: dropping every
    // connection on a guess costs more than keeping a dead one
    bool android_has_network() {
        QJniEnvironment env;
        QJniObject      context = QNativeInterface::QAndroidApplication::context();
        if (!context.isValid()) {
            return true;
        }
        QJniObject name    = QJniObject::getStaticObjectField("android/content/Context",
                                                           "CONNECTIVITY_SERVICE",
                                                           "Ljava/lang/String;");
        QJniObject manager = context.callObjectMethod("getSystemService",
                                                      "(Ljava/lang/String;)Ljava/lang/Object;",
                                                      name.object<jstring>());
        if (env.checkAndClearExceptions() || !manager.isValid()) {
            return true;
        }
        QJniObject networks = manager.callObjectMethod("getAllNetworks", "()[Landroid/net/Network;");
        if (env.checkAndClearExceptions() || !networks.isValid()) {
            return true;
        }
        constexpr jint kTransportAppOverlay    = 4;
        constexpr jint kNetCapabilityInternet  = 12;
        constexpr jint kNetCapabilityValidated = 16;
        const auto     array                   = networks.object<jobjectArray>();
        const jsize    count                   = env->GetArrayLength(array);
        for (jsize i = 0; i < count; ++i) {
            QJniObject network = QJniObject::fromLocalRef(env->GetObjectArrayElement(array, i));
            QJniObject capabilities =
                manager.callObjectMethod("getNetworkCapabilities",
                                         "(Landroid/net/Network;)Landroid/net/NetworkCapabilities;",
                                         network.object());
            if (env.checkAndClearExceptions()) {
                return true;
            }
            if (!capabilities.isValid()
                || capabilities.callMethod<jboolean>("hasTransport", "(I)Z", kTransportAppOverlay)) {
                continue;
            }
            if (capabilities.callMethod<jboolean>("hasCapability", "(I)Z", kNetCapabilityInternet)
                && capabilities.callMethod<jboolean>("hasCapability", "(I)Z", kNetCapabilityValidated)) {
                return true;
            }
        }
        env.checkAndClearExceptions();
        return false;
    }
#endif
} // namespace

QtNetworkStatusAdapter::QtNetworkStatusAdapter(Sink sink, QObject* parent)
    : QObject(parent)
    , sink_(std::move(sink))
    , offline_delay_(new QTimer(this)) {
    offline_delay_->setSingleShot(true);
    offline_delay_->setInterval(kOfflineDelayMs);
    connect(offline_delay_, &QTimer::timeout, this, [this] {
        set_status(Status::Offline);
    });
#ifdef Q_OS_ANDROID
    android_poll_ = new QTimer(this);
    android_poll_->setInterval(kOfflineDelayMs / 2);
    connect(android_poll_, &QTimer::timeout, this, [this] {
        if (android_has_network()) {
            android_misses_ = 0;
            set_status(Status::Online);
        } else if (++android_misses_ >= 2) {
            set_status(Status::Offline);
        }
    });
#endif
    // The owner may still be moved to its own thread: timers and signals start there
    QMetaObject::invokeMethod(this, &QtNetworkStatusAdapter::start, Qt::QueuedConnection);
}

void QtNetworkStatusAdapter::start() {
#ifdef Q_OS_ANDROID
    set_status(android_has_network() ? Status::Online : Status::Offline);
    android_poll_->start();
#else
    auto* network_information = QNetworkInformation::instance();
    if (network_information == nullptr) {
        set_status(Status::Unknown);
        return;
    }

    on_reachability_changed(network_information->reachability());
    connect(network_information,
            &QNetworkInformation::reachabilityChanged,
            this,
            &QtNetworkStatusAdapter::on_reachability_changed);
#endif
}

void QtNetworkStatusAdapter::on_reachability_changed(QNetworkInformation::Reachability reachability) {
    switch (reachability) {
    case QNetworkInformation::Reachability::Unknown:
    case QNetworkInformation::Reachability::Disconnected:
    case QNetworkInformation::Reachability::Local:
    case QNetworkInformation::Reachability::Site:
        if (status_ != Status::Online) {
            set_status(Status::Offline);
        } else if (!offline_delay_->isActive()) {
            offline_delay_->start();
        }
        break;
    case QNetworkInformation::Reachability::Online:
        offline_delay_->stop();
        set_status(Status::Online);
        break;
    }
}

void QtNetworkStatusAdapter::set_status(Status status) {
    if (status_ == status) {
        return;
    }
    status_ = status;
    if (sink_) {
        sink_(status);
    }
}
