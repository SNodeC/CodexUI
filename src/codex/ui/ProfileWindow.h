// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
#pragma once
#include <QLocalServer>
#include <QLockFile>
#include <functional>
#include <memory>
#include <qiodevice.h>
#include <qobject.h>
#include <qstring.h>

class QWidget;

namespace codexui {
    // A manager-launched window exposes activation and profile management, never conversation operations.
    class ProfileWindow final : public QObject {
    public:
        explicit ProfileWindow(QObject* parent = nullptr);
        // 0: normal startup, 1: activated an existing window, -1: endpoint is owned elsewhere.
        [[nodiscard]] int prepare();
        [[nodiscard]] bool attach(QWidget& window, std::function<void(QIODevice*)> manage = {});

    private:
        QString socketPath_;
        std::unique_ptr<QLockFile> lock_;
        QLocalServer server_;
    };
} // namespace codexui
