// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT

// SNode.C declares emit(); parse its headers before any Qt header defines the emit macro.
// clang-format off
#include "codex/Configuration.h"
#include "codex/FrontendSession.h"
#include <core/SNodeC.h>
#include <utils/Config.h>
#include "codex/MainWindow.h"
#include "codex/ui/ProfileWindow.h"
#include <QApplication>

#include <qcoreapplication.h>
#include <qguiapplication.h>
#include <qstring.h>

class QIODevice;
// clang-format on

int main(int argc, char* argv[]) {
    auto* configuration = utils::Config::configRoot.newSubCommand<codexui::codex::Configuration>();
    QApplication application(argc, argv);
    QGuiApplication::setDesktopFileName(QStringLiteral("codex-ui"));
    QCoreApplication::setApplicationName(QStringLiteral("CodexUI"));
    QGuiApplication::setApplicationDisplayName(QStringLiteral("CodexUI"));
    core::SNodeC::init(argc, argv);
    const bool configurationOnly = utils::Config::configRoot.isConfigOnly();
    codexui::ProfileWindow profileWindow;
    int result = 0;
    const int activation = configurationOnly ? 0 : profileWindow.prepare();
    if (activation < 0) {
        result = 1;
    } else if (activation == 0) {
        codexui::codex::FrontendSession session(*configuration);
        if (configurationOnly) {
            session.start(false);
            session.wait();
        } else {
            codexui::codex::MainWindow window(session);
            if (!profileWindow.attach(window, [&session](QIODevice* socket) {
                    session.manage(socket);
                })) {
                result = 1;
            } else {
                session.setRuntimeStoppedHandler([&application] {
                    application.quit();
                });
                session.start(true);
                window.show();
                result = application.exec();
                if (session.shutdown() > 0) {
                    result = 1;
                }
            }
        }
    }
    return result;
}
