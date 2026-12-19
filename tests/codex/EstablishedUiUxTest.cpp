// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT

#include "TimingPolicy.h"
#include "codex/AttachmentDraft.h"
#include "codex/AttachmentInput.h"
#include "codex/ConnectionDialog.h"
#include "codex/FileSelectionDialog.h"
#include "codex/NewThreadDialog.h"
#include "codex/TurnSettingsPolicy.h"
#include "codex/TurnSettingsWidget.h"
#include "codex/UiStatus.h"
#include "codex/middle/ComposerPane.h"
#include "codex/middle/ConversationCards.h"
#include "codex/middle/ConversationItemModel.h"
#include "codex/middle/ConversationView.h"
#include "codex/middle/MiddleRegionWidget.h"
#include "codex/middle/MiddleTypes.h"
#include "codex/middle/ThreadPane.h"
#include "codex/nodegraph/NodeGraph.h"
#include "codex/nodegraph/Value.h"
#include "codex/ui/ExpandingPromptEditor.h"
#include "codex/ui/NodeGraphUiAdapter.h"
#include "codex/ui/UiStyle.h"
#include "codex/ui/UiViewState.h"

#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QCoreApplication>
#include <QCursor>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QImage>
#include <QLabel>
#include <QLayout>
#include <QLineEdit>
#include <QLocalServer>
#include <QMenu>
#include <QMimeData>
#include <QPointer>
#include <QProcess>
#include <QProxyStyle>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QSpinBox>
#include <QSplitter>
#include <QStyleFactory>
#include <QTemporaryDir>
#include <QTextCursor>
#include <QTextEdit>
#include <QThread>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QUrl>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <qabstractbutton.h>
#include <qabstractitemmodel.h>
#include <qabstractslider.h>
#include <qaction.h>
#include <qbytearray.h>
#include <qbytearrayview.h>
#include <qchar.h>
#include <qcolor.h>
#include <qcontainerfwd.h>
#include <qcoreevent.h>
#include <qdialog.h>
#include <qfiledevice.h>
#include <qflags.h>
#include <qfont.h>
#include <qfontmetrics.h>
#include <qframe.h>
#include <qicon.h>
#include <qiodevice.h>
#include <qlayoutitem.h>
#include <qlist.h>
#include <qmargins.h>
#include <qnamespace.h>
#include <qnumeric.h>
#include <qobject.h>
#include <qobjectdefs.h>
#include <qpalette.h>
#include <qpixmap.h>
#include <qpoint.h>
#include <qpointingdevice.h>
#include <qrect.h>
#include <qrgb.h>
#include <qsize.h>
#include <qstring.h>
#include <qstringalgorithms.h>
#include <qswap.h>
#include <qtenvironmentvariables.h>
#include <qtreeview.h>
#include <qtypeinfo.h>
#include <qtypes.h>
#include <qvariant.h>
#include <qwidget.h>
#include <ranges>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace codexui::codex::middle {
namespace {

    ComposerPane::Actions attachmentActions();

    bool expect(bool condition, const char* message) {
        if (condition)
            return true;
        std::cerr << "FAILED: " << message << '\n';
        return false;
    }

bool changed(ConversationView::ReconciliationResult result) {
  return result == ConversationView::ReconciliationResult::Changed;
}

void sendKey(codexui::ExpandingPromptEditor &editor, int key,
             Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
  QKeyEvent event(QEvent::KeyPress, key, modifiers);
  QCoreApplication::sendEvent(&editor, &event);
}

bool promptKeyboardAndFocusContract() {
  codexui::ExpandingPromptEditor editor;
  editor.resize(480, 80);
  editor.show();
  QCoreApplication::processEvents();
  editor.activateWindow();
  editor.setFocus(Qt::TabFocusReason);
  QCoreApplication::processEvents();
  std::cerr << "prompt focus diagnostics: visible=" << editor.isVisible()
            << " active=" << editor.isActiveWindow()
            << " focus=" << editor.hasFocus()
            << " activeWindow=" << QApplication::activeWindow()
            << " focusWidget=" << QApplication::focusWidget() << '\n';
  bool result =
      expect(editor.hasFocus(), "the prompt acquires native keyboard focus");
  int submissions = 0;
  QObject::connect(&editor, &codexui::ExpandingPromptEditor::submitRequested,
                   [&] { ++submissions; });
  editor.setPlainText(QStringLiteral("prompt"));
  editor.moveCursor(QTextCursor::End);
  sendKey(editor, Qt::Key_Return);
  result &= expect(submissions == 1 && editor.hasFocus(),
                   "Return submits without losing prompt focus");
  editor.setPlainText(QStringLiteral("prompt"));
  editor.moveCursor(QTextCursor::End);
  sendKey(editor, Qt::Key_Return, Qt::ShiftModifier);
  result &= expect(submissions == 1 &&
                       editor.toPlainText() == QStringLiteral("prompt\n"),
                   "Shift+Return inserts a newline without submission");
  result &= expect(editor.accessibleName() == QStringLiteral("Message Codex"),
                   "the prompt retains its accessible identity");
  return result;
}

bool promptDropCursorContract() {
  codexui::ExpandingPromptEditor editor;
  editor.resize(480, 80);
  editor.show();
  editor.activateWindow();
  editor.setFocus();
  const int originalFlashTime = QApplication::cursorFlashTime();
  QApplication::setCursorFlashTime(0);
  editor.setPlainText(QStringLiteral("cursor probe"));
  QCoreApplication::processEvents();
  const auto capture = [&](int key) {
    sendKey(editor, key);
    QCoreApplication::processEvents();
    return editor.viewport()->grab().toImage();
  };
  const QImage start = capture(Qt::Key_Home);
  const QPoint startPosition = editor.cursorRect().center();
  const QImage end = capture(Qt::Key_End);
  bool result = expect(start != end, "cursor movement changes visible pixels");
  int attachments = 0;
  QObject::connect(&editor, &codexui::ExpandingPromptEditor::attachmentInput,
                   [&](const QMimeData *) { ++attachments; });
  QMimeData files;
  files.setUrls({QUrl::fromLocalFile(QStringLiteral("/tmp/cursor-probe.txt"))});
  for (int scenario = 0; scenario < 4; ++scenario) {
    const auto actions = scenario == 1 ? Qt::MoveAction
                                     : Qt::CopyAction | Qt::MoveAction;
    const QPoint position = editor.cursorRect().center();
    QDragEnterEvent enter(position, actions, &files, Qt::LeftButton,
                          Qt::NoModifier);
    QCoreApplication::sendEvent(editor.viewport(), &enter);
    QDragMoveEvent move(position, actions, &files, Qt::LeftButton,
                        Qt::NoModifier);
    QCoreApplication::sendEvent(editor.viewport(), &move);
    result &= expect(enter.isAccepted() && move.isAccepted(),
                     "attachment drag reaches the editor before completion");
    const int before = attachments;
    if (scenario == 3) {
      QDragLeaveEvent leave;
      QCoreApplication::sendEvent(editor.viewport(), &leave);
    } else {
      editor.setReadOnly(scenario == 2);
      QDropEvent drop(position, actions, &files, Qt::LeftButton,
                      Qt::NoModifier);
      drop.setDropAction(Qt::MoveAction);
      QCoreApplication::sendEvent(editor.viewport(), &drop);
      result &= expect(scenario == 0
                           ? drop.isAccepted() && drop.dropAction() == Qt::CopyAction
                           : !drop.isAccepted(),
                       "attachments are copied or rejected, never moved");
      editor.setReadOnly(false);
    }
    result &= expect(attachments == before + (scenario == 0 ? 1 : 0) &&
                         editor.toPlainText() == QStringLiteral("cursor probe"),
                     "only accepted drops emit attachments and retain draft text");
    const QImage movedStart = capture(Qt::Key_Home);
    const QImage movedEnd = capture(Qt::Key_End);
    result &= expect(movedStart == start && movedEnd == end,
                     "completed, rejected and cancelled drops restore the visible cursor");
    for (const auto type : {QEvent::MouseButtonPress, QEvent::MouseButtonRelease}) {
      QMouseEvent mouse(type, startPosition,
                        editor.viewport()->mapToGlobal(startPosition),
                        Qt::LeftButton,
                        type == QEvent::MouseButtonPress ? Qt::LeftButton : Qt::NoButton,
                        Qt::NoModifier);
      QCoreApplication::sendEvent(editor.viewport(), &mouse);
    }
    QCoreApplication::processEvents();
    result &= expect(editor.textCursor().position() == 0 &&
                         editor.viewport()->grab().toImage() == start,
                     "mouse placement moves the visible cursor after a drop");
    QApplication::setCursorFlashTime(100);
    editor.clearFocus();
    editor.setFocus();
    const QImage initial = editor.viewport()->grab().toImage();
    bool blinked = false;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 500 && !blinked) {
      QCoreApplication::processEvents();
      blinked = editor.viewport()->grab().toImage() != initial;
      QThread::msleep(5);
    }
    result &= expect(blinked, "cursor visibly blinks after attachment drag completion");
    QApplication::setCursorFlashTime(0);
    capture(Qt::Key_End);
  }
  QApplication::setCursorFlashTime(originalFlashTime);
  return result;
}

bool promptAttachmentAdmission() {
  QTemporaryDir files;
  QStringList paths;
  bool result = expect(files.isValid(), "attachment fixture directory exists");
  for (int index = 0; index < 17; ++index) {
    const QString path =
        files.filePath(QStringLiteral("file %1.dat").arg(index));
    QFile file(path);
    result &= expect(file.open(QIODevice::WriteOnly) && file.write("data") == 4,
                     "attachment fixture file is readable");
    paths.push_back(path);
  }
  std::vector<AttachmentDraft> draft;
  result &=
      expect(!appendAttachmentFiles(draft, paths).isEmpty() && draft.empty(),
             "over-limit batches are rejected without partial admission");
  paths.removeLast();
  result &= expect(appendAttachmentFiles(draft, paths).isEmpty() &&
                       draft.size() == 16,
                   "the shared picker/drop admission accepts sixteen files");
  const auto original = draft;
  result &=
      expect(appendAttachmentFiles(draft, paths).isEmpty() && draft == original,
             "duplicate files do not consume attachment slots");
  draft.clear();
  result &= expect(
      !appendAttachmentFiles(draft, {paths.front(), files.path()}).isEmpty() &&
          draft.empty(),
      "directories reject the whole batch rather than becoming file links");
  result &= expect(
      !appendAttachmentFiles(draft, {files.filePath("missing")}).isEmpty(),
      "missing files are rejected");
  QMimeData mixed;
  mixed.setUrls(
      {QUrl::fromLocalFile(paths.front()), QUrl("https://example.com/file")});
  result &=
      expect(!appendAttachmentInput(draft, mixed).isEmpty() && draft.empty(),
             "mixed local and remote drops cannot silently lose files");
  return result;
}

ComposerPane::Actions attachmentActions() {
    static QTemporaryDir server;
    ComposerPane::Actions actions;
    actions.workspace = [] {
        return server.path();
    };
    actions.filesystem = [] {
        return [](QObject*, std::string method, nlohmann::json parameters, auto complete) {
            QString error;
            nlohmann::json result = {{"entries", nlohmann::json::array()}};
            const auto path = QString::fromStdString(parameters.at("path"));
            if (method == "fs/writeFile") {
                QFile file(path);
                const auto bytes = QByteArray::fromBase64(QByteArray::fromStdString(parameters.at("dataBase64")));
                if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size()) {
                    error = "Upload failed";
                }
            } else if (method == "fs/getMetadata") {
                result = {{"isFile", QFileInfo(path).isFile()}};
            } else {
                for (const auto& entry : QDir(path).entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot)) {
                    result["entries"].push_back(
                        {{"fileName", entry.fileName().toStdString()}, {"isDirectory", entry.isDir()}, {"isFile", entry.isFile()}});
                }
            }
            complete(result, error.toStdString());
        };
    };
    return actions;
}

bool promptFileDialogContract() {
    QTemporaryDir files;
    QStringList paths;
    bool result = true;
    for (int index = 0; index < 17; ++index) {
        const auto path = files.filePath(QString("image-%1.png").arg(index));
        QFile file(path);
        result &= expect(file.open(QIODevice::WriteOnly) && file.write("pixels") == 6, "local picker fixture exists");
        paths.push_back(path);
    }
    ComposerPane composer;
    composer.show();
    composer.setCanSubmit(true);
    composer.promptEditor()->setPlainText("Retain this prompt");
    QString error;
    auto actions = attachmentActions();
    actions.attachmentError = [&](QString value) {
        error = value;
    };
    composer.setActions(actions);
    QToolButton* attach = nullptr;
    for (auto* button : composer.findChildren<QToolButton*>()) {
        if (button->accessibleName() == "Attach files") {
            attach = button;
        }
    }
    const auto open = [&] {
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        if (attach) {
            attach->click();
        }
        auto* selection = dynamic_cast<FileSelectionDialog*>(QApplication::activeModalWidget());
        result &= expect(selection != nullptr, "Attach opens the shared selection dialog");
        return selection;
    };
    const auto choose = [&](FileSelectionDialog* selection, QStringList chosen, bool local) {
        if (selection) {
            selection->findChild<QComboBox*>("selectionSource")->setCurrentIndex(local ? 0 : 1);
            auto* field = selection->findChild<QLineEdit*>("codexWorkspaceDirectory");
            field->setText(local ? files.path() : actions.workspace());
            for (auto* button : selection->findChildren<QPushButton*>()) {
                if (button->accessibleName() == "Open entered directory") {
                    button->click();
                }
            }
            auto* list = selection->findChild<QTreeWidget*>();
            QElapsedTimer listing;
            listing.start();
            while (list->topLevelItemCount() == 0 && listing.elapsed() < 2000) {
                QCoreApplication::processEvents();
                QThread::msleep(1);
            }

            for (int index = 0; index < list->topLevelItemCount(); ++index) {
                auto* row = list->topLevelItem(index);
                row->setSelected(chosen.contains(row->data(0, Qt::UserRole).toString()));
            }
            for (auto* button : selection->findChildren<QPushButton*>()) {
                if (button->text() == "Upload and attach" || button->text() == "Attach selected files") {
                    button->click();
                }
            }
        }
        QElapsedTimer timer;
        timer.start();
        while (attach && !attach->isEnabled() && error.isEmpty() && timer.elapsed() < 2000) {
            QCoreApplication::processEvents();
            QThread::msleep(1);
        }
        QCoreApplication::processEvents();
    };
    if (auto* dialog = open()) {
        dialog->reject();
    }
    result &= expect(composer.attachments().empty(), "cancel adds no attachments");
    choose(open(), paths, true);
    result &= expect(composer.attachments().empty() && !error.isEmpty(), "over-limit selection admits no partial batch");
    error.clear();
    choose(open(), {paths[0], paths[1]}, true);
    result &= expect(error.isEmpty() && composer.attachments().size() == 2, "local files upload before admission");
    for (const auto& attachment : composer.attachments()) {
        result &= expect(attachment.path.starts_with(actions.workspace().toStdString()) && attachment.dataBase64.empty() &&
                             !attachment.localPath.empty(),
                         "admitted files have server paths and no upload payload");
        QFile uploaded(QString::fromStdString(attachment.path));
        result &=
            expect(uploaded.open(QIODevice::ReadOnly) && uploaded.readAll() == "pixels", "uploaded file bytes match the local selection");
    }
    const auto retained = composer.attachments();
    auto* observer = open();
    composer.setCanSubmit(false);
    choose(observer, {paths[2]}, true);
    result &= expect(composer.attachments() == retained && !error.isEmpty(), "loss of control preserves populated attachments");
    composer.setCanSubmit(true);
    error.clear();
    choose(open(), {paths[0]}, true);
    result &= expect(composer.attachments() == retained, "selecting a local file again does not duplicate the attachment");
    if (auto* dialog = open()) {
        dialog->reject();
    }
    result &= expect(composer.attachments() == retained, "cancel preserves populated attachments");
    auto* stale = open();
    composer.clearDraft();
    choose(stale, {paths[2]}, true);
    result &= expect(composer.attachments().empty(), "retired drafts reject pending selections");
    auto failure = attachmentActions();
    failure.filesystem = [] {
        return [](QObject*, std::string, nlohmann::json, auto complete) {
            complete({}, "Server denied access");
        };
    };
    failure.attachmentError = [&](QString value) {
        error = value;
    };
    composer.setActions(failure);
    error.clear();
    choose(open(), {paths[0]}, true);
    result &= expect(composer.attachments().empty() && !error.isEmpty(), "failed upload remains unsent and visible");
    result &= expect(composer.promptEditor()->toPlainText().isEmpty(), "a retired draft remains retired through selection");
    return result;
}

bool uploadCompletionPreservesInputOrder() {
    QTemporaryDir files;
    QStringList paths;
    bool result = true;
    for (const auto* name : {"first.png", "second.png"}) {
        QFile file(files.filePath(name));
        result &= expect(file.open(QIODevice::WriteOnly) && file.write("pixels") == 6, "ordered upload fixture exists");
        paths.push_back(file.fileName());
    }
    ComposerPane composer;
    composer.setCanSubmit(true);
    auto actions = attachmentActions();
    std::vector<std::function<void(nlohmann::json, std::string)>> completions;
    actions.filesystem = [&] {
        return [&](QObject*, std::string method, nlohmann::json, auto complete) {
            result &= expect(method == "fs/writeFile", "paste uploads use the server write operation");
            completions.push_back(std::move(complete));
        };
    };
    composer.setActions(actions);
    for (const auto& path : paths) {
        QMimeData source;
        source.setUrls({QUrl::fromLocalFile(path)});
        composer.promptEditor()->attachmentInput(&source);
    }
    QElapsedTimer timer;
    timer.start();
    while (completions.size() < 2 && timer.elapsed() < 2000) {
        QCoreApplication::processEvents();
        QThread::msleep(1);
    }
    result &= expect(completions.size() == 2 && composer.attachments().empty(), "independent uploads are admitted only after completion");
    if (completions.size() == 2) {
        composer.setCanSubmit(false);
        completions[1]({}, "");
        completions[0]({}, "");
        result &= expect(composer.attachments().size() == 2 && composer.attachments()[0].name == "first.png" &&
                             composer.attachments()[1].name == "second.png",
                         "completed uploads attach in authored order while Send is unavailable");
    }
    return result;
}

bool failedUploadBatchIsAtomic() {
    QTemporaryDir files;
    QList<QUrl> urls;
    bool result = true;
    for (const auto* name : {"first.png", "second.png"}) {
        QFile file(files.filePath(name));
        result &= expect(file.open(QIODevice::WriteOnly) && file.write("pixels") == 6, "atomic upload fixture exists");
        urls.push_back(QUrl::fromLocalFile(file.fileName()));
    }
    ComposerPane composer;
    composer.setCanSubmit(true);
    composer.promptEditor()->setPlainText("Keep authored text");
    auto actions = attachmentActions();
    std::vector<std::function<void(nlohmann::json, std::string)>> completions;
    QString error;
    actions.attachmentError = [&](QString value) {
        error = value;
    };
    actions.filesystem = [&] {
        return [&](QObject*, std::string, nlohmann::json, auto complete) {
            completions.push_back(std::move(complete));
        };
    };
    composer.setActions(actions);
    QMimeData source;
    source.setUrls(urls);
    composer.promptEditor()->attachmentInput(&source);
    QElapsedTimer timer;
    timer.start();
    while (completions.empty() && timer.elapsed() < 2000) {
        QCoreApplication::processEvents();
        QThread::msleep(1);
    }
    result &= expect(completions.size() == 1 && composer.attachments().empty(), "an upload batch is not admitted while pending");
    if (completions.size() == 1) {
        auto first = completions[0];
        first({}, "");
        result &=
            expect(completions.size() == 2 && composer.attachments().empty(), "a successful first upload does not admit a partial batch");
        if (completions.size() == 2) {
            auto second = completions[1];
            second({}, "Second upload denied");
        }
    }
    result &= expect(composer.attachments().empty() && error == "Second upload denied" &&
                         composer.promptEditor()->toPlainText() == "Keep authored text",
                     "a later upload failure preserves the draft and admits none of the batch");
    return result;
}

bool manualWorkspaceDoesNotWaitForBrowsing() {
    std::function<void(nlohmann::json, std::string)> pending;
    FileSelectionDialog dialog("/old", nullptr, {}, {}, [&](QObject*, std::string, nlohmann::json, auto complete) {
        pending = std::move(complete);
    });
    dialog.show();
    auto* path = dialog.findChild<QLineEdit*>("codexWorkspaceDirectory");
    path->setText("/typed-on-server");
    bool result = expect(dialog.selectedDirectory() == "/typed-on-server", "manual workspace overrides a pending listing");
    for (auto* button : dialog.findChildren<QPushButton*>()) {
        if (button->text() == "Select workspace") {
            result &= expect(button->isEnabled(), "manual workspace admission does not await filesystem browsing");
            button->click();
        }
    }
    result &= expect(dialog.result() == QDialog::Accepted, "Return/default acceptance remains independent of obsolete browsing");
    if (pending) {
        pending({{"entries", {{{"fileName", "stale"}, {"isDirectory", true}}}}}, "");
    }
    result &= expect(dialog.selectedDirectory() == "/typed-on-server" && dialog.findChild<QTreeWidget*>()->topLevelItemCount() == 0,
                     "an obsolete listing cannot replace a manually entered workspace");
    return result;
}

bool sharedFileSelectionContract() {
    QFile source(CODEXUI_FILE_SELECTION_CONTRACT_PATH);
    bool result = expect(source.open(QIODevice::ReadOnly), "shared file-selection fixture opens");
    const auto fixture = nlohmann::json::parse(source.readAll().toStdString());
    const auto directory = fixture.at("serverDirectory").get<std::string>();
    const auto local = fixture.at("local");
    std::vector<nlohmann::json> writes;
    ComposerPane composer;
    composer.show();
    composer.setCanSubmit(true);
    auto actions = attachmentActions();
    actions.workspace = [&] {
        return QString::fromStdString(directory);
    };
    actions.filesystem = [&] {
        return [&](QObject*, std::string method, nlohmann::json parameters, auto complete) {
            if (method == "fs/readDirectory") {
                complete({{"entries", fixture.at("entries")}}, "");
            } else if (method == "fs/getMetadata") {
                complete({{"isFile", parameters.at("path").get<std::string>() != directory}}, "");
            } else {
                writes.push_back(parameters);
                complete(nlohmann::json::object(), "");
            }
        };
    };
    composer.setActions(actions);
    QToolButton* attach = nullptr;
    for (auto* button : composer.findChildren<QToolButton*>()) {
        if (button->accessibleName() == "Attach files") {
            attach = button;
        }
    }
    if (attach) {
        attach->click();
    }
    auto* picker = dynamic_cast<FileSelectionDialog*>(QApplication::activeModalWidget());
    result &= expect(picker != nullptr, "shared fixture opens the native attachment picker");
    if (picker) {
        auto* list = picker->findChild<QTreeWidget*>();
        for (int index = 0; index < list->topLevelItemCount(); ++index) {
            auto* row = list->topLevelItem(index);
            row->setSelected(!row->data(0, Qt::UserRole + 1).toBool());
        }
        for (auto* button : picker->findChildren<QPushButton*>()) {
            if (button->text() == "Attach selected files") {
                button->click();
            }
        }
    }
    nlohmann::json selected = nlohmann::json::array();
    for (const auto& file : composer.attachments()) {
        selected.push_back({{"path", file.path}, {"name", file.name}, {"mimeType", file.mimeType}, {"size", file.size}});
    }
    result &= expect(selected == fixture.at("attachments") && writes.empty(),
                     "native remote descriptors match the shared fixture without uploading");
    composer.clearDraft();
    QTemporaryDir files;
    QFile file(files.filePath(QString::fromStdString(local.at("name").get<std::string>())));
    const auto bytes = QByteArray::fromBase64(QByteArray::fromStdString(local.at("dataBase64").get<std::string>()));
    result &= expect(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(), "shared local bytes exist");
    file.close();
    QMimeData input;
    input.setUrls({QUrl::fromLocalFile(file.fileName())});
    composer.promptEditor()->attachmentInput(&input);
    QElapsedTimer timer;
    timer.start();
    while (composer.attachments().empty() && timer.elapsed() < 2000) {
        QCoreApplication::processEvents();
        QThread::msleep(1);
    }
    result &=
        expect(writes.size() == 1 && writes[0].at("dataBase64") == local.at("dataBase64"), "native upload matches the shared byte fixture");
    if (!composer.attachments().empty()) {
        const auto& uploaded = composer.attachments().front();
        result &=
            expect(uploaded.name == local.at("name").get<std::string>() && uploaded.mimeType == local.at("mimeType").get<std::string>() &&
                       uploaded.size == local.at("size").get<std::int64_t>() && uploaded.path.starts_with(directory + '/') &&
                       uploaded.dataBase64.empty(),
                   "native local upload matches the shared descriptor contract");
    }
    return result;
}

bool selectionSourcesShareOneView() {
    QTemporaryDir local;
    QFile localFile(local.filePath("local.png"));
    bool result = expect(localFile.open(QIODevice::WriteOnly) && localFile.write("local bytes") == 11, "local source fixture exists");
    localFile.close();
    std::vector<std::string> requests;
    FileSelectionDialog::Filesystem access = [&](QObject*, std::string method, nlohmann::json parameters, auto complete) {
        requests.push_back(method);
        const auto path = parameters.value("path", "");
        if (method == "fs/getMetadata") {
            complete({{"isFile", path.ends_with("remote.png")}}, "");
        } else {
            complete({{"entries", {{{"fileName", "project"}, {"isDirectory", true}}, {{"fileName", "remote.png"}, {"isFile", true}}}}}, "");
        }
    };
    FileSelectionDialog picker("/server-only", nullptr, {}, {}, access, true);
    picker.show();
    auto* source = picker.findChild<QComboBox*>("selectionSource");
    auto* view = picker.findChild<QTreeWidget*>();
    auto* path = picker.findChild<QLineEdit*>("codexWorkspaceDirectory");
    result &= expect(source && source->currentText() == "App-server" && view && view->topLevelItemCount() == 3,
                     "server listing is populated through the server API");
    if (view && source && path) {
        view->findItems("remote.png", Qt::MatchExactly, 0).first()->setSelected(true);
        result &= expect(picker.selectedFiles() == QStringList{"/server-only/remote.png"} && !QFileInfo::exists("/server-only/remote.png"),
                         "remote files can be selected without opening frontend paths");
        const auto sheet = view->styleSheet();
        const auto headers = view->headerItem()->text(0);
        source->setCurrentIndex(0);
        path->setText(local.path());
        for (auto* button : picker.findChildren<QPushButton*>()) {
            if (button->accessibleName() == "Open entered directory") {
                button->click();
            }
        }
        QElapsedTimer timer;
        timer.start();
        while (view->topLevelItemCount() == 0 && timer.elapsed() < 2000) {
            QCoreApplication::processEvents();
            QThread::msleep(1);
        }
        result &= expect(picker.findChild<QTreeWidget*>() == view && view->styleSheet() == sheet && view->headerItem()->text(0) == headers,
                         "switching source retains the same view and styling");
        result &= expect(source->currentText() == "This computer" && picker.uploadDirectory() == "/server-only",
                         "local browsing names its machine and preserves the explicit server upload destination");
        if (view->topLevelItemCount()) {
            view->findItems("local.png", Qt::MatchExactly, 0).first()->setSelected(true);
        }
        result &= expect(picker.selectedFiles() == QStringList{localFile.fileName()}, "local source selects local files");
        const auto evidence = qEnvironmentVariable("CODEXUI_TEST_EVIDENCE_DIR");
        if (!evidence.isEmpty()) {
            QDir().mkpath(evidence);
            result &= expect(picker.grab().save(evidence + "/picker-local.png"), "local picker evidence saved");
        }
        source->setCurrentIndex(1);
        if (!evidence.isEmpty()) {
            result &= expect(picker.grab().save(evidence + "/picker-server.png"), "server picker evidence saved");
        }
        path->setText("/server-only/remote.png");
        for (auto* button : picker.findChildren<QPushButton*>()) {
            if (button->accessibleName() == "Open entered directory") {
                button->click();
            }
        }
        result &= expect(picker.selectedFiles() == QStringList{"/server-only/remote.png"},
                         "a manually entered server filename is resolved through metadata");
        for (auto* button : picker.findChildren<QPushButton*>()) {
            if (button->text() == "Attach selected files") {
                button->click();
            }
        }
        result &= expect(picker.result() == QDialog::Accepted, "a server file can be accepted without uploading it");
    }
    FileSelectionDialog workspace("/server-only", nullptr, "Target", {}, access);
    auto* directories = workspace.findChild<QTreeWidget*>();
    auto* ownership = workspace.findChild<QComboBox*>("selectionSource");
    result &= expect(directories && directories->topLevelItemCount() == 2 && !ownership && !workspace.localFiles(),
                     "workspace selection shows only app-server directories with no source switch");
    if (directories && directories->topLevelItemCount()) {
        directories->findItems("project", Qt::MatchExactly, 0).first()->setSelected(true);
    }
    result &= expect(workspace.selectedDirectory() == "/server-only/project", "the chosen workspace is an app-server path");
    return result;
}

bool desktopFileBrowserContract() {
    class ActivationStyle final : public QProxyStyle {
    public:
        explicit ActivationStyle(bool single)
            : QProxyStyle(QStyleFactory::create("Fusion"))
            , single(single) {
        }
        int styleHint(StyleHint hint, const QStyleOption* option, const QWidget* widget, QStyleHintReturn* data) const override {
            return hint == SH_ItemView_ActivateItemOnSingleClick ? int(single) : QProxyStyle::styleHint(hint, option, widget, data);
        }
        bool single;
    };
    bool result = true;
    QTemporaryDir theme;
    const auto oldPaths = QIcon::themeSearchPaths();
    const auto oldTheme = QIcon::themeName();
    QDir().mkpath(theme.filePath("test/32x32/types"));
    QFile index(theme.filePath("test/index.theme"));
    result &= expect(index.open(QIODevice::WriteOnly), "isolated icon-theme fixture opens");
    index.write("[Icon Theme]\nName=Test\nDirectories=32x32/types\n[32x32/types]\nSize=32\nType=Fixed\nContext=MimeTypes\n");
    index.close();
    for (const auto& entry :
         {std::pair{"folder", QColor(Qt::yellow)}, {"application-pdf", QColor(Qt::red)}, {"image-png", QColor(Qt::green)}}) {
        QImage image(32, 32, QImage::Format_ARGB32);
        image.fill(entry.second);
        result &= expect(image.save(theme.filePath(QString("test/32x32/types/%1.png").arg(entry.first))), "theme file-type icon saved");
    }
    QIcon::setThemeSearchPaths({theme.path()});
    QIcon::setThemeName("test");
    for (const bool single : {false, true}) {
        auto filesystem = [](QObject*, std::string method, nlohmann::json parameters, auto complete) {
            if (method == "fs/getMetadata") {
                complete({{"isFile", parameters.at("path").get<std::string>().ends_with(".pdf")}}, "");
            } else {
                complete({{"entries",
                           {{{"fileName", "child"}, {"isDirectory", true}},
                            {{"fileName", "document.pdf"}, {"isFile", true}},
                            {{"fileName", "picture.png"}, {"isFile", true}},
                            {{"fileName", ".private"}, {"isFile", true}}}}},
                         "");
            }
        };
        FileSelectionDialog picker("/server-only", nullptr, {}, {}, filesystem, true);
        picker.show();
        auto* view = picker.findChild<QTreeWidget*>();
        auto* style = new ActivationStyle(single);
        style->setParent(view);
        view->setStyle(style);
        QCoreApplication::processEvents();
        const auto row = [&](const QString& name) {
            return view->findItems(name, Qt::MatchExactly, 0).value(0);
        };
        result &= expect(row("..") && !row(".private"), "parent navigation is visible while hidden entries are initially hidden");
        result &= expect(row("child") && row("document.pdf") && row("picture.png"), "directory and file rows are present");
        if (row("child") && row("document.pdf") && row("picture.png")) {
            result &= expect(row("child")->icon(0).pixmap(16, 16).toImage().pixelColor(8, 8) == QColor(Qt::yellow) &&
                                 row("document.pdf")->icon(0).pixmap(16, 16).toImage().pixelColor(8, 8) == QColor(Qt::red) &&
                                 row("picture.png")->icon(0).pixmap(16, 16).toImage().pixelColor(8, 8) == QColor(Qt::green),
                             "local desktop theme supplies folder, PDF and image icons for server-only paths");
            const auto point = view->visualItemRect(row("child")).center();
            const auto send = [&](QEvent::Type type, Qt::MouseButtons buttons) {
                QMouseEvent event(
                    type, QPointF(point), QPointF(view->viewport()->mapToGlobal(point)), Qt::LeftButton, buttons, Qt::NoModifier);
                QCoreApplication::sendEvent(view->viewport(), &event);
            };
            send(QEvent::MouseButtonPress, Qt::LeftButton);
            send(QEvent::MouseButtonRelease, Qt::NoButton);
            auto* path = picker.findChild<QLineEdit*>("codexWorkspaceDirectory");
            result &= expect(path->text() == (single ? "/server-only/child" : "/server-only"),
                             "single-click navigation follows the platform style preference");
            if (!single) {
                send(QEvent::MouseButtonDblClick, Qt::LeftButton);
                send(QEvent::MouseButtonRelease, Qt::NoButton);
            }
            result &= expect(path->text() == "/server-only/child", "configured activation opens the directory");
            view->setCurrentItem(row(".."));
            QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
            QCoreApplication::sendEvent(view, &enter);
            result &= expect(path->text() == "/server-only", "Enter activates the parent-directory entry");
            bool menuSeen = false;
            QTimer::singleShot(0, &picker, [&] {
                auto* menu = dynamic_cast<QMenu*>(QApplication::activePopupWidget());
                menuSeen = menu != nullptr;
                if (menu) {
                    for (auto* action : menu->actions()) {
                        if (action->text() == "Show hidden files") {
                            action->trigger();
                        }
                    }
                    menu->close();
                }
            });
            const auto target = view->visualItemRect(row("document.pdf")).center();
            QContextMenuEvent context(QContextMenuEvent::Mouse, target, view->viewport()->mapToGlobal(target));
            QCoreApplication::sendEvent(view->viewport(), &context);
            result &= expect(menuSeen && row(".private"), "standard context menu toggles hidden files");
            view->setCurrentItem(row("document.pdf"));
            QCoreApplication::sendEvent(view, &enter);
            result &= expect(picker.result() == QDialog::Accepted && picker.selectedFiles() == QStringList{"/server-only/document.pdf"},
                             "Enter uses a selected server file without editing its name");
        }
    }
    QIcon::setThemeSearchPaths(oldPaths);
    QIcon::setThemeName(oldTheme);
    return result;
}

bool workspaceAndSocketSelectionContract() {
    bool result = true;
    const auto capture = [&](QDialog& dialog, const QString& name) {
        const auto evidence = qEnvironmentVariable("CODEXUI_TEST_EVIDENCE_DIR");
        dialog.show();
        const auto width = dialog.width();
        for (const auto target : {dialog.minimumWidth(), width}) {
            dialog.resize(target, dialog.height());
            QCoreApplication::processEvents();
            for (auto* button : dialog.findChildren<QPushButton*>()) {
                if (button->isVisible()) {
                    result &= expect(dialog.rect().contains(QRect(button->mapTo(&dialog, QPoint{}), button->size())),
                                     "dialog buttons stay within narrow and default geometry");
                }
            }
            if (auto* command = dialog.findChild<QLineEdit*>(QStringLiteral("bridgeCommand")); command && command->isVisible()) {
                auto* transports = dialog.findChild<QComboBox*>();
                result &= expect(command->height() >= command->minimumSizeHint().height() && transports &&
                                     transports->height() >= transports->minimumSizeHint().height() &&
                                     transports->width() >= transports->minimumSizeHint().width(),
                                 "private transport controls remain readable at narrow and default widths");
            }
            if (!evidence.isEmpty()) {
                QDir().mkpath(evidence);
                result &= expect(dialog.grab().save(evidence + '/' + name + '-' + QString::number(target) + ".png"),
                                 "dialog geometry evidence saved");
            }
        }
    };

    for (const int points : {10, 16}) {
        const QString longPath = "/server/" + QString("long-directory/").repeated(60);
        FileSelectionDialog constrained(longPath, nullptr, QString("Long target thread ").repeated(30), {longPath});
        QFont font = constrained.font();
        font.setPointSize(points);
        constrained.setFont(font);
        constrained.resize(640, 320);
        constrained.show();
        QCoreApplication::processEvents();
        result &= expect(constrained.width() <= 640 && constrained.height() <= 320,
                         "long targets and root choices do not impose a dialog width or height floor");
        auto* path = constrained.findChild<QLineEdit*>("codexWorkspaceDirectory");
        path->setFocus();
        QCoreApplication::processEvents();
        result &= expect(path->isVisible() && constrained.selectedDirectory() == longPath,
                         "constrained pickers preserve the complete editable server path");
        result &= expect(constrained.rect().contains(QRect(path->mapTo(&constrained, QPoint{}), path->size())),
                         "long choices keep the actual path editor within the dialog viewport");
        for (auto* button : constrained.findChildren<QPushButton*>()) {
            if (button->isVisible()) {
                result &= expect(constrained.rect().contains(QRect(button->mapTo(&constrained, QPoint{}), button->size())),
                                 "long choices keep navigation and footer actions reachable");
            }
        }
    }
    const QStringList choices{QStringLiteral("/project/first"), QStringLiteral("/project/second")};
    for (const auto& roots : {QStringList{}, choices}) {
        FileSelectionDialog dialog(QStringLiteral("/remote/manual"), nullptr, QStringLiteral("Target thread"), roots);
        dialog.show();
        auto* field = dialog.findChild<QLineEdit*>(QStringLiteral("codexWorkspaceDirectory"));
        auto* combo = roots.isEmpty() ? nullptr : dialog.findChild<QComboBox*>("workspaceRoots");
        result &=
            expect(field && field->text() == QStringLiteral("/remote/manual"), "workspace retains a manual override over project roots");
        result &= expect(dialog.findChildren<QLineEdit*>().size() == 1, "workspace has one editable path and no duplicate current field");
        result &= expect(bool(combo) == !roots.isEmpty(), "workspace offers exactly the supplied project roots");
        if (combo) {
            combo->setCurrentIndex(1);
            result &= expect(dialog.selectedDirectory() == choices[1], "choosing a project root updates the proposed workspace");
        }
        QPushButton* accept = nullptr;
        for (auto* button : dialog.findChildren<QPushButton*>()) {
            if (button->text() == QStringLiteral("Change workspace")) {
                accept = button;
            }
        }
        if (field && accept) {
            field->clear();
            result &= expect(!accept->isEnabled(), "an empty workspace cannot be accepted");
            field->setText(QStringLiteral("/remote/explicit"));
            QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
            QCoreApplication::sendEvent(field, &enter);
            result &= expect(dialog.result() == QDialog::Accepted && dialog.selectedDirectory() == QStringLiteral("/remote/explicit"),
                             "Return accepts an explicitly entered workspace");
        }
        if (field) {
            field->setText("/remote/" + QString("long-directory/").repeated(30));
        }
        capture(dialog, roots.isEmpty() ? "workspace-manual" : "workspace-roots");
        dialog.reject();
        result &= expect(dialog.result() == QDialog::Rejected, "workspace cancellation does not submit a selection");
    }
    for (auto purpose : {NewThreadDialog::Purpose::Create, NewThreadDialog::Purpose::Fork}) {
        NewThreadDialog dialog(NewThreadDraft{QStringLiteral("/remote/manual"), {}, {}, {}, false}, purpose, nullptr, choices);
        auto* field = dialog.findChild<QLineEdit*>();
        result &= expect(field && field->accessibleName() == "Workspace" && dialog.draft().workspace == "/remote/manual",
                         "Create/Fork preserve their labelled workspace field");
        if (field) {
            field->setText("/remote/custom");
        }
        result &= expect(dialog.draft().workspace == "/remote/custom", "Create/Fork retain a manually entered override");
        capture(dialog, purpose == NewThreadDialog::Purpose::Create ? "new-thread" : "fork");
        QPushButton* browse = nullptr;
        for (auto* button : dialog.findChildren<QPushButton*>()) {
            result &= expect(button->text() != QStringLiteral("Browse"), "no Browse button opens a second text editor");
            if (button->accessibleName() == "Choose app-server workspace") {
                browse = button;
            }
        }
        result &= expect(browse != nullptr, "Create/Fork exposes actual app-server browsing");
        if (browse) {
            // Enter the nested modal loop before interacting with its picker.
            QTimer::singleShot(0, &dialog, [&] {
                auto* picker = dynamic_cast<FileSelectionDialog*>(QApplication::activeModalWidget());
                result &= expect(picker != nullptr, "Create/Fork opens the shared selection dialog");
                if (picker) {
                    auto* roots = picker->findChild<QComboBox*>("workspaceRoots");
                    result &= expect(roots && roots->count() == choices.size(), "Create/Fork browsing retains project-root choices");
                    if (roots) {
                        roots->setCurrentIndex(1);
                    }
                    for (auto* accept : picker->findChildren<QPushButton*>()) {
                        if (accept->text() == "Select workspace") {
                            accept->click();
                        }
                    }
                }
            });
            browse->click();
            result &= expect(dialog.draft().workspace == choices[1] && dialog.result() != QDialog::Accepted,
                             "choosing a root updates the workspace without creating or forking");
            QTimer::singleShot(0, &dialog, [&] {
                if (auto* picker = dynamic_cast<FileSelectionDialog*>(QApplication::activeModalWidget())) {
                    picker->reject();
                }
            });
            browse->click();
            result &= expect(dialog.draft().workspace == choices[1], "cancelling browsing retains the chosen workspace");
            field->setText("/remote/manual-after-root");
            result &= expect(dialog.draft().workspace == "/remote/manual-after-root", "manual entry still overrides a browsed root");
        }
    }
    QTemporaryDir fixture;
    QLocalServer server;
    const QString socket = fixture.filePath(QStringLiteral("bridge.sock"));
    result &= expect(server.listen(socket), "Unix socket fixture listens");
    ConnectionDialog connection({{"selected", "unix"},
                                 {"available",
                                  {{{"key", "unix"}, {"kind", "unix"}, {"label", "Unix"}, {"path", socket.toStdString()}},
                                   {{"key", "ipv4"}, {"kind", "network"}, {"label", "IPv4"}, {"host", "127.0.0.1"}, {"port", 4500}},
                                   {{"key", "stdio"}, {"kind", "stdio"}, {"label", "Private bridge (stdio)"},
                                    {"termTimeout", 0.5}, {"killTimeout", 0.25}}}}});
    connection.show();
    QPushButton* browse = nullptr;
    for (auto* button : connection.findChildren<QPushButton*>()) {
        if (button->accessibleName() == QStringLiteral("Choose local Unix socket")) {
            browse = button;
        }
    }
    result &= expect(browse && browse->isVisible(), "Unix connection offers local socket selection");
    if (browse) {
        browse->click();
        auto* picker = connection.findChild<QFileDialog*>();
        result &= expect(picker && picker->isVisible() && !picker->testOption(QFileDialog::DontUseNativeDialog),
                         "socket browsing opens a native-capable standard dialog");
        if (picker) {
            result &= expect(picker->filter().testFlag(QDir::System), "socket chooser includes special filesystem entries");
            picker->selectFile(socket);
            QMetaObject::invokeMethod(picker, "accept", Qt::DirectConnection);
            result &= expect(connection.selection().at("path") == socket.toStdString() && connection.result() == QDialog::Rejected,
                             "socket selection updates only the endpoint field");
        }
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        browse->click();
        if (auto* cancelled = connection.findChild<QFileDialog*>()) {
            cancelled->reject();
        }
        result &= expect(connection.selection().at("path") == socket.toStdString(), "socket cancellation preserves the endpoint");
        connection.findChild<QComboBox*>()->setCurrentIndex(1);
        result &= expect(!browse->isVisible() && connection.selection().at("host") == "127.0.0.1",
                         "network hosts retain text entry without a socket chooser");
    }
    auto* transports = connection.findChild<QComboBox*>();
    auto* port = connection.findChild<QSpinBox*>();
    if (transports && port) {
        transports->setFocus();
        QKeyEvent end(QEvent::KeyPress, Qt::Key_End, Qt::NoModifier);
        QApplication::sendEvent(transports, &end);
        auto* command = connection.findChild<QLineEdit*>(QStringLiteral("bridgeCommand"));
        result &= expect(command && command->isVisible() && !port->isVisible() && browse && !browse->isVisible() &&
                             !connection.selection().contains("command") && connection.selection().at("termTimeout") == 0.5 &&
                             connection.selection().at("killTimeout") == 0.25,
                         "private transport offers a command and native stop deadlines without a socket address");
        for (auto* button : connection.findChildren<QPushButton*>()) {
            if (button->text() == "Apply and connect") {
                button->click();
            }
        }
        result &= expect(connection.isVisible() && connection.result() != QDialog::Accepted, "a first private command is required");
        if (command) {
            command->setText(QStringLiteral("\"/opt/Bridge Suite/bridge\" --daemonize=false"));
        }
        result &= expect(connection.selection().value("command", "") == "\"/opt/Bridge Suite/bridge\" --daemonize=false",
                         "the native command preserves quoting");
        capture(connection, "private-bridge");
        QFont enlarged = connection.font();
        enlarged.setPointSize(16);
        connection.setFont(enlarged);
        capture(connection, "private-bridge-large");
        transports->setCurrentIndex(0);
        result &= expect(browse && browse->isVisible() && connection.selection().at("path") == socket.toStdString(),
                         "leaving stdio restores the Unix socket controls");
        transports->setCurrentIndex(2);
        for (auto* button : connection.findChildren<QPushButton*>()) {
            if (button->text() == "Apply and connect") {
                button->click();
            }
        }
        result &= expect(connection.result() == QDialog::Accepted, "a new private command can be applied");
        ConnectionDialog reuse({{"selected", "stdio"},
                                {"available", {{{"key", "stdio"}, {"kind", "stdio"}, {"label", "Private bridge (stdio)"},
                                                {"identity", "digest"}, {"termTimeout", 2}, {"killTimeout", 2}}}}});
        for (auto* button : reuse.findChildren<QPushButton*>()) {
            if (button->text() == "Apply and connect") {
                button->click();
            }
        }
        result &= expect(reuse.result() == QDialog::Accepted && !reuse.selection().contains("command"),
                         "a configured private bridge can be reused without revealing its command");
    } else {
        result &= expect(false, "connection dialog contains transport and port widgets");
    }
    return result;
}

bool promptClipboardAndDropContract() {
  QTemporaryDir files;
  const QByteArray previousDataHome = qgetenv("XDG_DATA_HOME");
  qputenv("XDG_DATA_HOME", files.path().toUtf8());
  ComposerPane composer;
  composer.resize(900, 300);
  composer.show();
  composer.setCanSubmit(true);
  auto *editor = composer.promptEditor();
  QCoreApplication::processEvents();
  QString error;
  bool admit = false;
  int submissions = 0;
  std::vector<AttachmentDraft> submitted;
  auto actions = attachmentActions();
  actions.attachmentError = [&](QString message) {
    error = std::move(message);
  };
  actions.submit = [&](QString prompt,
                       std::vector<AttachmentDraft> attachments) {
    ++submissions;
    submitted = std::move(attachments);
    return prompt.isEmpty() && admit;
  };
  composer.setActions(std::move(actions));
  QToolButton *attachButton = nullptr;
  for (auto *button : composer.findChildren<QToolButton *>())
    if (button->accessibleName() == QStringLiteral("Attach files"))
      attachButton = button;
  const auto settle = [&] {
    QElapsedTimer wait;
    wait.start();
    while (attachButton && !attachButton->isEnabled() &&
           wait.elapsed() < 5000) {
      QCoreApplication::processEvents();
      QThread::msleep(1);
    }
  };
  QApplication::clipboard()->setText(QStringLiteral("first\n\nlast"));
  editor->paste();
  bool result =
      expect(editor->toPlainText() == QStringLiteral("first\n\nlast") &&
                 composer.attachments().empty(),
             "ordinary multiline paste is unchanged");
  editor->clear();
  QImage image(3840, 2160, QImage::Format_RGB32);
  for (int y = 0; y < image.height(); ++y) {
    auto *row = reinterpret_cast<QRgb *>(image.scanLine(y));
    for (int x = 0; x < image.width(); ++x)
      row[x] = qRgb(x % 256, y % 256, (x + y) % 256);
  }
  QApplication::clipboard()->setImage(image);
  result &= expect(editor->canPaste(), "image clipboard enables native Paste");
  QElapsedTimer timer;
  timer.start();
  editor->paste();
  std::cerr << "4K paste dispatch: " << timer.elapsed() << " ms\n";
  sendKey(*editor, Qt::Key_Return);
  result &= expect(submissions == 0, "Send waits for image-file preparation");
  QApplication::clipboard()->setText(
      QStringLiteral("typing during preparation"));
  editor->paste();
  result &= expect(editor->toPlainText() ==
                       QStringLiteral("typing during preparation"),
                   "text editing continues while image preparation runs");
  editor->clear();
  settle();
  std::cerr << "4K clipboard image ready: " << timer.elapsed() << " ms\n";
  result &= expect(error.isEmpty() && composer.attachments().size() == 1 &&
                       editor->toPlainText().isEmpty(),
                   "clipboard pixels become one attachment, not prompt text");
  if (!composer.attachments().empty()) {
    const QString path =
        QString::fromStdString(composer.attachments().front().path);
    result &= expect(QImage(path) == image &&
                         composer.attachments().front().mimeType == "image/png",
                     "the saved image preserves pixels and is typed as PNG");
    const auto permissions = QFile::permissions(QString::fromStdString(composer.attachments().front().localPath));
    result &= expect(!(permissions & (QFile::ReadGroup | QFile::ReadOther)),
                     "pasted image data is private to the user");
    sendKey(*editor, Qt::Key_Return);
    result &= expect(submissions == 1 && composer.attachments().size() == 1,
                     "rejected attachment-only submission preserves the draft");
    admit = true;
    composer.setActiveTurn(true);
    sendKey(*editor, Qt::Key_Return);
    result &= expect(submissions == 2 && composer.attachments().empty() &&
                         QFileInfo::exists(path),
                     "image-only steering clears the draft, not its file");
    composer.setAttachments(submitted);
    result &= expect(
        QImage(QString::fromStdString(composer.attachments().front().path)) ==
            image,
        "recovery through attachment descriptors retains a readable image");
    composer.clearDraft();
  }
  QList<QUrl> urls;
  for (const QString &name :
       {QStringLiteral("image.png"), QStringLiteral("notes ü.txt"),
        QStringLiteral("document.pdf"), QStringLiteral("archive.zip")}) {
    QFile file(files.filePath(name));
    result &= expect(file.open(QIODevice::WriteOnly) && file.write("data") == 4,
                     "mixed drop fixture file exists");
    urls.push_back(QUrl::fromLocalFile(file.fileName()));
  }
  QMimeData dropData;
  dropData.setUrls(urls);
  const auto drop = [&](const QMimeData &mime) {
    QDragEnterEvent enter(QPoint(5, 5), Qt::CopyAction | Qt::MoveAction, &mime,
                          Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(editor->viewport(), &enter);
    QDropEvent event(QPointF(5, 5), Qt::CopyAction | Qt::MoveAction, &mime,
                     Qt::LeftButton, Qt::NoModifier);
    event.setDropAction(Qt::MoveAction);
    QCoreApplication::sendEvent(editor->viewport(), &event);
    if (!editor->isReadOnly())
      settle();
    return enter.isAccepted() && event.isAccepted() &&
           event.dropAction() == Qt::CopyAction;
  };
  result &= expect(drop(dropData) && composer.attachments().size() == 4 &&
                       editor->toPlainText().isEmpty(),
                   "drop copies all file types without inserting URLs");
  result &= expect(drop(dropData) && composer.attachments().size() == 4,
                   "repeated drops do not duplicate attachments");
  composer.resize(900, composer.sizeHint().height());
  QCoreApplication::processEvents();
  if (qEnvironmentVariableIsSet("CODEXUI_ATTACHMENT_CAPTURE"))
    composer.grab().save(qEnvironmentVariable("CODEXUI_ATTACHMENT_CAPTURE"));
  for (const QUrl &url : urls)
    result &= expect(QFileInfo::exists(url.toLocalFile()),
                     "drop never moves the source file");
  auto *pasteData = new QMimeData;
  pasteData->setUrls(urls);
  composer.clearDraft();
  QApplication::clipboard()->setMimeData(pasteData);
  editor->paste();
  settle();
  result &= expect(composer.attachments().size() == 4,
                   "file-manager copy/paste uses the same admission");
  composer.clearDraft();
  composer.setCanSubmit(false);
  editor->paste();
  result &= expect(!error.isEmpty() && composer.attachments().empty(),
                   "unavailable attachment admission reports an error without "
                   "changing the draft");
  composer.setCanSubmit(true);
  editor->setReadOnly(true);
  result &= expect(!drop(dropData) && composer.attachments().empty(),
                   "read-only editor rejects file drops");
  editor->setReadOnly(false);
  error.clear();
  QApplication::clipboard()->setImage(image);
  editor->paste();
  composer.clearDraft();
  settle();
  result &= expect(composer.attachments().empty(),
                   "cleared drafts do not regain an in-flight image");
  {
    ComposerPane closing;
    closing.setCanSubmit(true);
    closing.promptEditor()->paste();
  }
  QCoreApplication::processEvents();
  QApplication::clipboard()->setText(
      QStringLiteral("https://example.com/link"));
  editor->paste();
  result &= expect(editor->toPlainText() ==
                       QStringLiteral("https://example.com/link"),
                   "ordinary web links remain prompt text");
  QApplication::clipboard()->clear();
  if (previousDataHome.isNull())
    qunsetenv("XDG_DATA_HOME");
  else
    qputenv("XDG_DATA_HOME", previousDataHome);
  return result;
}

bool turnSettingsAreStableAccessibleProjections() {
  TurnSettingsPolicy policy;
  TurnSettingsWidget widget(policy);
  widget.resize(900, widget.sizeHint().height());
  TurnSettingsContext settings;
  settings.identity = "thread-a";
  settings.threadIncarnation = 1;
  settings.canonical[TurnSettingField::Sandbox] = "danger-full-access";
  settings.canonical[TurnSettingField::Network] = "enabled";
  settings.canonical[TurnSettingField::Approval] = "future-policy";
  TurnSettingModel model;
  model.choice = {"gpt-a", "GPT A", "Model description"};
  model.isDefault = true;
  model.supportsPersonality = false;
  settings.models.push_back(std::move(model));
  settings.permissionProfiles.push_back(
      {":workspace", "Workspace", "Workspace description"});
  widget.setContext(settings);
  widget.show();
  QCoreApplication::processEvents();

  constexpr std::array<std::pair<const char*, const char*>, 11> settingControls{{{"Model", "codexModel"},
                                                                                 {"Reasoning", "codexEffort"},
                                                                                 {"Style", "codexPersonality"},
                                                                                 {"Access", "codexSandbox"},
                                                                                 {"Network", "codexNetwork"},
                                                                                 {"Approval", "codexApproval"},
                                                                                 {"Approval reviewer", "codexReviewer"},
                                                                                 {"Permission profile", "codexPermissionProfile"},
                                                                                 {"Service tier", "codexServiceTier"},
                                                                                 {"Reasoning summary", "codexSummary"},
                                                                                 {"Collaboration mode", "codexCollaboration"}}};
  std::array<QWidget *, settingControls.size()> controls{};
  std::array<QRect, settingControls.size()> controlGeometry{};
  for (std::size_t index = 0; index < settingControls.size(); ++index) {
    controls[index] = widget.findChild<QWidget *>(
        QString::fromLatin1(settingControls[index].second));
    if (controls[index])
      controlGeometry[index] = controls[index]->geometry();
  }
  auto *modelControl = qobject_cast<QComboBox *>(controls[0]);
  auto *network = widget.findChild<QComboBox *>(QStringLiteral("codexNetwork"));
  auto *personality =
      widget.findChild<QComboBox *>(QStringLiteral("codexPersonality"));
  auto *approval = qobject_cast<QComboBox *>(controls[5]);
  auto *reviewer = qobject_cast<QComboBox *>(controls[6]);
  auto* permissionProfile = qobject_cast<QComboBox*>(controls[7]);
  auto *more =
      widget.findChild<QToolButton *>(QStringLiteral("codexMoreSettings"));
  const auto labelBuddy = [&widget](const QString &caption) -> QWidget * {
    for (QLabel *label : widget.findChildren<QLabel *>())
      if (label->text() == caption)
        return label->buddy();
    return nullptr;
  };
  bool completeAccessibleProjection = true;
  for (std::size_t index = 0; index < settingControls.size(); ++index) {
    const QString caption = QString::fromLatin1(settingControls[index].first);
    completeAccessibleProjection =
        completeAccessibleProjection && controls[index] &&
        controls[index]->accessibleName() == caption &&
        labelBuddy(caption) == controls[index];
  }
  bool result = expect(completeAccessibleProjection && modelControl && network && personality && approval && reviewer &&
                           permissionProfile && more && !widget.findChild<QLineEdit*>(QStringLiteral("codexWorkspace")),
                       "turn settings expose one stable native control per setting");
  result &=
      expect(network && !network->isEnabled() && network->toolTip() == QStringLiteral("Full access already includes network access") &&
                 personality && !personality->isEnabled() &&
                 personality->toolTip() == QStringLiteral("The selected model does not support style choices"),
             "typed compatibility drives enabled state and guidance");
  result &= expect(policy.startOptions(TurnSettingsScope::Turn).empty(),
                   "reported settings and catalog defaults do not become outgoing overrides");
  auto* effort = widget.findChild<QComboBox*>(QStringLiteral("codexEffort"));
  result &= expect(effort && effort->currentText() == QStringLiteral("Default (not reported)") &&
                       effort->toolTip().contains(QStringLiteral("not reported")),
                   "unreported effective reasoning is explicit and accessible through its tooltip");
  auto* collaboration = widget.findChild<QComboBox*>(QStringLiteral("codexCollaboration"));
  result &=
      expect(collaboration && collaboration->currentIndex() == -1 && collaboration->placeholderText() == QStringLiteral("Not reported"),
             "missing collaboration is distinct from reported Code mode");
  result &= expect(collaboration && more && !more->menu()->isAncestorOf(collaboration) &&
                       collaboration->mapTo(&widget, QPoint()).y() == approval->mapTo(&widget, QPoint()).y() &&
                       collaboration->mapTo(&widget, QPoint()).x() == modelControl->mapTo(&widget, QPoint()).x(),
                   "Collaboration occupies row two column one and has no second popup implementation");
  TurnSettingsContext tabContext = settings;
  tabContext.canonical[TurnSettingField::Sandbox] = "read-only";
  widget.setContext(tabContext);
  widget.activateWindow();
  network->setFocus();
  QKeyEvent tab(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier);
  QApplication::sendEvent(network, &tab);
  result &= expect(collaboration->hasFocus(), "Tab moves from Network to Collaboration mode");
  QApplication::sendEvent(collaboration, &tab);
  result &= expect(approval->hasFocus(), "Tab moves from Collaboration mode to Approval");
  widget.setContext(settings);
  TurnSettingsContext codeMode = settings;
  codeMode.canonical[TurnSettingField::Collaboration] = DefaultTurnSetting;
  widget.setContext(codeMode);
  result &= expect(collaboration && collaboration->currentText() == QStringLiteral("Code") &&
                       policy.startOptions(TurnSettingsScope::Turn).empty(),
                   "reported Code mode is displayed without becoming an authored override");
  widget.setContext(settings);
  int projectionSignals = 0;
  for (QWidget *control : controls) {
    if (auto *combo = qobject_cast<QComboBox *>(control))
      QObject::connect(combo, &QComboBox::currentIndexChanged, &widget,
                       [&projectionSignals] { ++projectionSignals; });
  }
  TurnSettingsContext signalUpdate = settings;
  signalUpdate.canonical[TurnSettingField::Approval] = "on-request";
  widget.setContext(signalUpdate);
  widget.setContext(settings);
  bool untouched = true;
  for (std::size_t field = 0; field < TurnSettingFieldCount; ++field)
    untouched =
        untouched && !policy.touched(static_cast<TurnSettingField>(field));
  result &= expect(projectionSignals == 0 && untouched,
                   "authoritative projection emits no authored edits");
  result &= expect(
      modelControl->itemData(modelControl->findData(QStringLiteral("gpt-a")),
                             Qt::ToolTipRole) ==
              QStringLiteral("Model description") &&
          permissionProfile->itemData(
              permissionProfile->findData(QStringLiteral(":workspace")),
              Qt::ToolTipRole) == QStringLiteral("Workspace description") &&
          approval->currentData() == QStringLiteral("future-policy") &&
          approval->currentText() == QStringLiteral("Future policy"),
      "catalog descriptions and unknown provider values remain visible");
  const int approvalChoices = approval ? approval->count() : 0;
  TurnSettingsContext secondUnknown = settings;
  secondUnknown.canonical[TurnSettingField::Approval] = "later-policy";
  widget.setContext(secondUnknown);
  result &=
      expect(approval && approval->count() == approvalChoices &&
                 approval->currentData() == QStringLiteral("later-policy") &&
                 approval->findData(QStringLiteral("future-policy")) < 0,
             "fixed settings retain only the current unknown value");
  widget.setContext(settings);
  if (modelControl && modelControl->lineEdit()) {
    modelControl->lineEdit()->selectAll();
    QKeyEvent blankModel(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier,
                         QStringLiteral(" "));
    QCoreApplication::sendEvent(modelControl->lineEdit(), &blankModel);
  }
  result &=
      expect(modelControl &&
                 modelControl->currentData() ==
                     QString::fromLatin1(DefaultTurnSetting) &&
                 policy.values()[TurnSettingField::Model] == DefaultTurnSetting,
             "blank editable model input reprojects its normalized value");

  widget.setContext(settings);
  QCoreApplication::processEvents();
  bool controlsStable = true;
  for (std::size_t index = 0; index < settingControls.size(); ++index)
    controlsStable = controlsStable &&
                     widget.findChild<QWidget *>(QString::fromLatin1(
                         settingControls[index].second)) == controls[index] &&
                     (!controls[index] ||
                      controls[index]->geometry() == controlGeometry[index]);
  result &= expect(controlsStable,
                   "a semantic no-op neither replaces nor moves controls");
  TurnSettingsContext canonicalUpdate = settings;
  canonicalUpdate.canonical[TurnSettingField::Approval] = "on-request";
  widget.setContext(canonicalUpdate);
  result &=
      expect(!policy.touched(TurnSettingField::Approval) &&
                 approval->currentData() == QStringLiteral("on-request"),
             "programmatic projection changes do not become authored edits");
  widget.setContext(settings);
  reviewer->setCurrentIndex(reviewer->findData(QStringLiteral("user")));
  result &= expect(policy.touched(TurnSettingField::Reviewer) &&
                       more->text() == QStringLiteral("More •"),
                   "secondary authored settings update the one changed marker");
  if (approval)
    approval->setCurrentIndex(approval->findData(QStringLiteral("never")));
  TurnSettingsContext other = settings;
  other.identity = "thread-b";
  widget.setContext(std::move(other));
  widget.setContext(settings);
  result &= expect(policy.startOptions(TurnSettingsScope::Turn)
                           .value("approvalPolicy", "") == "never",
                   "thread switching restores the draft by semantic identity");
  const QString capturePath = qEnvironmentVariable("CODEXUI_SETTINGS_CAPTURE");
  if (!capturePath.isEmpty()) {
      result &= expect(widget.grab().save(capturePath), "turn-settings visual evidence is captured");
  }
  return result;
}

bool inheritedDefaultsRemainPresentationOnly() {
    TurnSettingsPolicy policy;
    TurnSettingsWidget widget(policy);
    TurnSettingsContext context;
    context.identity = "draft-settings";
    TurnSettingModel model;
    model.choice = {"configured-model", "Configured model", {}};
    model.reasoningEfforts = {"low", "high"};
    context.models.push_back(model);
    widget.setContext(context);
    auto* effort = widget.findChild<QComboBox*>(QStringLiteral("codexEffort"));
    auto* models = widget.findChild<QComboBox*>(QStringLiteral("codexModel"));
    bool passed = expect(effort && models, "draft exposes the actual model and reasoning controls");
    if (effort && models) {
        passed &= expect(effort->currentText() == QStringLiteral("Server default") &&
                             effort->currentData() == QString::fromLatin1(DefaultTurnSetting),
                         "unavailable draft defaults retain inheritance");
        context.inherited[TurnSettingField::Model] = "configured-model";
        context.inherited[TurnSettingField::Effort] = "high";
        widget.setContext(context);
        passed &= expect(models->currentText() == QStringLiteral("Default — Configured model") &&
                             effort->currentText() == QStringLiteral("Default — High") && !policy.touched(TurnSettingField::Model) &&
                             !policy.touched(TurnSettingField::Effort) && policy.startOptions(TurnSettingsScope::Thread).empty() &&
                             policy.startOptions(TurnSettingsScope::Turn).empty(),
                         "reported defaults populate native controls without authoring overrides");
        context.inherited[TurnSettingField::Effort] = "low";
        widget.setContext(context);
        passed &= expect(effort->currentText() == QStringLiteral("Default — Low"), "refreshed defaults update the inherited label");
        context.inherited = {};
        widget.setContext(context);
        passed &= expect(effort->currentText() == QStringLiteral("Server default") &&
                             policy.startOptions(TurnSettingsScope::Thread).empty() && policy.startOptions(TurnSettingsScope::Turn).empty(),
                         "loss of reported defaults clears stale labels without introducing overrides");
        context.inherited[TurnSettingField::Model] = "configured-model";
        context.inherited[TurnSettingField::Effort] = "low";
        widget.setContext(context);
        effort->setCurrentIndex(effort->findData(QStringLiteral("high")));
        context.inherited[TurnSettingField::Effort] = "high";
        widget.setContext(context);
        passed &= expect(effort->currentData() == QStringLiteral("high") && policy.touched(TurnSettingField::Effort) &&
                             policy.startOptions(TurnSettingsScope::Turn).at("effort") == "high" &&
                             !policy.startOptions(TurnSettingsScope::Thread).contains("model"),
                         "a defaults refresh preserves an explicitly authored choice");
        context.identity = "existing-settings";
        context.threadIncarnation = 1;
        widget.setContext(context);
        passed &= expect(effort->currentText() == QStringLiteral("Default (not reported)") &&
                             effort->toolTip().contains(QStringLiteral("not reported")),
                         "existing threads retain their unreported-settings presentation");
    }
    return passed;
}

bool turnSettingsCatalogProjectionScalesLinearly() {
  struct Measurement final {
    qint64 nanoseconds = 0;
    int modelChoices = 0;
    int profileChoices = 0;
  };
  const auto measure = [](int count) {
    TurnSettingsPolicy policy;
    TurnSettingsWidget widget(policy);
    TurnSettingsContext context;
    context.identity = "catalog-scale";
    context.models.reserve(static_cast<std::size_t>(count));
    context.permissionProfiles.reserve(static_cast<std::size_t>(count));
    for (int index = 0; index < count; ++index) {
      const std::string suffix = std::to_string(index);
      TurnSettingModel model;
      model.choice = {"model-" + suffix, "Model " + suffix, {}};
      context.models.push_back(std::move(model));
      context.permissionProfiles.push_back(
          {"profile-" + suffix, "Profile " + suffix, {}});
    }
    QElapsedTimer elapsed;
    elapsed.start();
    widget.setContext(std::move(context));
    const qint64 nanoseconds = elapsed.nsecsElapsed();
    const auto *models =
        widget.findChild<QComboBox *>(QStringLiteral("codexModel"));
    const auto *profiles =
        widget.findChild<QComboBox *>(QStringLiteral("codexPermissionProfile"));
    return Measurement{nanoseconds, models ? models->count() : 0,
                       profiles ? profiles->count() : 0};
  };
  const auto minimum = [&measure](int count) {
    Measurement result{std::numeric_limits<qint64>::max(), 0, 0};
    for (int run = 0; run < 3; ++run) {
      const Measurement current = measure(count);
      if (current.nanoseconds < result.nanoseconds)
        result = current;
    }
    return result;
  };

  static_cast<void>(measure(64));
  const Measurement small = minimum(2'048);
  const Measurement large = minimum(8'192);
  const qint64 linearAllowance = small.nanoseconds * 7 + 25'000'000;
  std::cout << "Settings catalog projection: "
            << small.nanoseconds / 1'000'000.0 << " ms/2048, "
            << large.nanoseconds / 1'000'000.0 << " ms/8192\n";
  return expect(
      small.modelChoices == 2'049 && small.profileChoices == 2'049 &&
          large.modelChoices == 8'193 && large.profileChoices == 8'193 &&
          codexui::testing::timingLimit(large.nanoseconds <= linearAllowance),
      "settings catalog projection remains quantitatively linear");
}

class DraftRowPaintProbe final : public QObject {
public:
    int paints = 0;

protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        if (event->type() == QEvent::Paint) {
            ++paints;
        }
        return QObject::eventFilter(watched, event);
    }
};

bool unsentDraftRingUsesTheExistingOwner() {
    ComposerPane composer;
    ThreadPane pane;
    pane.resize(300, 400);
    pane.show();
    TurnSettingsContext context;
    context.identity = "thread-a";
    context.threadIncarnation = 17;
    context.providerAuthorityRevision = 1;
    composer.setTurnSettingsContext(context);
    ThreadPane::Actions threadActions;
    threadActions.hasUnsentDraft = [&](const std::string& identity) {
        return composer.hasUnsentDraft(identity);
    };
    pane.setActions(std::move(threadActions));
    ComposerPane::Actions composerActions;
    composerActions.draftChanged = [&](const std::string& identity) {
        pane.updateDraftIndicator(identity);
    };
    composer.setActions(std::move(composerActions));
    ui::ThreadListRow row;
    row.id = "thread-a";
    row.presentationKey = "thread:17";
    row.title = "Retained prompt thread";
    row.status = nodegraph::NodeStatus::Running;
    ui::ThreadListSnapshot snapshot;
    snapshot.roots = {row};
    snapshot.selectedThreadId = row.id;
    pane.refresh(snapshot);
    auto* tree = pane.findChild<QTreeWidget*>("threadList");
    bool passed = expect(tree && tree->topLevelItemCount() == 1, "draft ring fixture exposes its thread row");
    QFile source(CODEXUI_DRAFT_INDICATOR_CONTRACT_PATH);
    const bool opened = source.open(QIODevice::ReadOnly);
    passed &= expect(opened, "shared draft-indicator fixture opens");
    if (tree && tree->topLevelItemCount() == 1 && opened) {
        const auto fixtures = nlohmann::json::parse(source.readAll().toStdString());
        auto* item = tree->topLevelItem(0);
        DraftRowPaintProbe probe;
        tree->viewport()->installEventFilter(&probe);
        for (const auto& entry : fixtures) {
            composer.clearDraft();
            QCoreApplication::processEvents();
            const auto rect = tree->visualItemRect(item);
            const QImage before = tree->viewport()->grab().toImage();
            const int priorPaints = probe.paints;
            composer.promptEditor()->setPlainText(QString::fromStdString(entry.at("text").get<std::string>()));
            std::vector<AttachmentDraft> attachments;
            for (const auto& attachment : entry.at("attachments")) {
                attachments.push_back({attachment.at("path"), attachment.at("name"), attachment.at("mimeType"), attachment.at("size")});
            }
            composer.setAttachments(std::move(attachments));
            QCoreApplication::processEvents();
            const bool present = entry.at("present");
            passed &= expect(composer.hasUnsentDraft(context.identity) == present, "the shared corpus determines unsent draft presence");
            passed &= expect(item->data(0, Qt::ToolTipRole).toString().contains("Unsent draft") == present,
                             "the thread tooltip exposes exactly the retained draft state");
            passed &= expect(probe.paints > priorPaints, "editing invalidates the native thread row without a graph refresh");
            const QImage after = tree->viewport()->grab().toImage();
            passed &= expect(rect == tree->visualItemRect(item) && before.size() == after.size(),
                             "draft presence does not alter thread row geometry");
            passed &= expect((before != after) == present, "only nonempty drafts paint a status ring");
            const qreal dpr = after.devicePixelRatio();
            const QPointF center(rect.left() + 14, QRectF(rect).center().y());
            const QRectF allowed(center.x() - 10, center.y() - 10, 20, 20);
            bool contained = true;
            bool gapPreserved = true;
            for (int y = 0; y < after.height(); ++y) {
                for (int x = 0; x < after.width(); ++x) {
                    if (before.pixel(x, y) != after.pixel(x, y)) {
                        const QPointF position((x + 0.5) / dpr, (y + 0.5) / dpr);
                        contained &= allowed.contains(position);
                        const QPointF offset = position - center;
                        gapPreserved &= QPointF::dotProduct(offset, offset) >= 36;
                    }
                }
            }
            passed &= expect(contained, "ring pixels remain inside the inspected allowance without moving text or borders");
            passed &= expect(gapPreserved, "the status dot and clear space before the ring remain unchanged");
            const QPoint sample(qRound(center.x() * dpr), qRound(center.y() * dpr));
            passed &= expect(before.pixel(sample) == after.pixel(sample), "the existing activity dot keeps its color");
        }
        composer.clearDraft();
        composer.promptEditor()->setPlainText("retained after creation");
        composer.promoteThreadDraft(context.identity, "canonical-thread", 18);
        context.identity = "canonical-thread";
        context.threadIncarnation = 18;
        composer.setTurnSettingsContext(context);
        snapshot.roots.front().id = context.identity;
        pane.refresh(snapshot);
        passed &= expect(tree->topLevelItem(0) == item && item->data(0, Qt::ToolTipRole).toString().contains("Unsent draft"),
                         "canonical promotion keeps the ring on the same presentation row");
    }
    return passed;
}

bool composerDraftsFollowThreadIdentity() {
    ComposerPane composer;
    TurnSettingsContext a;
    a.identity = "thread-a";
    a.providerAuthorityRevision = 1;
    a.threadIncarnation = 1;
    auto b = a;
    b.identity = "thread-b";
    b.threadIncarnation = 2;
    composer.setTurnSettingsContext(a);
    const QString exact = QStringLiteral("  first draft α\n\nlast line\n");
    composer.promptEditor()->setPlainText(exact);
    const std::vector<AttachmentDraft> attached{{"/workspace/a.txt", "a.txt", "text/plain", 12}};
    composer.setAttachments(attached);
    composer.setTurnSettingsContext(b);
    bool passed = expect(composer.promptEditor()->toPlainText().isEmpty(), "an unvisited thread starts with an empty editor");
    composer.promptEditor()->setPlainText(QStringLiteral("second draft"));
    composer.setTurnSettingsContext(a);
    passed &= expect(composer.promptEditor()->toPlainText() == exact, "switching back restores exact authored whitespace and Unicode");
    passed &= expect(composer.attachments() == attached, "thread switching restores the text's own attachments");
    composer.setCanSubmit(true);
    ComposerPane::Actions actions;
    actions.submit = [](QString, std::vector<AttachmentDraft>) {
        return false;
    };
    composer.setActions(actions);
    auto* send = composer.findChild<QPushButton*>("composerSendButton");
    send->click();
    passed &= expect(composer.promptEditor()->toPlainText() == exact && composer.attachments() == attached,
                     "rejected admission retains the selected draft and its attachments");
    QString sent;
    actions.submit = [&sent](QString prompt, std::vector<AttachmentDraft>) {
        sent = std::move(prompt);
        return true;
    };
    composer.setActions(std::move(actions));
    send->click();
    passed &= expect(sent == exact && composer.promptEditor()->toPlainText().isEmpty() && composer.attachments().empty(),
                     "successful admission clears only the submitted draft");
    composer.setTurnSettingsContext(b);
    passed &= expect(composer.promptEditor()->toPlainText() == "second draft", "clearing one draft preserves the other thread's text");
    composer.setTurnSettingsContext(a);
    passed &= expect(composer.promptEditor()->toPlainText().isEmpty(), "a cleared draft is not resurrected after switching");
    composer.forgetThreadDraft(b.identity, b.threadIncarnation);
    b.threadIncarnation = 3;
    composer.setTurnSettingsContext(b);
    passed &= expect(composer.promptEditor()->toPlainText().isEmpty(), "reusing a deleted thread id cannot restore its old draft");
    composer.promptEditor()->setPlainText(exact);
    composer.promoteThreadDraft(b.identity, "canonical-b", 4);
    b.identity = "canonical-b";
    b.threadIncarnation = 4;
    composer.setTurnSettingsContext(a);
    composer.setTurnSettingsContext(b);
    passed &= expect(composer.promptEditor()->toPlainText() == exact, "creation promotion retains the same unsent draft");
    b.providerAuthorityRevision = 2;
    composer.setTurnSettingsContext(b);
    passed &= expect(composer.promptEditor()->toPlainText().isEmpty(), "a new provider cannot inherit an old provider's drafts");
    return passed;
}

bool composerDraftsSurviveRestart() {
    const auto arguments = QCoreApplication::arguments();
    const QString mode = arguments.size() == 3 ? arguments.at(1) : QString{};
    const QString first = QStringLiteral("  first draft α\n\nlast line\n");
    const QString second = QStringLiteral("second draft β\n");
    const auto context = [&](const char* command) {
        nodegraph::NodeGraph graph;
        nodegraph::NodeRef thread;
        {
            auto write = graph.write();
            const auto connection = write.upsert({nodegraph::NodeKind::Connection, "connection"});
            const bool restored = mode != "--draft-restart-write";
            const nodegraph::Value::Object selected{{"key", "stdio"}, {"identity", command}, {"label", restored ? "Renamed" : "Original"}};
            const nodegraph::Value::Object disabled{{"key", "unix"}, {"path", restored ? "/different.sock" : "/initial.sock"}};
            write.setField(connection,
                           "settings",
                           nodegraph::Value::Object{{"selected", "stdio"}, {"available", nodegraph::Value::Array{selected, disabled}}});
            thread = write.upsert({nodegraph::NodeKind::Thread, "restart-a"});
            static_cast<void>(write.finish());
        }
        return ui::NodeGraphUiAdapter(graph).turnSettings(thread).value();
    };
    auto a = context("private-command-a");
    a.providerAuthorityRevision = 1;
    a.threadIncarnation = 101;
    auto b = a;
    b.identity = "restart-b/α%";
    b.threadIncarnation = 102;
    auto other = a;
    other.serverIdentity = context("private-command-b").serverIdentity;
    bool passed =
        expect(!a.serverIdentity.empty() && a.serverIdentity != other.serverIdentity, "private bridge invocations isolate drafts");
    if (mode == "--draft-restart-profile") {
        ComposerPane composer;
        composer.setTurnSettingsContext(a);
        passed &= expect(composer.promptEditor()->toPlainText().isEmpty(), "an independent profile cannot load the first profile's text");
        composer.promptEditor()->setPlainText("isolated profile draft");
    } else if (mode == "--draft-restart-write") {
        ComposerPane composer;
        composer.setTurnSettingsContext(a);
        composer.promptEditor()->setPlainText(first);
        composer.setTurnSettingsContext(other);
        passed &= expect(composer.promptEditor()->toPlainText().isEmpty(), "another server cannot inherit a matching thread's text");
        composer.promptEditor()->setPlainText("other server draft");
        composer.setTurnSettingsContext(b);
        composer.promptEditor()->setPlainText(second);
        auto creation = a;
        creation.identity = "creation:unsubmitted";
        composer.setTurnSettingsContext(creation);
        composer.promptEditor()->setPlainText("no persistent thread yet");
        composer.setTurnSettingsContext(b);
        composer.promptEditor()->insertPlainText("active at shutdown");
    } else if (mode == "--draft-restart-read") {
        ComposerPane composer;
        auto startup = a;
        startup.identity.clear();
        startup.providerAuthorityRevision = 0;
        composer.setTurnSettingsContext(startup);
        startup.providerAuthorityRevision = 2;
        composer.setTurnSettingsContext(startup);
        startup.providerAuthorityRevision = 3;
        composer.setTurnSettingsContext(startup);
        a.providerAuthorityRevision = b.providerAuthorityRevision = other.providerAuthorityRevision = 3;
        a.threadIncarnation = 201;
        b.threadIncarnation = 202;
        composer.setTurnSettingsContext(a);
        passed &=
            expect(composer.promptEditor()->toPlainText() == first, "restart restores exact whitespace, Unicode and trailing newlines");
        passed &= expect(composer.hasUnsentDraft(b.identity), "unvisited restored threads expose their draft indicator");
        composer.setCanSubmit(true);
        ComposerPane::Actions actions;
        actions.submit = [](QString, std::vector<AttachmentDraft>) {
            return false;
        };
        composer.setActions(actions);
        auto* send = composer.findChild<QPushButton*>("composerSendButton");
        send->click();
        passed &= expect(composer.promptEditor()->toPlainText() == first, "rejected restored submission preserves its draft");
        actions.submit = [](QString, std::vector<AttachmentDraft>) {
            return true;
        };
        composer.setActions(std::move(actions));
        send->click();
        passed &= expect(composer.promptEditor()->toPlainText().isEmpty(), "admitted restored submission clears its draft");
        composer.setTurnSettingsContext(b);
        passed &= expect(composer.promptEditor()->toPlainText() == "active at shutdown" + second,
                         "restart restores the active draft without a final thread switch");
        composer.forgetThreadDraft(b.identity, 1);
        passed &= expect(composer.hasUnsentDraft(b.identity), "stale retirement cannot delete the current draft incarnation");
        composer.forgetThreadDraft(b.identity, b.threadIncarnation);
        composer.setTurnSettingsContext(other);
        passed &=
            expect(composer.promptEditor()->toPlainText() == "other server draft", "matching thread ids retain independent server drafts");
        auto creation = a;
        creation.identity = "creation:unsubmitted";
        composer.setTurnSettingsContext(creation);
        passed &=
            expect(composer.promptEditor()->toPlainText().isEmpty(), "uncreated local threads are not restored into unrelated drafts");
    } else if (mode == "--draft-restart-clean") {
        ComposerPane composer;
        composer.setTurnSettingsContext(a);
        passed &= expect(composer.promptEditor()->toPlainText().isEmpty(), "another restart cannot resurrect an admitted prompt");
        composer.setTurnSettingsContext(b);
        passed &= expect(composer.promptEditor()->toPlainText().isEmpty() && !composer.hasUnsentDraft(b.identity),
                         "another restart cannot resurrect a deleted thread's draft");
        composer.setTurnSettingsContext(other);
        passed &= expect(composer.promptEditor()->toPlainText() == "other server draft", "cleanup leaves other servers intact");
        ++other.providerAuthorityRevision;
        composer.setTurnSettingsContext(other);
        passed &= expect(composer.promptEditor()->toPlainText().isEmpty(), "provider replacement still retires its drafts");
    } else {
        QTemporaryDir preferences(QDir::tempPath() + "/composer-restart-XXXXXX");
        passed &= expect(preferences.isValid(), "restart fixtures have isolated preferences");
        for (const auto* step : {"--draft-restart-write", "--draft-restart-profile", "--draft-restart-read", "--draft-restart-clean"}) {
            QProcess child;
            const auto root =
                QString::fromLatin1(step) == "--draft-restart-profile" ? preferences.filePath("profile-b") : preferences.path();
            child.start(QCoreApplication::applicationFilePath(), {QString::fromLatin1(step), root});
            const bool finished = child.waitForFinished(15000);
            const bool succeeded = finished && child.exitStatus() == QProcess::NormalExit && child.exitCode() == 0;
            passed &= expect(succeeded, step);
            if (!succeeded) {
                std::cerr << child.readAllStandardError().toStdString();
            }
        }
    }
    return passed;
}

bool attachmentLayoutFollowsFontAndWidth() {
  const QFont original = qApp->font();
  ComposerPane composer;
  std::vector<AttachmentDraft> attachments;
  for (int row = 0; row < 6; ++row)
    attachments.push_back({"/workspace/file-" + std::to_string(row),
                           "Long attachment filename with spaces α " +
                               std::to_string(row), "text/plain", 1});
  composer.setAttachments(attachments);
  composer.show();
  auto *scroll = composer.findChild<QScrollArea *>();
  bool result = true;
  for (int points : {10, 16, 10}) {
    QFont font = original;
    font.setPointSize(points);
    qApp->setFont(font);
    for (int width : {900, 440, 900}) {
      composer.resize(width, composer.sizeHint().height());
      for (int pass = 0; pass < 4; ++pass)
        QCoreApplication::processEvents();
      result &= expect(scroll->verticalScrollBar()->maximum() > 0,
                       "attachments beyond four rows scroll without external sizing");
      for (auto *box : composer.findChildren<QFrame *>("attachmentFileBox")) {
        auto *label = box->findChild<QLabel *>();
        result &= expect(label && label->height() >= label->heightForWidth(label->width()),
                         "attachment text fits after font and width changes");
      }
      for (auto *button : scroll->findChildren<QPushButton *>())
        result &= expect(button->height() >= button->sizeHint().height(),
                         "attachment removal caption fits enlarged fonts");
      auto *layout = scroll->widget()->layout();
      const int fourthBottom = layout->itemAt(3)->geometry().bottom() + 1;
      result &= expect(scroll->viewport()->height() == fourthBottom,
                       "attachment viewport ends at the fourth natural row");
    }
  }
  composer.setAttachments({attachments.front()});
  for (int pass = 0; pass < 4; ++pass)
    QCoreApplication::processEvents();
  result &= expect(scroll->verticalScrollBar()->maximum() == 0,
                   "one attachment shrinks the viewport without stale scroll range");
  composer.clearDraft();
  result &= expect(!scroll->isVisible(), "empty attachment panel disappears");
  qApp->setFont(original);
  return result;
}

bool controlsRetainUsableGeometryAndAuthority() {
  const QFont originalFont = qApp->font();
  const QString originalStyle = qApp->styleSheet();
  bool result = true;
  for (int points : {10, 16}) {
    QFont font = originalFont;
    font.setPointSize(points);
    qApp->setFont(font);
    qApp->setStyleSheet(UiStyle::applicationStyleSheet());
    TurnSettingsPolicy policy;
    TurnSettingsWidget settings(policy);
    settings.show();
    auto *model = settings.findChild<QComboBox *>("codexModel");
    auto *access = settings.findChild<QComboBox *>("codexSandbox");
    const auto y = [&settings](QWidget *widget) {
      return widget->mapTo(&settings, QPoint{}).y();
    };
    for (int width : {1800, 360, 1800}) {
      settings.resize(width, settings.layout()->heightForWidth(width));
      QCoreApplication::processEvents();
      result &= expect((width == 1800) == (y(model) == y(access)),
                       "settings reflow in place between four and two columns");
      for (const char *name : {"codexModel", "codexEffort", "codexApproval",
                               "codexSandbox", "codexNetwork", "codexPersonality"}) {
        auto *control = settings.findChild<QComboBox *>(name);
        result &= expect(control->width() >= control->minimumSizeHint().width() &&
                             control->height() >= control->minimumSizeHint().height(),
                         "settings respect font-dependent control geometry");
      }
    }
    auto* more = settings.findChild<QToolButton*>("codexMoreSettings");
    auto* profile = settings.findChild<QComboBox*>("codexPermissionProfile");
    auto* reviewer = settings.findChild<QComboBox*>("codexReviewer");
    auto* contents = profile->parentWidget()->parentWidget();
    for (const int width : {640, 360, 640}) {
        contents->resize(width, contents->layout()->heightForWidth(width));
        contents->layout()->activate();
        result &= expect(profile->width() >= profile->minimumSizeHint().width() && reviewer->width() >= reviewer->minimumSizeHint().width(),
                         "More settings reflow without clipping enlarged controls");
        result &= expect(more->menu()->actions().size() == 1, "More uses the existing controls through its single widget action");
    }
    ComposerPane composer;
    composer.resize(700, composer.sizeHint().height());
    composer.setActiveTurn(true);
    composer.setCanSubmit(false);
    composer.show();
    QCoreApplication::processEvents();
    for (auto *button : composer.findChildren<QPushButton *>()) {
      if (button->text() != "Stop" && button->text() != "Steer")
        continue;
      result &= expect(!button->isEnabled(), "observer cannot steer or stop");
      result &= expect(button->width() >= button->sizeHint().width(),
                       "composer action captions fit enlarged fonts");
    }
    composer.setCanSubmit(true);
    for (auto *button : composer.findChildren<QPushButton *>())
      if (button->text() == "Stop")
        result &= expect(button->isEnabled(), "controller can stop without a draft");
  }
  qApp->setFont(originalFont);
  qApp->setStyleSheet(originalStyle);
  return result;
}

ui::ThreadListRow
row(std::string id, std::string title,
    nodegraph::NodeStatus status = nodegraph::NodeStatus::Unknown) {
  ui::ThreadListRow result;
  result.id = std::move(id);
  result.presentationKey = result.id;
  result.title = std::move(title);
  result.status = std::move(status);
  result.cwd = "/workspace";
  return result;
}

bool threadPaneSnapshotAndActionContract() {
  nodegraph::NodeGraph graph;
  nodegraph::NodeRef rootTarget;
  nodegraph::NodeRef childTarget;
  {
    auto write = graph.write();
    rootTarget = write.upsert({nodegraph::NodeKind::Thread, "root"});
    childTarget = write.upsert({nodegraph::NodeKind::Thread, "child"});
    static_cast<void>(write.finish());
  }
  ThreadPane pane;
  pane.resize(320, 520);
  ui::ThreadListSnapshot snapshot;
  snapshot.selectedThreadId = "child";
  snapshot.providerReady = true;
  snapshot.canControl = true;
  ui::ThreadListRow root = row("root", "Root", nodegraph::NodeStatus::Running);
  root.target = rootTarget;
  root.children.push_back(
      row("child", "Child", nodegraph::NodeStatus::Completed));
  root.children.front().target = childTarget;
  snapshot.roots.push_back(std::move(root));

  nodegraph::NodeRef selected;
  ThreadPane::Actions actions;
  actions.select = [&](const nodegraph::NodeRef &target) { selected = target; };
  pane.setActions(std::move(actions));
  pane.refresh(snapshot);
  pane.show();
  QCoreApplication::processEvents();
  auto *tree = pane.findChild<QTreeWidget *>(QStringLiteral("threadList"));
  QTreeWidgetItem *rootItem = tree ? tree->topLevelItem(0) : nullptr;
  QTreeWidgetItem *childItem =
      rootItem && rootItem->childCount() == 1 ? rootItem->child(0) : nullptr;
  bool result = expect(tree && tree->topLevelItemCount() == 1 && rootItem &&
                           childItem && tree->currentItem() == childItem,
                       "a selected child retains its native tree hierarchy");
  if (tree) {
    selected.reset();
    tree->setCurrentItem(rootItem);
    tree->setCurrentItem(childItem);
    QCoreApplication::processEvents();
    result &= expect(selected == childTarget,
                     "the established action API emits the exact target");
  }

  ui::ThreadListRow draft;
  draft.id = "draft:new-thread";
  draft.presentationKey = "creation:test";
  draft.title = "New thread";
  draft.cwd = "/workspace";
  pane.beginOptimisticThread(draft);
  QCoreApplication::processEvents();
  result &= expect(tree && tree->topLevelItemCount() == 2,
                   "the optimistic row appears through normal refresh");
  pane.discardOptimisticThread("draft:new-thread");
  QCoreApplication::processEvents();
  result &= expect(tree && tree->topLevelItemCount() == 1,
                   "confirming the draft removes only its optimistic row");
  return result;
}

VisibleCardData card(CardKind kind, std::string item, CardPayload payload) {
  VisibleCardData result;
  result.key = AuthoritativeItemKey{"thread", "turn", item};
  result.kind = kind;
  result.threadId = "thread";
  result.turnId = "turn";
  result.itemId = std::move(item);
  result.payload = std::move(payload);
  return result;
}

bool conversationOwnershipAndAtomicReconcileContract() {
  ConversationView view;
  view.resize(820, 620);
  view.show();
  ConversationSnapshot snapshot;
  snapshot.threadId = "thread";
  TurnSection section;
  section.key = "turn";
  section.turnId = "turn";
  section.cards.push_back(
      card(CardKind::UserMessage, "user", UserMessageData{"Question", {}}));
  section.rootCardKey = section.cards.front().key;
  section.cards.push_back(
      card(CardKind::AgentMessage, "agent", AgentMessageData{"Answer", "final_answer"}));
  snapshot.sections.push_back(std::move(section));
  const bool reconciled = changed(view.reconcile(snapshot));
  QCoreApplication::processEvents();

  const QModelIndex owner = view.conversationModel()->index(0);
  const QModelIndex answer = view.conversationModel()->index(1);
  bool result =
      expect(reconciled && view.conversationModel()->rowCount() == 2 &&
                 owner.data(ConversationItemModel::TurnRootRole).toBool() &&
                 answer.data(ConversationItemModel::NestedCardRole).toBool() &&
                 view.visualRect(answer).left() > view.visualRect(owner).left(),
             "one reconcile exposes a complete virtualized turn");
  const qulonglong presentationPasses =
      view.property("graphRefreshPasses").toULongLong();
  result &= expect(view.reconcile(snapshot) ==
                           ConversationView::ReconciliationResult::Unchanged &&
                       view.property("graphRefreshPasses").toULongLong() ==
                           presentationPasses,
                   "repeating identical visible state performs no Qt "
                   "presentation pass");
  return result;
}

bool nestedWheelGestureHasOneRoutingOwner(bool measurePerformance) {
  MiddleRegionWidget region;
  region.resize(1100, 700);
  region.show();
  ConversationView &conversation = region.conversation();
  ConversationSnapshot snapshot;
  snapshot.threadId = "thread";
  TurnSection section;
  section.key = "turn";
  section.turnId = "turn";
  std::string longMessage;
  std::string commandText;
  std::string commandOutput;
  for (int line = 0; line < 70; ++line)
    longMessage += "outer conversation line " + std::to_string(line) + '\n';
  for (int line = 0; line < 40; ++line)
    commandText += "printf command-line-" + std::to_string(line) + '\n';
  for (int line = 0; line < 100; ++line)
    commandOutput += "nested output " + std::to_string(line) + '\n';
  section.cards.push_back(
      card(CardKind::UserMessage, "user", UserMessageData{longMessage, {}}));
  section.rootCardKey = section.cards.front().key;
  section.cards.push_back(card(
      CardKind::CommandExecution, "command",
      CommandExecutionData{commandText, commandOutput, "/workspace", 0, 1}));
  snapshot.sections.push_back(std::move(section));
  bool result = expect(changed(conversation.reconcile(snapshot)),
                       "real nested-wheel fixture reconciles");
  for (int pass = 0; pass < 8; ++pass)
    QCoreApplication::processEvents();

  CommandOutputView *const output = conversation.findChild<CommandOutputView *>(
      QStringLiteral("commandOutputView"));
  ContentSizedTextView *const command = dynamic_cast<ContentSizedTextView *>(
      conversation.findChild<QTextEdit *>(QStringLiteral("commandTextView")));
  ConversationCard *commandCard = nullptr;
  for (QWidget *candidate = output; candidate && candidate != &conversation;
       candidate = candidate->parentWidget()) {
    if ((commandCard = qobject_cast<ConversationCard *>(candidate)))
      break;
  }
  result &= expect(output && command && commandCard && output->isVisible() &&
                       command->isVisible(),
                   "the wheel fixture uses one real expanded materialized "
                   "command card");
  if (!output || !command || !commandCard)
    return false;

  output->setFocus(Qt::MouseFocusReason);
  QCoreApplication::processEvents();
  QScrollBar *const inner = output->verticalScrollBar();
  QScrollBar *const commandInner = command->verticalScrollBar();
  QScrollBar *const outer = conversation.verticalScrollBar();
  class ApplicationScrollRouter final : public QObject {
  public:
    explicit ApplicationScrollRouter(MiddleRegionWidget &region)
        : region_(region) {}

    int maximumDepth = 0;
    bool overflow = false;
    bool topLevelConsumed = false;

  protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
      if (!event || event->type() != QEvent::Wheel)
        return false;
      const bool topLevel = depth_ == 0;
      ++depth_;
      maximumDepth = std::max(maximumDepth, depth_);
      if (depth_ > 3) {
        overflow = true;
        --depth_;
        return true;
      }
      const bool consumed = region_.routeScrollEvent(watched, event);
      if (topLevel)
        topLevelConsumed = consumed;
      --depth_;
      return consumed;
    }

  private:
    MiddleRegionWidget &region_;
    int depth_ = 0;
  } router(region);

  struct WheelSample {
    QPointF position;
    QPoint pixelDelta;
    QPoint angleDelta;
    QPointF globalPosition;
    Qt::MouseButtons buttons = Qt::NoButton;
    Qt::KeyboardModifiers modifiers = Qt::NoModifier;
    Qt::ScrollPhase phase = Qt::NoScrollPhase;
    bool inverted = false;
    Qt::MouseEventSource source = Qt::MouseEventNotSynthesized;
    const QPointingDevice *device = nullptr;
    ulong timestamp = 0;
  };
  class WheelProbe final : public QObject {
  public:
    std::vector<WheelSample> samples;

    void clear() { samples.clear(); }

  protected:
    bool eventFilter(QObject *, QEvent *event) override {
      if (event && event->type() == QEvent::Wheel) {
        const auto *wheel = static_cast<QWheelEvent *>(event);
        samples.push_back({wheel->position(), wheel->pixelDelta(),
                           wheel->angleDelta(), wheel->globalPosition(),
                           wheel->buttons(), wheel->modifiers(), wheel->phase(),
                           wheel->inverted(), wheel->source(),
                           wheel->pointingDevice(), wheel->timestamp()});
      }
      return false;
    }
  } outerProbe, outputProbe, commandProbe;

  qApp->installEventFilter(&router);
  conversation.viewport()->installEventFilter(&outerProbe);
  output->viewport()->installEventFilter(&outputProbe);
  command->viewport()->installEventFilter(&commandProbe);
  ulong nextTimestamp = 42000;
  const QPointingDevice *const device =
      QPointingDevice::primaryPointingDevice();
  const auto wheelPosition = [](const QWidget *target) {
    return QPointF(target->rect().center()) + QPointF(0.25, 0.75);
  };
  const auto sendAt = [&](QWidget *target, Qt::ScrollPhase phase,
                          QPoint pixelDelta, QPoint angleDelta = {},
                          Qt::MouseButtons buttons = Qt::NoButton,
                          Qt::KeyboardModifiers modifiers = Qt::NoModifier,
                          bool inverted = false, std::optional<QPointF> position = {}) -> ulong {
    const QPointF local = position.value_or(wheelPosition(target));
    QWheelEvent event(local, target->mapToGlobal(local), pixelDelta, angleDelta,
                      buttons, modifiers, phase, inverted,
                      Qt::MouseEventSynthesizedByApplication, device);
    const ulong timestamp = ++nextTimestamp;
    event.setTimestamp(timestamp);
    event.ignore();
    router.topLevelConsumed = false;
    static_cast<void>(QApplication::sendEvent(target, &event));
    result &= expect(router.topLevelConsumed && event.isAccepted(),
                     "the sole middle-region router consumes the source "
                     "wheel event");
    return timestamp;
  };
  const auto sendOutput = [&](Qt::ScrollPhase phase, QPoint pixelDelta,
                              QPoint angleDelta = {}) {
    return sendAt(output->viewport(), phase, pixelDelta, angleDelta);
  };

  result &= expect(inner->maximum() > inner->minimum() &&
                       commandInner->maximum() > commandInner->minimum() &&
                       outer->maximum() > outer->minimum(),
                   "the real command and conversation expose independent "
                   "scroll ranges");

  // Platforms may omit ScrollBegin. Test the visible real command editor
  // before moving its card out of the viewport.
  commandInner->setValue(commandInner->minimum());
  const int commandBefore = commandInner->value();
  const int outerBeforeCommand = outer->value();
  commandProbe.clear();
  outerProbe.clear();
  static_cast<void>(
      sendAt(command->viewport(), Qt::ScrollUpdate, {}, QPoint(0, -120)));
  static_cast<void>(sendAt(conversation.viewport(), Qt::ScrollEnd, {}));
  result &= expect(commandInner->value() > commandBefore &&
                       outer->value() == outerBeforeCommand &&
                       commandProbe.samples.size() == 2 &&
                       commandProbe.samples.back().phase == Qt::ScrollEnd &&
                       outerProbe.samples.empty(),
                   "a missing-Begin command-text gesture retains one native "
                   "owner through crossed End");

  // Lifecycle-only events must not release a command-output pause, and an
  // established owner remains authoritative after the pointer leaves the
  // complete center region. End over a sibling pane must also retire it.
  CommandOutputView::State detached = output->state();
  detached.followsLatest = true;
  detached.value = inner->maximum();
  output->restoreState(detached);
  outer->setValue(outer->maximum());
  static_cast<void>(sendOutput(Qt::ScrollBegin, {}));
  static_cast<void>(sendOutput(Qt::ScrollUpdate, {}, QPoint(0, 120)));
  static_cast<void>(sendOutput(Qt::ScrollEnd, {}));
  result &= expect(!output->followsLatest() &&
                       conversation.mode() == ConversationView::Mode::Paused &&
                       outer->value() == outer->maximum(),
                   "an upward output gesture establishes the semantic pause "
                   "used by the zero-intent regression");
  outerProbe.clear();
  const QPointF paneGlobal =
      region.threads().mapToGlobal(wheelPosition(&region.threads()));
  const QPointF paneInOuter =
      conversation.viewport()->mapFromGlobal(paneGlobal);
  static_cast<void>(sendAt(conversation.viewport(), Qt::ScrollBegin, {}));
  static_cast<void>(sendAt(&region.threads(), Qt::ScrollUpdate, QPoint(24, 0)));
  static_cast<void>(sendAt(&region.threads(), Qt::ScrollEnd, {}));
  result &= expect(
      !output->followsLatest() &&
          conversation.mode() == ConversationView::Mode::Paused &&
          outerProbe.samples.size() == 3 &&
          outerProbe.samples[1].position == paneInOuter &&
          outerProbe.samples[1].globalPosition == paneGlobal &&
          outerProbe.samples.back().phase == Qt::ScrollEnd,
      "zero-intent lifecycle preserves pause state, fractional coordinates, "
      "and the outer owner beyond the center region");

  inner->setValue(inner->maximum() / 2);
  outer->setValue(outer->maximum() / 2);
  const int innerAfterOutsideEnd = inner->value();
  const int outerAfterOutsideEnd = outer->value();
  outputProbe.clear();
  outerProbe.clear();
  static_cast<void>(sendOutput(Qt::ScrollUpdate, {}, QPoint(0, -120)));
  static_cast<void>(sendOutput(Qt::ScrollEnd, {}));
  result &=
      expect(inner->value() > innerAfterOutsideEnd &&
                 outer->value() == outerAfterOutsideEnd &&
                 outputProbe.samples.size() == 2 && outerProbe.samples.empty(),
             "End outside the center retires the owner before a new "
             "missing-Begin nested gesture");

  // Rule 1: starting outside a nested output fixes the outer owner even when
  // the pointer later crosses the output, reverses, sends zero, and ends there.
  outer->setValue(outer->maximum() / 2);
  inner->setValue(inner->maximum() / 2);
  const int outerBeforeCrossing = outer->value();
  const int innerBeforeCrossing = inner->value();
  outerProbe.clear();
  outputProbe.clear();
  static_cast<void>(sendAt(conversation.viewport(), Qt::ScrollBegin, {}));
  const ulong crossedTimestamp =
      sendOutput(Qt::ScrollUpdate, {}, QPoint(0, 120));
  const int outerAfterUp = outer->value();
  const QPointF crossedGlobal =
      output->viewport()->mapToGlobal(wheelPosition(output->viewport()));
  const ulong zeroTimestamp =
      sendAt(output->viewport(), Qt::ScrollUpdate, {}, {}, Qt::MiddleButton,
             Qt::AltModifier, true);
  static_cast<void>(sendOutput(Qt::ScrollUpdate, {}, QPoint(0, -120)));
  static_cast<void>(sendOutput(Qt::ScrollEnd, {}));
  result &= expect(
      outerAfterUp < outerBeforeCrossing && outer->value() > outerAfterUp &&
          inner->value() == innerBeforeCrossing &&
          outputProbe.samples.empty() && outerProbe.samples.size() == 5 &&
          outerProbe.samples[1].timestamp == crossedTimestamp &&
          outerProbe.samples[1].angleDelta == QPoint(0, 120) &&
          outerProbe.samples[1].source ==
              Qt::MouseEventSynthesizedByApplication &&
          outerProbe.samples[1].device == device &&
          outerProbe.samples[2].timestamp == zeroTimestamp &&
          outerProbe.samples[2].globalPosition == crossedGlobal &&
          outerProbe.samples[2].buttons == Qt::MiddleButton &&
          outerProbe.samples[2].modifiers == Qt::AltModifier &&
          outerProbe.samples[2].inverted &&
          outerProbe.samples.back().phase == Qt::ScrollEnd,
      "a gesture that starts outside command output keeps the conversation "
      "owner and exact lifecycle after crossing into output");

  // Rule 2: a nested start already at the chosen directional edge gives the
  // complete gesture to the conversation, in both directions.
  outer->setValue(outer->maximum() / 2);
  inner->setValue(inner->minimum());
  const int outerBeforeTopBoundary = outer->value();
  outerProbe.clear();
  outputProbe.clear();
  static_cast<void>(sendOutput(Qt::ScrollBegin, {}));
  static_cast<void>(sendOutput(Qt::ScrollUpdate, {}, QPoint(0, 120)));
  static_cast<void>(
      sendAt(conversation.viewport(), Qt::ScrollUpdate, {}, QPoint(0, 120)));
  static_cast<void>(sendAt(conversation.viewport(), Qt::ScrollEnd, {}));
  result &= expect(
      outer->value() < outerBeforeTopBoundary &&
          inner->value() == inner->minimum() && outputProbe.samples.empty() &&
          outerProbe.samples.size() == 3 &&
          outerProbe.samples.front().phase == Qt::ScrollUpdate &&
          outerProbe.samples.back().phase == Qt::ScrollEnd,
      "an upward gesture starting at the output top chooses and retains the "
      "conversation owner");

  outer->setValue(outer->maximum() / 2);
  inner->setValue(inner->maximum());
  const int outerBeforeBottomBoundary = outer->value();
  outerProbe.clear();
  outputProbe.clear();
  static_cast<void>(sendOutput(Qt::ScrollBegin, {}));
  static_cast<void>(sendOutput(Qt::ScrollUpdate, {}, QPoint(0, -120)));
  static_cast<void>(sendOutput(Qt::ScrollEnd, {}));
  result &= expect(
      outer->value() > outerBeforeBottomBoundary &&
          inner->value() == inner->maximum() && outputProbe.samples.empty() &&
          outerProbe.samples.size() == 2 &&
          outerProbe.samples.back().phase == Qt::ScrollEnd,
      "a downward gesture starting at the output bottom chooses and retains "
      "the conversation owner");

  // Rule 3: a scrollable nested origin keeps the whole gesture. Reaching its
  // edge, reversing, and crossing the pointer never transfers to the outer
  // view; follow-tail is committed only when the complete gesture ends.
  CommandOutputView::State following = output->state();
  following.followsLatest = true;
  following.value = inner->maximum();
  output->restoreState(following);
  QCoreApplication::processEvents();
  outer->setValue(outer->maximum() / 2);
  const int outerBeforeInnerGesture = outer->value();
  outerProbe.clear();
  outputProbe.clear();
  static_cast<void>(sendOutput(Qt::ScrollBegin, {}));
  static_cast<void>(sendOutput(Qt::ScrollUpdate, {}, QPoint(0, 120)));
  const int innerAfterUp = inner->value();
  const bool detachedAfterUp = !output->followsLatest();
  static_cast<void>(sendOutput(Qt::ScrollUpdate, QPoint(0, 48)));
  for (int step = 0; step < 100 && inner->value() < inner->maximum(); ++step)
    static_cast<void>(sendOutput(Qt::ScrollUpdate, {}, QPoint(0, -120)));
  const bool remainsDetachedAtBottom =
      inner->value() == inner->maximum() && !output->followsLatest();
  static_cast<void>(
      sendAt(conversation.viewport(), Qt::ScrollUpdate, {}, QPoint(0, -120)));
  static_cast<void>(sendAt(conversation.viewport(), Qt::ScrollUpdate, {}));
  static_cast<void>(sendAt(conversation.viewport(), Qt::ScrollEnd, {}));
  result &= expect(
      innerAfterUp < inner->maximum() && detachedAfterUp &&
          remainsDetachedAtBottom && output->followsLatest() &&
          outer->value() == outerBeforeInnerGesture &&
          outerProbe.samples.empty() && outputProbe.samples.size() >= 2 &&
          outputProbe.samples[1].pixelDelta == QPoint(0, 48) &&
          outputProbe.samples.back().phase == Qt::ScrollEnd &&
          commandCard->findChild<CommandOutputView *>(
              QStringLiteral("commandOutputView")) == output,
      "a scrollable output owns pixel/angle continuation through its edge, "
      "crossing, reversal, and follow-tail commit");

  // Every NoScrollPhase notch is independent: it hands outward at an existing
  // edge, and remains nested when that editor can move.
  inner->setValue(inner->minimum());
  outer->setValue(outer->maximum() / 2);
  const int outerBeforeEdgeNotch = outer->value();
  outerProbe.clear();
  outputProbe.clear();
  static_cast<void>(sendOutput(Qt::NoScrollPhase, {}, QPoint(0, 120)));
  const bool edgeNotchMovedOuter = outer->value() < outerBeforeEdgeNotch;
  inner->setValue(inner->maximum() / 2);
  const int innerBeforeNestedNotch = inner->value();
  const int outerBeforeNestedNotch = outer->value();
  static_cast<void>(sendOutput(Qt::NoScrollPhase, {}, QPoint(0, 120)));
  result &= expect(
      edgeNotchMovedOuter && inner->value() < innerBeforeNestedNotch &&
          outer->value() == outerBeforeNestedNotch &&
          outerProbe.samples.size() == 1 && outputProbe.samples.size() == 1,
      "standalone wheel notches choose outer only at the nested "
      "directional edge");

  codexui::ExpandingPromptEditor *editor = region.composer().promptEditor();
  QString draft;
  for (int line = 0; line < 80; ++line)
    draft += QStringLiteral("composer line %1\n").arg(line);
  editor->setPlainText(draft);
  QCoreApplication::processEvents();
  QScrollBar *const editorScroll = editor->verticalScrollBar();
  editorScroll->setValue(editorScroll->maximum() / 2);
  outer->setValue(outer->maximum() / 2);
  WheelProbe editorProbe;
  editor->viewport()->installEventFilter(&editorProbe);
  const int editorBefore = editorScroll->value();
  const int outerBeforeComposer = outer->value();
  result &= expect(editorScroll->maximum() > editorScroll->minimum(),
                   "composer wheel fixture has an editor scroll range");
  static_cast<void>(sendAt(editor->viewport(), Qt::ScrollBegin, {}));
  static_cast<void>(
      sendAt(editor->viewport(), Qt::ScrollUpdate, {}, QPoint(0, 120)));
  static_cast<void>(sendAt(conversation.viewport(), Qt::ScrollEnd, {}));
  result &= expect(editorScroll->value() < editorBefore &&
                       outer->value() == outerBeforeComposer &&
                       editorProbe.samples.size() == 3 &&
                       editorProbe.samples.back().phase == Qt::ScrollEnd,
                   "a composer gesture stays with its native editor after "
                   "pointer crossing");

  std::vector<AttachmentDraft> attachments;
  for (int index = 0; index < 12; ++index)
    attachments.push_back({"/workspace/file-" + std::to_string(index),
                           "file-" + std::to_string(index), "text/plain", 1});
  region.composer().setAttachments(std::move(attachments));
  QCoreApplication::processEvents();
  QScrollArea *const attachmentScroll =
      region.composer().findChild<QScrollArea *>();
  QCoreApplication::processEvents();
  QScrollBar *const attachmentBar =
      attachmentScroll ? attachmentScroll->verticalScrollBar() : nullptr;
  result &= expect(attachmentBar &&
                       attachmentBar->maximum() > attachmentBar->minimum(),
                   "composer attachment fixture has a scroll range");
  if (attachmentBar) {
    WheelProbe attachmentProbe;
    attachmentScroll->viewport()->installEventFilter(&attachmentProbe);
    attachmentBar->setValue(attachmentBar->maximum() / 2);
    outer->setValue(outer->maximum() / 2);
    const int attachmentBefore = attachmentBar->value();
    const int outerBeforeAttachment = outer->value();
    static_cast<void>(
        sendAt(attachmentScroll->viewport(), Qt::ScrollBegin, {}));
    static_cast<void>(sendAt(attachmentScroll->viewport(), Qt::ScrollUpdate, {},
                             QPoint(0, 120)));
    static_cast<void>(sendAt(conversation.viewport(), Qt::ScrollEnd, {}));
    result &= expect(attachmentBar->value() < attachmentBefore &&
                         outer->value() == outerBeforeAttachment,
                     "an attachment gesture moves only its native scroll "
                     "surface after pointer crossing");
    result &= expect(attachmentProbe.samples.size() == 3 &&
                         attachmentProbe.samples.back().phase == Qt::ScrollEnd,
                     "the attachment owner receives the complete gesture "
                     "lifecycle");
  }

  struct NativeWheelBar : QScrollBar {
    using QScrollBar::wheelEvent;
  } native;
  native.setRange(outer->minimum(), outer->maximum());
  native.setSingleStep(outer->singleStep());
  native.setPageStep(outer->pageStep());
  const int savedLines = QApplication::wheelScrollLines();
  for (int lines : {1, 3, 7}) {
    QApplication::setWheelScrollLines(lines);
    for (Qt::KeyboardModifiers modifiers :
         {Qt::KeyboardModifiers{}, Qt::KeyboardModifiers{Qt::ControlModifier},
          Qt::KeyboardModifiers{Qt::ShiftModifier}}) {
      outer->setValue(outer->maximum() / 2);
      native.setValue(outer->value());
      static_cast<void>(sendAt(conversation.viewport(), Qt::ScrollBegin, {}));
      for (int delta : {-120, -1, -1, -1, -1, 4, 120}) {
        QWheelEvent reference({}, {}, QPoint(0, -17), QPoint(0, delta),
                              Qt::NoButton, modifiers, Qt::ScrollUpdate, false);
        native.wheelEvent(&reference);
        static_cast<void>(sendAt(conversation.viewport(), Qt::ScrollUpdate,
                                 QPoint(0, -17), QPoint(0, delta),
                                 Qt::NoButton, modifiers));
        result &= expect(outer->value() == native.value(),
                         "conversation uses Qt native distance, fractional "
                         "accumulation, direction and configured scroll lines");
      }
      static_cast<void>(sendAt(conversation.viewport(), Qt::ScrollEnd, {}));
    }
  }
  QApplication::setWheelScrollLines(savedLines);
  outer->setValue(outer->maximum() / 2);
  const int beforePixels = outer->value();
  static_cast<void>(sendAt(conversation.viewport(), Qt::ScrollUpdate, QPoint(0, 9)));
  static_cast<void>(sendAt(conversation.viewport(), Qt::ScrollEnd, {}));
  result &= expect(outer->value() == beforePixels - 9,
                   "pixel-only scrolling works without a Begin event");

  ui::ThreadListSnapshot projects;
  for (int group = 0; group < 12; ++group) {
      ui::ThreadListRow project;
      project.kind = ui::ThreadRowKind::Project;
      project.id = project.presentationKey = "wheel-project-" + std::to_string(group);
      project.title = project.id;
      for (int row = 0; row < 24; ++row) {
          ui::ThreadListRow thread;
          thread.id = thread.presentationKey = project.id + "-thread-" + std::to_string(row);
          thread.title = thread.id;
          project.children.push_back(std::move(thread));
      }
      projects.roots.push_back(std::move(project));
  }
  region.threads().refresh(projects);
  auto* threadList = region.threads().findChild<QTreeWidget*>("threadList");
  threadList->expandAll();
  for (int pass = 0; pass < 4; ++pass) {
      QCoreApplication::processEvents();
  }
  const auto bodyAtTop = [&]() {
      QTreeView* body = nullptr;
      for (auto* candidate : region.threads().findChildren<QTreeView*>("projectThreadBody")) {
          if (candidate->rootIndex() == threadList->model()->index(0, 0)) {
              body = candidate;
          }
      }
      return body;
  };
  QPointer<QTreeView> projectBody = bodyAtTop();
  result &= expect(projectBody && threadList->verticalScrollBar()->maximum() > 100,
                   "real project and threads panel expose nested scrolling ranges");
  if (projectBody) {
      auto* threadScroll = threadList->verticalScrollBar();
      const int conversationBeforeProjects = outer->value();
      for (const bool right : {false, true}) {
          for (const int direction : {-1, 1}) {
              threadScroll->setValue(40);
              projectBody = bodyAtTop();
              auto* projectScroll = projectBody->verticalScrollBar();
              projectScroll->setValue(projectScroll->maximum() / 2);
              const int projectBefore = projectScroll->value();
              const int panelBefore = threadScroll->value();
              const QPointF margin(right ? region.threads().width() - 2 : 1, threadList->y() + 60);
              result &=
                  expect(!region.threads().childAt(margin.toPoint()), "wheel fixture targets the actual bare left/right panel margin");
              static_cast<void>(sendAt(&region.threads(), Qt::ScrollBegin, {}, {}, Qt::NoButton, Qt::NoModifier, false, margin));
              static_cast<void>(
                  sendAt(&region.threads(), Qt::ScrollUpdate, {}, QPoint(0, direction * 15), Qt::NoButton, Qt::NoModifier, false, margin));
              static_cast<void>(sendAt(projectBody->viewport(), Qt::ScrollMomentum, {}, QPoint(0, direction * 15)));
              static_cast<void>(sendAt(conversation.viewport(), Qt::ScrollEnd, {}));
              result &= expect((threadScroll->value() - panelBefore) * direction < 0 &&
                                   (!projectBody || projectBody->verticalScrollBar()->value() == projectBefore) &&
                                   outer->value() == conversationBeforeProjects,
                               "both margins scroll only the threads panel and retain ownership when the pointer enters a project");
              threadScroll->setValue(40);
              projectBody = bodyAtTop();
              projectScroll = projectBody->verticalScrollBar();
              const int beforeNotch = threadScroll->value();
              static_cast<void>(
                  sendAt(&region.threads(), Qt::NoScrollPhase, {}, QPoint(0, direction * 15), Qt::NoButton, Qt::NoModifier, false, margin));
              result &= expect(threadScroll->value() != beforeNotch &&
                                   (!projectBody || projectBody->verticalScrollBar()->value() == projectBefore) &&
                                   outer->value() == conversationBeforeProjects,
                               "a discrete wheel notch over either margin scrolls the threads panel");
          }
      }
      const int beforeControls = threadScroll->value();
      const QPointF controlsMargin(1, threadList->y() - 2);
      QWheelEvent controlsWheel(controlsMargin,
                                region.threads().mapToGlobal(controlsMargin),
                                {},
                                QPoint(0, 120),
                                Qt::NoButton,
                                Qt::NoModifier,
                                Qt::NoScrollPhase,
                                false);
      router.topLevelConsumed = false;
      QApplication::sendEvent(&region.threads(), &controlsWheel);
      result &= expect(!router.topLevelConsumed && threadScroll->value() == beforeControls && outer->value() == conversationBeforeProjects,
                       "the margin route stops above the list, leaving its controls outside the scroll band");
      for (const int direction : {-1, 1}) {
          threadScroll->setValue(40);
          projectBody = bodyAtTop();
          auto* projectScroll = projectBody->verticalScrollBar();
          const int panelBefore = threadScroll->value();
          const int boundary = direction < 0 ? projectScroll->maximum() : projectScroll->minimum();
          projectScroll->setValue(boundary + direction);
          static_cast<void>(sendAt(projectBody->viewport(), Qt::ScrollBegin, {}));
          static_cast<void>(sendAt(projectBody->viewport(), Qt::ScrollUpdate, {}, QPoint(0, direction * 120)));
          static_cast<void>(sendAt(projectBody->viewport(), Qt::ScrollUpdate, {}, QPoint(0, direction * 120)));
          static_cast<void>(sendAt(projectBody->viewport(), Qt::ScrollMomentum, QPoint(0, direction * 9)));
          result &= expect(projectScroll->value() == boundary && threadScroll->value() == panelBefore,
                           "a project retains its gesture and momentum after reaching either boundary");
          static_cast<void>(sendAt(projectBody->viewport(), Qt::ScrollEnd, {}));
          static_cast<void>(sendAt(projectBody->viewport(), Qt::ScrollBegin, {}));
          // Ownership comes from the gesture origin, even if the pointer moves
          // before the first directional update.
          static_cast<void>(sendAt(conversation.viewport(), Qt::ScrollUpdate, {}, QPoint(0, direction * 120)));
          const int panelAfterHandoff = threadScroll->value();
          static_cast<void>(sendAt(conversation.viewport(), Qt::ScrollMomentum, QPoint(0, direction * 9)));
          static_cast<void>(sendAt(conversation.viewport(), Qt::ScrollEnd, {}));
          result &= expect(panelAfterHandoff != panelBefore && (!projectBody || projectBody->verticalScrollBar()->value() == boundary) &&
                               outer->value() == conversationBeforeProjects,
                           "a new gesture at a project boundary belongs to the threads panel, including momentum");
      }
      threadScroll->setValue(40);
      projectBody = bodyAtTop();
      auto* projectScroll = projectBody->verticalScrollBar();
      const int panelBefore = threadScroll->value();
      projectScroll->setValue(projectScroll->maximum() - 1);
      static_cast<void>(sendAt(projectBody->viewport(), Qt::ScrollUpdate, {}, QPoint(0, -120)));
      static_cast<void>(sendAt(projectBody->viewport(), Qt::ScrollMomentum, QPoint(0, -9)));
      static_cast<void>(sendAt(projectBody->viewport(), Qt::ScrollEnd, {}));
      result &= expect(projectScroll->value() == projectScroll->maximum() && threadScroll->value() == panelBefore,
                       "a gesture without ScrollBegin still keeps its project owner");
      projectScroll->setValue(projectScroll->maximum() - 1);
      static_cast<void>(sendAt(projectBody->viewport(), Qt::NoScrollPhase, {}, QPoint(0, -120)));
      result &= expect(threadScroll->value() == panelBefore, "a discrete wheel notch is consumed by the project when it can scroll");
      static_cast<void>(sendAt(projectBody->viewport(), Qt::NoScrollPhase, {}, QPoint(0, -120)));
      result &= expect(threadScroll->value() != panelBefore && outer->value() == conversationBeforeProjects,
                       "the next discrete wheel notch at the boundary scrolls only the threads panel");
  }

  if (measurePerformance) {
    // Quantify the central route on the same native viewport against direct
    // Qt delivery. Event construction and filter installation are outside the
    // sample; both paths execute the same ConversationView wheel handler.
    conversation.viewport()->removeEventFilter(&outerProbe);
    constexpr int RoutingSamples = 128;
    std::vector<qint64> directMicros;
    std::vector<qint64> routedMicros;
    directMicros.reserve(RoutingSamples);
    routedMicros.reserve(RoutingSamples);
    bool performanceMovement = true;
    outer->setValue(outer->maximum() / 2);
    for (int sample = 0; sample < RoutingSamples; ++sample) {
      for (int order = 0; order < 2; ++order) {
        const bool routed = (sample + order) % 2 != 0;
        const int delta =
            outer->value() >= outer->maximum() - outer->pageStep() ? 120
            : outer->value() <= outer->minimum() + outer->pageStep()
                ? -120
                : (sample % 2 == 0 ? -120 : 120);
        const QPointF local = wheelPosition(conversation.viewport());
        QWheelEvent wheel(local, conversation.viewport()->mapToGlobal(local),
                          {}, QPoint(0, delta), Qt::NoButton, Qt::NoModifier,
                          Qt::NoScrollPhase, false,
                          Qt::MouseEventSynthesizedByApplication, device);
        wheel.ignore();
        const int before = outer->value();
        router.topLevelConsumed = false;
        if (!routed)
          qApp->removeEventFilter(&router);
        QElapsedTimer timer;
        timer.start();
        static_cast<void>(
            QApplication::sendEvent(conversation.viewport(), &wheel));
        (routed ? routedMicros : directMicros)
            .push_back(timer.nsecsElapsed() / 1000);
        if (!routed)
          qApp->installEventFilter(&router);
        performanceMovement = performanceMovement && wheel.isAccepted() &&
                              outer->value() != before &&
                              (!routed || router.topLevelConsumed);
      }
    }
    std::ranges::sort(directMicros);
    std::ranges::sort(routedMicros);
    const auto percentile = [](const std::vector<qint64> &samples, int value) {
      return samples[(samples.size() * value - 1) / 100];
    };
    const qint64 directP95 = percentile(directMicros, 95);
    const qint64 routedP95 = percentile(routedMicros, 95);
    const qint64 routedMaximum = routedMicros.back();
    std::cerr << "Middle-region wheel route: direct p95=" << directP95
              << " us, routed p95/max=" << routedP95 << '/' << routedMaximum
              << " us\n";
    result &= expect(performanceMovement &&
                         codexui::testing::timingLimit(
                             routedP95 <= 2000 && routedMaximum <= 5000 &&
                             routedP95 <= directP95 * 4 + 500),
                     "the registered central wheel route stays within its "
                     "2/5 ms budget and bounded against native dispatch");
  }
  result &= expect(router.maximumDepth == 2 && !router.overflow,
                   "native redispatch re-enters the application filter once "
                   "without recursive rerouting");
  qApp->removeEventFilter(&router);
  return result;
}

bool tokenDetailsRemainVisible() {
  UiStyle::TokenUsageLabel label;
  QPalette dark = label.palette();
  dark.setColor(QPalette::Window, Qt::black);
  dark.setColor(QPalette::WindowText, Qt::white);
  label.setPalette(dark);
  label.setStyleSheet(UiStyle::applicationStyleSheet());
  label.setUsage("Tokens 100 | In 80 | Out 20", "Total: 100\nInput: 80\nOutput: 20");
  label.resize(300, 30);
  label.move(100, 100);
  label.show();
  QCoreApplication::processEvents();
  QHelpEvent help(QEvent::ToolTip, label.rect().center(), label.mapToGlobal(label.rect().center()));
  QApplication::sendEvent(&label, &help);
  auto* details = label.findChild<QTextEdit*>(QStringLiteral("tokenUsageDetails"));
  bool result = expect(details && details->isVisible(), "token details open on hover");
  if (!details) return false;
  if (qEnvironmentVariableIsSet("CODEXUI_CAPTURE_HEADER"))
    details->grab().save(QStringLiteral("/tmp/codexui-token-tooltip.png"));
  result &= expect(details->palette().color(QPalette::Window) == QColor(UiStyle::panel) &&
                       details->palette().color(QPalette::WindowText) == QColor(UiStyle::primary),
                   "persistent token details use the shared light tooltip colors");
  QCursor::setPos(details->geometry().center());
  QEvent leave(QEvent::Leave);
  QApplication::sendEvent(&label, &leave);
  QElapsedTimer elapsed;
  elapsed.start();
  while (elapsed.elapsed() < 1600) {
    QCoreApplication::processEvents();
    QThread::msleep(10);
  }
  result &= expect(details->isVisible(), "details stay visible beneath the pointer without a timeout");
  QCursor::setPos(label.mapToGlobal(label.rect().center()));
  QApplication::sendEvent(details, &leave);
  result &= expect(details->isVisible(), "moving back to the trigger keeps details open");
  QCursor::setPos(10, 10);
  QApplication::sendEvent(&label, &leave);
  result &= expect(!details->isVisible(), "leaving both surfaces dismisses details");
  QFocusEvent focus(QEvent::FocusIn, Qt::TabFocusReason);
  QApplication::sendEvent(&label, &focus);
  result &= expect(details->isVisible() && label.accessibleName() == "Tokens 100",
                   "keyboard focus opens details with the unchanged token accessibility name");
  label.setUsage("Tokens 200 | In 160 | Out 40", "Total: 200\nInput: 160\nOutput: 40");
  result &= expect(details->isVisible() && details->toPlainText().contains("Total: 200") && label.accessibleName() == "Tokens 200",
                   "visible details and accessibility update with the latest usage");
  QFont enlarged = label.font();
  enlarged.setPointSize(24);
  details->setFont(enlarged);
  const QString extreme =
      QString("Input tokens: 18,446,744,073,709,551,615 cached and 18,446,744,073,709,551,615 uncached\n").repeated(200);
  label.move(label.screen()->availableGeometry().bottomRight() - QPoint(20, 20));
  label.setUsage("Tokens maximum", extreme);
  QApplication::sendEvent(&label, &focus);
  QCoreApplication::processEvents();
  result &= expect(label.screen()->availableGeometry().contains(details->geometry()) && details->toPlainText() == extreme,
                   "enlarged token details remain entirely on screen without losing text");
  result &= expect(details->verticalScrollBar()->maximum() > 0, "long token details expose native scrolling rather than clipping content");
  details->verticalScrollBar()->setValue(details->verticalScrollBar()->maximum());
  QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
  QApplication::sendEvent(&label, &escape);
  result &= expect(!details->isVisible(), "Escape dismisses keyboard-opened details");
  return result;
}

bool checkpointNavigationUsesCardIdentity() {
    using View = ConversationView;
    QFile fixture(QFileInfo(QString::fromUtf8(__FILE__)).absolutePath() + QStringLiteral("/../fixtures/checkpoint-navigation.json"));
    bool result = expect(fixture.open(QIODevice::ReadOnly), "checkpoint differential fixture opens");
    const auto contract = nlohmann::json::parse(fixture.readAll().toStdString());
    ConversationSnapshot snapshot;
    snapshot.threadId = contract.at("threadId");
    std::unordered_map<std::string, std::string> keys;
    for (const auto& turn : contract.at("turns")) {
        TurnSection section;
        section.key = section.turnId = turn.at("id").get<std::string>();
        for (const auto& entry : turn.at("cards")) {
            const std::string id = entry.at("id");
            const bool user = entry.at("kind") == "userMessage";
            auto item = card(user ? CardKind::UserMessage : CardKind::AgentMessage,
                             id,
                             user ? CardPayload(UserMessageData{entry.at("text")})
                                  : CardPayload(AgentMessageData{entry.at("text"), entry.value("phase", "")}));
            if (!user && entry.contains("questionRequest")) {
                auto& message = std::get<AgentMessageData>(item.payload);
                message.questionRequest = entry.at("questionRequest");
                message.answers = entry.at("answers").get<std::vector<std::string>>();
                message.questionStatus = entry.at("questionStatus");
            }
            item.threadId = snapshot.threadId;
            item.turnId = section.turnId;
            item.key = AuthoritativeItemKey{item.threadId, item.turnId, item.itemId};
            keys[item.turnId + "/" + id] = stableKey(item.key);
            if (section.cards.empty() && user) {
                section.rootCardKey = item.key;
            }
            section.cards.push_back(item);
        }
        snapshot.sections.push_back(section);
    }
    MiddleRegionWidget region;
    region.setStyleSheet(UiStyle::applicationStyleSheet());
    region.resize(1100, 720);
    region.show();
    region.showSidebar(false);
    region.showInspector(false);
    auto& view = region.conversation();
    const auto switches = region.findChildren<QToolButton*>("checkpointCategory");
    auto* trigger = region.findChild<QToolButton*>("conversationTurnOutline");
    auto* updates = region.findChild<QToolButton*>("conversationUpdatesToggle");
    auto* list = region.findChild<QTreeWidget*>("conversationTurnList");
    auto* menu = region.findChild<QFrame*>("conversationTurnMenu");
    auto* first = region.findChild<QToolButton*>("conversationFirstTurn");
    auto* latest = region.findChild<QToolButton*>("conversationLatest");
    const auto settleNavigation = [&] {
        QElapsedTimer wait;
        wait.start();
        while (view.structuralStagingActive() && wait.elapsed() < 2000) {
            QCoreApplication::processEvents();
            QThread::msleep(1);
        }
        for (int phase = 0; phase < 4; ++phase) {
            QCoreApplication::processEvents();
        }
    };
    result &= expect(switches.size() == 6 && trigger && updates && list && menu && first && latest &&
                         std::ranges::none_of(switches, &QToolButton::isChecked) &&
                         std::ranges::all_of(switches, &QToolButton::isVisible) && trigger->text() == "All checkpoints",
                     "six visible, unchecked filters default to All checkpoints");
    if (switches.size() == 6 && trigger && updates && list && menu && first && latest) {
        updates->setChecked(true);
        view.beginThreadSelection(snapshot.threadId);
        static_cast<void>(view.reconcileStaged(snapshot));
        settleNavigation();
        const std::array<std::pair<std::string, View::NavigationScope>, 7> scopes{{{"all", View::NavigationScope::All},
                                                                                   {"turns", View::NavigationScope::Turns},
                                                                                   {"updates", View::NavigationScope::Updates},
                                                                                   {"steering", View::NavigationScope::Steering},
                                                                                   {"questions", View::NavigationScope::Questions},
                                                                                   {"answers", View::NavigationScope::Answers},
                                                                                   {"finalAnswers", View::NavigationScope::FinalAnswers}}};
        for (const auto& [name, filter] : scopes) {
            const auto destinations = view.checkpointDestinations(filter);
            const auto& expected = contract.at("expected").at(name);
            result &= expect(destinations.size() == expected.size(), "native checkpoint counts match the shared corpus");
            for (std::size_t index = 0; index < std::min(destinations.size(), expected.size()); ++index) {
                result &= expect(destinations[index].key == keys.at(expected[index].get<std::string>()) && destinations[index].turn > 0 &&
                                     !destinations[index].action.isEmpty(),
                                 "native ordered checkpoint identities and context match the shared corpus");
                result &= expect(
                    destinations[index].action.toStdString() ==
                        (name == "turns" ? "Opening" : contract.at("actions").at(expected[index].get<std::string>()).get<std::string>()),
                    "checkpoint actions distinguish opening, update, steering, question, answer, and final answer");
            }
            for (const auto& query : contract.at("queries")) {
                if (query.at("scope") == name) {
                    view.navigateToCheckpoint(keys.at(query.at("anchor").get<std::string>()));
                    settleNavigation();
                    view.verticalScrollBar()->setValue(view.verticalScrollBar()->value() - query.at("offset").get<int>());
                    settleNavigation();
                    const auto target = view.navigationTarget(query.at("direction").get<int>(), filter);
                    result &=
                        expect(target == (query.at("target").is_null() ? std::string{} : keys.at(query.at("target").get<std::string>())),
                               "native directional checkpoint jumps match shared card/offset queries");
                }
            }
        }
        view.navigateToCheckpoint(keys.at("one/opening"));
        settleNavigation();
        ConversationCard* root = nullptr;
        for (auto* widget : view.findChildren<ConversationCard*>()) {
            if (stableKey(widget->data().key) == keys.at("one/opening")) {
                root = widget;
            }
        }
        if (root) {
            root->foldRequested(true);
        }
        settleNavigation();
        view.navigateToCheckpoint(keys.at("one/steer"));
        settleNavigation();
        result &= expect(view.currentIndex() == view.conversationModel()->indexForStableKey(keys.at("one/steer")) &&
                             view.visualRect(view.currentIndex()).height() > 0 && view.mode() == View::Mode::Paused,
                         "jumping into a collapsed turn expands its existing parent and pauses following");
        const int top = view.visualRect(view.currentIndex()).top();
        updates->setChecked(false);
        trigger->click();
        settleNavigation();
        for (const auto& [name, filter] : scopes) {
            const auto destinations = view.checkpointDestinations(filter);
            const auto& expected = contract.at("hiddenUpdates").at(name);
            result &= expect(destinations.size() == expected.size(), "hidden-update checkpoint counts match the shared corpus");
            for (std::size_t index = 0; index < std::min(destinations.size(), expected.size()); ++index) {
                result &= expect(destinations[index].key == keys.at(expected[index].get<std::string>()),
                                 "hidden updates preserve the same visible turn fallback in both frontends");
            }
        }
        auto* reveal = region.findChild<QPushButton*>("conversationRevealUpdates");
        result &= expect(view.checkpointDestinations(View::NavigationScope::Updates).empty() && reveal && reveal->isVisible(),
                         "hidden updates require an explicit reveal action");
        if (reveal) {
            reveal->click();
        }
        settleNavigation();
        result &= expect(updates->isChecked() && !view.checkpointDestinations(View::NavigationScope::Updates).empty(),
                         "reveal reuses the existing presentation toggle");
        const std::array<QString, 6> labels{
            "Turn openings", "Codex updates", "Your steering", "Questions & answers", "Answers", "Final answers"};
        menu->close();
        region.activateWindow();
        settleNavigation();
        const int triggerWidth = trigger->width();
        const bool firstAvailable = first->isEnabled();
        const bool latestAvailable = latest->isEnabled();
        const auto visibleCards = view.conversationModel()->rowCount();
        const auto reading = view.navigationTarget();
        const auto select = [&](int mask) {
            menu->close();
            for (auto* button : switches) {
                if (button->isChecked()) {
                    button->click();
                }
            }
            QStringList active;
            for (int index = 0; index < switches.size(); ++index) {
                auto* button = switches[index];
                result &= expect(button->accessibleName() == labels[index], "category names match their positions");
                if (mask & (1 << index)) {
                    button->click();
                    active.append(labels[index]);
                }
            }
            const auto scope = View::NavigationScopes::fromInt(mask);
            const auto expectedLabel = active.isEmpty() || active.size() == 6 ? QStringLiteral("All checkpoints")
                                       : active.size() == 1                   ? active.front().replace('&', "&&")
                                                                              : QStringLiteral("%1 categories").arg(active.size());
            result &= expect(trigger->text() == expectedLabel && trigger->width() == triggerWidth && !menu->isVisible() &&
                                 trigger->fontMetrics().horizontalAdvance(QString(expectedLabel).replace("&&", "&")) < triggerWidth,
                             "one fixed-width label identifies every selection without opening the outline");
            for (int index = 0; index < switches.size(); ++index) {
                result &= expect(switches[index]->isChecked() == (mask != 63 && bool(mask & (1 << index))),
                                 "selecting all six returns to the unchecked state");
            }
            result &= expect(
                region.findChild<QToolButton*>("conversationPreviousTurn")->isEnabled() == !view.navigationTarget(-1, scope).empty() &&
                    region.findChild<QToolButton*>("conversationNextTurn")->isEnabled() == !view.navigationTarget(1, scope).empty() &&
                    first->isEnabled() == firstAvailable && latest->isEnabled() == latestAvailable &&
                    view.conversationModel()->rowCount() == visibleCards && view.navigationTarget() == reading && updates->isChecked(),
                "filters change adjacent targets without changing visible cards, position or presentation");
            trigger->click();
            settleNavigation();
        };
        auto* keyboardSwitch = switches.front();
        keyboardSwitch->setFocus();
        for (bool enabled : {true, false}) {
            for (auto type : {QEvent::KeyPress, QEvent::KeyRelease}) {
                QKeyEvent space(type, Qt::Key_Space, Qt::NoModifier);
                QApplication::sendEvent(keyboardSwitch, &space);
            }
            result &= expect(keyboardSwitch->hasFocus() && keyboardSwitch->isChecked() == enabled && !list->isVisible(),
                             "Space toggles the focused category without opening the outline or moving focus");
        }
        for (int mask = 0; mask < 64; ++mask) {
            select(mask);
            QStringList expected;
            for (const auto& id : contract.at("expected").at("all")) {
                bool included = mask == 0;
                for (std::size_t index = 0; index < labels.size(); ++index) {
                    const auto& ids = contract.at("expected").at(scopes[index + 1].first);
                    included |= (mask & (1 << index)) && std::find(ids.begin(), ids.end(), id) != ids.end();
                }
                if (included) {
                    expected.append(QString::fromStdString(keys.at(id.get<std::string>())));
                }
            }
            QStringList actual;
            for (int index = 0; index < list->topLevelItemCount(); ++index) {
                actual.append(list->topLevelItem(index)->data(0, Qt::UserRole).toString());
            }
            result &= expect(list->isVisible() && actual == expected, "each combination shows the ordered union in the open outline");
        }
        select(1 << 2);
        result &= expect(trigger->text() == "Your steering" && list->topLevelItemCount() == 2,
                         "the bounded outline opens with the selected scope");
        select(1 << 3);
        result &= expect(trigger->text() == "Questions && answers" && list->topLevelItemCount() == 2 &&
                             list->topLevelItem(0)->text(2).contains("Which implementation should I use?") &&
                             list->topLevelItem(1)->text(2).contains("Which edge cases need checking?"),
                         "pending and answered questions have identifiable entries in the same outline");
        result &= expect(list->columnCount() == 3 && list->topLevelItemCount() == 2 && list->topLevelItem(0)->text(0) == "01 |",
                         "the question outline has three columns and numbers its first entry");
        result &= expect(list->topLevelItemCount() == 2 && list->topLevelItem(0)->text(1) == "Question" &&
                             list->topLevelItem(1)->text(1) == "Question",
                         "pending and answered question entries both retain the Question label");
        result &= expect(list->columnWidth(2) >= list->viewport()->width() / 2,
                         "message previews occupy at least half the popup width");
        select(63);
        for (int row = 0; row < list->topLevelItemCount(); ++row) {
            const auto* item = list->topLevelItem(row);
            result &= expect(item->font(0).bold() == (item->text(1) == "Opening") && item->font(1).bold() && !item->font(2).bold() &&
                                 list->columnWidth(1) >= QFontMetrics(item->font(1)).horizontalAdvance(item->text(1)) &&
                                 item->toolTip(2).startsWith(item->text(0) + " " + item->text(1) + " ") &&
                                 (item->textAlignment(2) & Qt::AlignRight) == 0,
                             "bold status labels fit their column while descriptions retain left alignment and matching tooltips");
        }
        if (!qEnvironmentVariableIsEmpty("CODEXUI_TEST_EVIDENCE_DIR")) {
            menu->grab().save(qEnvironmentVariable("CODEXUI_TEST_EVIDENCE_DIR") + "/native-checkpoint-columns.png");
        }
        menu->close();
        auto streamed = snapshot.sections[0].cards[1];
        streamed.itemId = "later-update";
        streamed.key = AuthoritativeItemKey{streamed.threadId, streamed.turnId, streamed.itemId};
        snapshot.sections[0].cards.push_back(streamed);
        static_cast<void>(view.reconcileStaged(snapshot));
        settleNavigation();
        result &= expect(view.mode() == View::Mode::Paused &&
                             std::abs(view.visualRect(view.conversationModel()->indexForStableKey(keys.at("one/steer"))).top() - top) <= 1,
                         "streaming preserves the chosen checkpoint's reading anchor");
        snapshot.sections = {*std::ranges::find(snapshot.sections, std::string("auto"), &TurnSection::turnId)};
        snapshot.sections.front().cards.resize(1);
        updates->setChecked(false);
        static_cast<void>(view.reconcileStaged(snapshot));
        settleNavigation();
        result &= expect(trigger->isEnabled(), "a thread containing only hidden updates still permits opening navigation");
        trigger->click();
        settleNavigation();
        result &= expect(reveal && reveal->isVisible() && list->topLevelItemCount() == 0,
                         "empty hidden-only history retains the explicit reveal action");
        menu->close();
        snapshot.sections.clear();
        for (int number = 1; number <= 1200; ++number) {
            TurnSection section;
            section.key = section.turnId = "numbered-" + std::to_string(number);
            auto prompt = card(CardKind::UserMessage, "opening", UserMessageData{"Numbered turn description"});
            prompt.threadId = snapshot.threadId;
            prompt.turnId = section.turnId;
            prompt.key = AuthoritativeItemKey{prompt.threadId, prompt.turnId, prompt.itemId};
            section.rootCardKey = prompt.key;
            section.cards.push_back(std::move(prompt));
            snapshot.sections.push_back(std::move(section));
        }
        auto answer = card(CardKind::AgentMessage, "final", AgentMessageData{"Last final answer", "final_answer"});
        answer.threadId = snapshot.threadId;
        answer.turnId = snapshot.sections.back().turnId;
        answer.key = AuthoritativeItemKey{answer.threadId, answer.turnId, answer.itemId};
        snapshot.sections.back().cards.push_back(std::move(answer));
        static_cast<void>(view.reconcileStaged(snapshot));
        settleNavigation();
        trigger->click();
        settleNavigation();
        for (const auto& [row, expected] : std::array{std::pair{0, "01 |"}, std::pair{22, "23 |"}, std::pair{99, "100 |"}}) {
            const auto* item = list->topLevelItem(row);
            result &= expect(item && item->text(0) == expected && item->text(1) == "Opening" && item->font(1).bold() &&
                                 item->text(2) == "Numbered turn description",
                             "native checkpoint rows pad single digits while preserving larger turn numbers and descriptions");
        }
        const auto* last = list->topLevelItem(list->topLevelItemCount() - 1);
        result &= expect(list->topLevelItemCount() == 1201 && last->text(0) == "1200 |" && last->text(1) == "Final answer" &&
                             list->columnWidth(1) >= QFontMetrics(last->font(1)).horizontalAdvance(last->text(1)),
                         "a final-answer label beyond Qt's default measurement sample still fits its status column");
        menu->close();
    }
    return result;
}

bool turnNavigationUsesTheExistingHeader() {
    MiddleRegionWidget region;
    region.setStyleSheet(UiStyle::applicationStyleSheet());
    region.resize(820, 700);
    region.show();
    region.showSidebar(false);
    region.showInspector(false);
    auto* first = region.findChild<QToolButton*>(QStringLiteral("conversationFirstTurn"));
    auto* previous = region.findChild<QToolButton*>(QStringLiteral("conversationPreviousTurn"));
    auto* outline = region.findChild<QToolButton*>(QStringLiteral("conversationTurnOutline"));
    auto* next = region.findChild<QToolButton*>(QStringLiteral("conversationNextTurn"));
    auto* latest = region.findChild<QToolButton*>(QStringLiteral("conversationLatest"));
    auto* presentation = region.findChild<QToolButton*>(QStringLiteral("conversationReasoningToggle"));
    auto* title = region.findChild<QLabel*>(QStringLiteral("conversationTitle"));
    auto* workspace = region.findChild<QAbstractButton*>(QStringLiteral("conversationWorkspace"));
    auto* copy = region.findChild<QToolButton*>(QStringLiteral("copyThreadWorkspace"));
    auto* state = region.findChild<QLabel*>(QStringLiteral("conversationState"));
    bool result = expect(first && previous && outline && next && latest && presentation && title && workspace && copy && state,
                         "the established conversation header owns the navigation controls");
    if (first && latest) {
        result &= expect(first->isVisible() && !first->isEnabled() && latest->isVisible() && !latest->isEnabled(),
                         "empty navigation keeps both endpoint controls visible and disabled");
    }
    const auto switches = region.findChildren<QToolButton*>("checkpointCategory");
    result &= expect(switches.size() == 6 && outline && outline->text() == "All checkpoints", "All checkpoints is the default");
    for (auto* button : switches) {
        if (button->accessibleName() == "Turn openings") {
            button->click();
        }
    }
    ConversationSnapshot snapshot;
    snapshot.threadId = "header-navigation";
    snapshot.hasMore = true;
    for (int index = 0; index < 3; ++index) {
        const std::string id = "turn-" + std::to_string(index);
        TurnSection section;
        section.key = section.turnId = id;
        auto prompt = card(CardKind::UserMessage, "prompt-" + id, UserMessageData{"Prompt & " + id});
        prompt.threadId = snapshot.threadId;
        prompt.turnId = id;
        prompt.key = AuthoritativeItemKey{snapshot.threadId, id, prompt.itemId};
        section.rootCardKey = prompt.key;
        section.cards.push_back(prompt);
        auto answer = card(CardKind::AgentMessage,
                           "answer-" + id,
                           AgentMessageData{QString("A long answer\n\n").repeated(25).toStdString(), "final_answer"});
        answer.threadId = snapshot.threadId;
        answer.turnId = id;
        answer.key = AuthoritativeItemKey{snapshot.threadId, id, answer.itemId};
        section.cards.push_back(answer);
        snapshot.sections.push_back(section);
    }
    CommandExecutionData output;
    output.command = "echo navigation";
    output.output = QString("Command output\n").repeated(100).toStdString();
    auto command = card(CardKind::CommandExecution, "command", output);
    command.threadId = snapshot.threadId;
    command.turnId = snapshot.sections.back().turnId;
    command.key = AuthoritativeItemKey{snapshot.threadId, command.turnId, command.itemId};
    snapshot.sections.back().cards.push_back(command);
    auto* commandFolding = region.findChild<QToolButton*>(QStringLiteral("conversationCommandFoldingToggle"));
    if (commandFolding) {
        commandFolding->setChecked(true);
    }
    region.setThreadHeading(QStringLiteral("History navigation fixture"), {}, {}, QStringLiteral("completed"));
    region.setThreadWorkspace(QStringLiteral("/workspace"), QStringLiteral("Test fixture"), {});
    region.conversation().beginThreadSelection(snapshot.threadId);
    static_cast<void>(region.conversation().reconcileStaged(snapshot));
    QElapsedTimer loading;
    loading.start();
    while (region.conversation().structuralStagingActive() && loading.elapsed() < 2000) {
        QCoreApplication::processEvents();
        QThread::msleep(1);
    }
    QCoreApplication::processEvents();
    result &= expect(outline && outline->isEnabled(), "navigation enables after staged history commits");
    if (switches.size() == 6 && first && previous && outline && next && latest && presentation && title && workspace && copy && state) {
        const QRect header = presentation->geometry();
        region.conversation().navigateToCheckpoint(stableKey(snapshot.sections.front().cards.front().key));
        QCoreApplication::processEvents();
        result &= expect(first->isVisible() && first->isEnabled(),
                         "First stays available at the oldest loaded prompt while earlier history exists");
        region.conversation().followLatest();
        QCoreApplication::processEvents();
        result &= expect(latest->isVisible() && !latest->isEnabled(), "Latest stays visible and disabled while following");
        previous->click();
        QCoreApplication::processEvents();
        result &= expect(region.conversation().mode() == ConversationView::Mode::Paused && latest->isVisible() && latest->isEnabled(),
                         "the actual Previous control pauses following and enables Latest");
        result &= expect(presentation->geometry() == header, "Latest retains its slot and never shifts presentation controls");
        const auto bounds = [&region](QWidget* widget) {
            return QRect(widget->mapTo(&region, QPoint()), widget->size());
        };
        result &= expect(bounds(state).left() > bounds(title).right() && bounds(state).right() < bounds(previous).left(),
                         "a short title and its status precede checkpoint navigation");
        const QFont originalTitleFont = title->font();
        title->setStyleSheet(QStringLiteral("font-size:%1pt;").arg(originalTitleFont.pointSizeF() + 3));
        region.setThreadHeading(QStringLiteral("Renamed thread"), {}, {}, QStringLiteral("waiting"));
        QCoreApplication::processEvents();
        result &= expect(title->text() == QStringLiteral("Renamed thread") && state->text() == QStringLiteral("waiting") &&
                             title->font().pointSizeF() > originalTitleFont.pointSizeF() && bounds(state).right() < bounds(previous).left(),
                         "renames and font changes keep the short title and adjacent status visible");
        title->setStyleSheet({});
        QCoreApplication::processEvents();
        result &= expect(title->text() == QStringLiteral("Renamed thread"),
                         "restoring the font keeps the complete title despite fractional glyph advances");
        const int minimumWidth = region.minimumSizeHint().width();
        const QString longTitle = QStringLiteral("A long thread title ").repeated(12);
        const QString longPath = QStringLiteral("/remote/project/") + QStringLiteral("long-directory/").repeated(30);
        bool workspaceOpened = false;
        region.setThreadHeading(longTitle, {"Tokens 87.4M | In 86.9M | Out 408.5k", "Full usage"}, "Last activity: 15:30:49", "completed");
        region.setThreadWorkspace(longPath, {}, [&workspaceOpened] {
            workspaceOpened = true;
        });
        for (int width : {1100, 820, 460, 340, 600}) {
            region.resize(width, 700);
            QCoreApplication::processEvents();
            if (title->text().isEmpty() || region.minimumSizeHint().width() != minimumWidth) {
                std::cerr << "checkpoint header width=" << region.width() << " titleWidth=" << title->width()
                          << " minimum=" << region.minimumSizeHint().width() << " baseline=" << minimumWidth
                          << " title=" << title->text().toStdString() << '\n';
            }
            const auto filters = bounds(switches.front()).united(bounds(switches.back()));
            int right = -1;
            for (auto* button : switches) {
                result &=
                    expect(button->isVisible() && bounds(button).left() > right && bounds(button).top() == filters.top() &&
                               bounds(button).size() == bounds(presentation).size() && button->iconSize() == presentation->iconSize() &&
                               (right < 0 || bounds(button).left() == right + 1) && !button->toolTip().isEmpty(),
                           "six full-size category switches remain visible and ordered");
                right = bounds(button).right();
            }
            const bool wrapped = filters.top() > bounds(presentation).bottom();
            result &= expect(filters.left() >= bounds(title).left() && filters.right() + 9 == bounds(presentation).left() &&
                                 filters.bottom() < bounds(title).top() && wrapped == (width <= 460) &&
                                 (wrapped || filters.top() == bounds(presentation).top()),
                             "filters sit before visibility controls and wrap together inside the Conversation heading");
            right = -1;
            for (auto* button : {previous, outline, next, first, latest, copy}) {
                result &= expect(std::abs(bounds(button).center().y() - bounds(previous).center().y()) <= 1 &&
                                     !button->accessibleName().isEmpty() && bounds(button).left() > right &&
                                     bounds(button).right() < region.width(),
                                 "checkpoint and endpoint controls stay aligned with the rightmost Copy");
                right = bounds(button).right();
            }
            result &= expect(region.minimumSizeHint().width() == minimumWidth && region.width() == std::max(width, minimumWidth) &&
                                 bounds(state).left() > bounds(title).right() && bounds(state).right() < bounds(previous).left() &&
                                 bounds(first).left() - bounds(next).right() > bounds(next).left() - bounds(outline).right() &&
                                 bounds(first).left() - bounds(next).right() == bounds(copy).left() - bounds(latest).right() &&
                                 std::abs(bounds(state).center().y() - bounds(title).center().y()) <= 1 && title->width() > 0 &&
                                 !title->text().isEmpty() && bounds(workspace).left() == bounds(title).left() &&
                                 std::abs(bounds(previous).center().y() - bounds(title).center().y()) <= 1 &&
                                 bounds(workspace).top() > bounds(previous).bottom() &&
                                 bounds(copy).right() == region.width() - bounds(title).left() - 1 && title->toolTip() == longTitle &&
                                 workspace->toolTip().startsWith(longPath) && workspace->isEnabled(),
                             "long title and path fit with status beside the title and a gap between turn and thread navigation");
            if (!qEnvironmentVariable("CODEXUI_TEST_EVIDENCE_DIR").isEmpty()) {
                region.grab().save(qEnvironmentVariable("CODEXUI_TEST_EVIDENCE_DIR") +
                                   QStringLiteral("/native-thread-header-%1.png").arg(width));
            }
        }
        workspace->click();
        copy->click();
        result &= expect(workspaceOpened && QApplication::clipboard()->text() == longPath,
                         "the relocated workspace action and Copy keep their full semantic path");
        region.setThreadHeading(QStringLiteral("History navigation fixture"), {}, {}, QStringLiteral("completed"));
        region.setThreadWorkspace(QStringLiteral("/workspace"), QStringLiteral("Test fixture"), {});
        auto* menu = region.findChild<QFrame*>(QStringLiteral("conversationTurnMenu"));
        outline->click();
        QCoreApplication::processEvents();
        auto* list = menu->findChild<QTreeWidget*>(QStringLiteral("conversationTurnList"));
        result &= expect(menu->isVisible() && list && list->topLevelItemCount() == 3 &&
                             menu->findChild<QLabel*>(QStringLiteral("conversationTurnCount"))->text() == "3 loaded" &&
                             menu->findChild<QPushButton*>(QStringLiteral("conversationTurnLoadEarlier"))->isVisible(),
                         "the native outline exposes loaded-only counts and earlier loading above prompts");
        if (list) {
            result &= expect(list->topLevelItem(2)->text(2) == "Prompt & turn-2" &&
                                 list->topLevelItem(2)->toolTip(2).endsWith(list->topLevelItem(2)->text(2)),
                             "list prompts preserve literal ampersands");
            list->setCurrentItem(list->topLevelItem(2));
            const auto point = list->visualItemRect(list->currentItem()).center();
            for (const auto type : {QEvent::MouseButtonPress, QEvent::MouseButtonRelease}) {
                QMouseEvent click(type,
                                  point,
                                  list->viewport()->mapToGlobal(point),
                                  Qt::LeftButton,
                                  type == QEvent::MouseButtonPress ? Qt::LeftButton : Qt::NoButton,
                                  Qt::NoModifier);
                QApplication::sendEvent(list->viewport(), &click);
            }
        }
        QCoreApplication::processEvents();
        result &=
            expect(!menu->isVisible() && region.conversation().navigationTarget() == stableKey(snapshot.sections.back().cards.front().key),
                   "a single outline click reaches its stable prompt destination and dismisses the popup");
        latest->click();
        QCoreApplication::processEvents();
        result &= expect(region.conversation().mode() == ConversationView::Mode::Following && latest->isVisible() && !latest->isEnabled(),
                         "the Latest control restores following independently of the checkpoint selection");
        auto* commandOutput = region.conversation().findChild<CommandOutputView*>(QStringLiteral("commandOutputView"));
        result &= expect(commandOutput && commandOutput->verticalScrollBar()->maximum() > 0,
                         "the actual header fixture includes scrollable command output");
        if (commandOutput) {
            commandOutput->verticalScrollBar()->triggerAction(QAbstractSlider::SliderSingleStepSub);
            QCoreApplication::processEvents();
            result &= expect(region.conversation().mode() == ConversationView::Mode::Paused && latest->isVisible() && latest->isEnabled(),
                             "command-owned follow pauses immediately update the same Latest control");
            latest->click();
        }
        for (int index = 3; index < 100; ++index) {
            auto section = snapshot.sections.front();
            section.key = section.turnId = "turn-" + std::to_string(index);
            section.cards.resize(1);
            auto& prompt = section.cards.front();
            prompt.turnId = section.turnId;
            prompt.key = AuthoritativeItemKey{snapshot.threadId, section.turnId, "opening"};
            prompt.payload = UserMessageData{"Prompt " + section.turnId};
            section.rootCardKey = prompt.key;
            snapshot.sections.push_back(section);
        }
        snapshot.hasMore = false;
        static_cast<void>(region.conversation().reconcile(snapshot));
        region.conversation().navigateToCheckpoint(stableKey(snapshot.sections[50].cards.front().key));
        QCoreApplication::processEvents();
        const auto available = outline->screen()->availableGeometry();
        class PopupScrollRouter final : public QObject {
        public:
            explicit PopupScrollRouter(MiddleRegionWidget& region)
                : region_(region) {
            }

        protected:
            bool eventFilter(QObject* target, QEvent* event) override {
                return region_.routeScrollEvent(target, event);
            }

        private:
            MiddleRegionWidget& region_;
        } router(region);
        qApp->installEventFilter(&router);
        const auto originalPosition = region.pos();
        for (const auto point : {available.topLeft(), available.bottomRight()}) {
            region.move(point - outline->mapTo(&region, QPoint()));
            outline->click();
            QCoreApplication::processEvents();
            result &= expect(available.contains(menu->geometry()) && menu->height() <= available.height() * 3 / 5,
                             "a hundred-turn popup stays within the work area and its sixty-percent height cap at screen edges");
            if (list) {
                result &= expect(list->topLevelItemCount() == 100 && list->verticalScrollBar()->maximum() > 0 && list->hasFocus(),
                                 "the bounded native list owns a scrollbar and keyboard focus");
                const auto reading = region.conversation().navigationTarget();
                const auto readingIndex = region.conversation().conversationModel()->indexForStableKey(reading);
                const int readingPixel = region.conversation().visualRect(readingIndex).top();
                list->verticalScrollBar()->setValue(list->verticalScrollBar()->maximum());
                const auto local = list->viewport()->rect().center();
                for (int step = 0; step < 100; ++step) {
                    QWheelEvent wheel(local,
                                      list->viewport()->mapToGlobal(local),
                                      {},
                                      QPoint(0, 120),
                                      Qt::NoButton,
                                      Qt::NoModifier,
                                      Qt::NoScrollPhase,
                                      false);
                    QApplication::sendEvent(list->viewport(), &wheel);
                }
                QCoreApplication::processEvents();
                result &= expect(list->verticalScrollBar()->value() == 0 &&
                                     list->viewport()->rect().contains(list->visualItemRect(list->topLevelItem(0))) &&
                                     region.conversation().navigationTarget() == reading &&
                                     std::abs(region.conversation().visualRect(readingIndex).top() - readingPixel) <= 1,
                                 "wheel scrolling reaches the very first prompt without moving the conversation");
                QKeyEvent end(QEvent::KeyPress, Qt::Key_End, Qt::NoModifier);
                QApplication::sendEvent(list, &end);
                QKeyEvent home(QEvent::KeyPress, Qt::Key_Home, Qt::NoModifier);
                QApplication::sendEvent(list, &home);
                result &=
                    expect(list->indexOfTopLevelItem(list->currentItem()) == 0 && list->visualItemRect(list->topLevelItem(0)).top() >= 0,
                           "Home returns to the first selectable prompt after End");
                QKeyEvent enter(QEvent::KeyPress, point == available.topLeft() ? Qt::Key_Return : Qt::Key_Enter, Qt::NoModifier);
                QApplication::sendEvent(list, &enter);
                QCoreApplication::processEvents();
                result &= expect(!menu->isVisible() &&
                                     region.conversation().navigationTarget() == stableKey(snapshot.sections.front().cards.front().key),
                                 "Enter activates the first prompt through the focused bounded list");
            }
            menu->close();
            outline->click();
            QCoreApplication::processEvents();
            QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
            QApplication::sendEvent(list, &escape);
            QCoreApplication::processEvents();
            result &= expect(!menu->isVisible(), "Escape dismisses the focused outline without activating a prompt");
        }
        qApp->removeEventFilter(&router);
        region.move(originalPosition);
        latest->click();
        QCoreApplication::processEvents();
        const QRect previousAtBottom = previous->geometry();
        result &= expect(first->isVisible() && first->isEnabled(), "First enables away from the actual beginning");
        first->click();
        QCoreApplication::processEvents();
        result &= expect(region.conversation().navigationTarget() == stableKey(snapshot.sections.front().cards.front().key) &&
                             latest->isVisible() && latest->isEnabled() && first->isVisible() && !first->isEnabled() &&
                             previous->geometry() == previousAtBottom,
                         "First disables at the actual beginning and keeps both endpoint controls in place");
        region.conversation().verticalScrollBar()->setValue(80);
        QCoreApplication::processEvents();
        result &= expect(first->isVisible() && first->isEnabled(), "manual scrolling away from the beginning enables First");
        region.conversation().verticalScrollBar()->setValue(0);
        QCoreApplication::processEvents();
        result &= expect(first->isVisible() && !first->isEnabled(), "manual scrolling to the beginning disables First");
        region.conversation().setProviderHasMore(snapshot.threadId, true);
        region.conversation().setHistoryRequestPending(snapshot.threadId, true);
        QCoreApplication::processEvents();
        result &= expect(first->isVisible() && !first->isEnabled(), "First remains visible but disabled while earlier history is pending");
        region.conversation().setProviderHasMore(snapshot.threadId, false);
        QCoreApplication::processEvents();
        result &= expect(first->isVisible() && !first->isEnabled(), "First remains visible until final-page item hydration finishes");
        region.conversation().setHistoryRequestPending(snapshot.threadId, false);
        region.resize(1536, 850);
        region.showSidebar(true);
        region.showInspector(true);
        QCoreApplication::processEvents();
        for (const int width : {834, 460, 834}) {
            auto* splitter = region.splitterWidget();
            splitter->setSizes({282, width, splitter->width() - 2 * splitter->handleWidth() - 282 - width});
            QCoreApplication::processEvents();
            const auto filters = bounds(switches.front()).united(bounds(switches.back()));
            result &=
                expect(region.width() == 1536 &&
                           (width == 460 ? filters.top() > bounds(presentation).bottom() : filters.top() == bounds(presentation).top()) &&
                           filters.bottom() < bounds(previous).top() && filters.right() < bounds(presentation).left() &&
                           std::abs(bounds(previous).center().y() - bounds(title).center().y()) <= 1 && switches.front()->isChecked() &&
                           outline->text() == "Turn openings",
                       "changing the splitter alone wraps and reunites the groups without resetting the filter");
        }
        if (!qEnvironmentVariable("CODEXUI_TEST_EVIDENCE_DIR").isEmpty()) {
            region.resize(1400, 850);
            region.conversation().navigateToCheckpoint(stableKey(snapshot.sections.front().cards.front().key));
            QCoreApplication::processEvents();
            region.grab().save(qEnvironmentVariable("CODEXUI_TEST_EVIDENCE_DIR") + QStringLiteral("/native-thread-navigation.png"));
            outline->click();
            QCoreApplication::processEvents();
            menu->grab().save(qEnvironmentVariable("CODEXUI_TEST_EVIDENCE_DIR") + QStringLiteral("/native-turn-outline.png"));
            menu->close();
        }
    }
    return result;
}

bool completeMiddleSurfaceRetainsPaneAndHeadingBehavior() {
  MiddleRegionWidget region;
  region.setStyleSheet(UiStyle::applicationStyleSheet());
  region.resize(1500, 850);
  region.show();
  region.setThreadHeading(QString(300, QLatin1Char('T')),
                          {"Tokens 48.2k | In 42.0k | Out 6.2k | Left ≈180k",
                           "Total: 48,200"},
                          QStringLiteral("Last activity: 12:00"),
                          QStringLiteral("running"), QStringLiteral("active"));
  QCoreApplication::processEvents();
  bool result = expect(region.sidebarVisible() && region.inspectorVisible(),
                       "the complete three-pane workspace starts visible");
  result &= expect(region.findChild<QLabel *>(
                       QStringLiteral("conversationTitle")) != nullptr,
                   "the established conversation heading remains present");
  bool wrappedUsage = false;
  bool fullUsage = false;
  for (int width : {1100, 1500, 2000}) {
    region.resize(width, 850);
    QCoreApplication::processEvents();
    int headings = 0;
    for (QLabel *label : region.findChildren<QLabel *>()) {
      if (label->property("kind") != "panelHeader")
        continue;
      ++headings;
      result &= expect(label->isVisible() &&
                           label->width() >= label->fontMetrics().horizontalAdvance(label->text()) &&
                           label->height() >= label->fontMetrics().height(),
                       "all panel headings retain readable geometry");
    }
    result &= expect(headings == 3, "all three panel headings remain present");
    auto *tokens = region.findChild<QLabel *>(QStringLiteral("threadTokenUsage"));
    auto *title = region.findChild<QLabel *>(QStringLiteral("conversationTitle"));
    if (qEnvironmentVariableIsSet("CODEXUI_CAPTURE_HEADER"))
      region.grab().save(QStringLiteral("/tmp/codexui-header-%1.png").arg(width));
    wrappedUsage |= tokens && tokens->text().contains('\n');
    fullUsage |= tokens && !tokens->text().contains('\n');
    if (title && (!title->width() || !title->text().endsWith(QChar(0x2026)))) {
        std::cerr << "complete header width=" << region.width() << " titleWidth=" << title->width()
                  << " title=" << title->text().toStdString() << '\n';
    }
    result &= expect(tokens && title && title->width() > 0 &&
                         title->x() == title->parentWidget()->layout()->contentsMargins().left() &&
                         title->y() + title->height() <= tokens->y() &&
                         title->text().endsWith(QChar(0x2026)) &&
                         title->toolTip().size() == 300 &&
                         tokens->alignment().testFlag(Qt::AlignRight) &&
                         tokens->property("tone") == "strong" && !tokens->wordWrap() &&
                         tokens->hasHeightForWidth() &&
                         tokens->text().contains("Left ≈180k") &&
                         tokens->text().contains("Last activity: 12:00") &&
                         tokens->height() >= tokens->heightForWidth(tokens->width()) &&
                         tokens->toolTip() == "Total: 48,200" &&
                         tokens->accessibleDescription() == tokens->toolTip() &&
                         tokens->focusPolicy() == Qt::StrongFocus &&
                         !region.findChild<QLabel *>(QStringLiteral("conversationMetadata")),
                     "title has its own row; metadata wraps without losing fields");
    for (const auto &line : tokens->text().split('\n'))
      result &= expect(!line.startsWith('|') && !line.endsWith('|') &&
                           tokens->fontMetrics().horizontalAdvance(line) <= tokens->width(),
                       "metadata lines fit with no stray separators");
  }
  UiStyle::TokenUsageLabel narrow;
  narrow.setUsage("Tokens 48.2k | In 42.0k | Out 6.2k | Left ≈180k | Last activity: 12:00",
                  "Total: 48,200");
  narrow.resize(160, narrow.heightForWidth(160));
  narrow.show();
  QCoreApplication::processEvents();
  wrappedUsage |= narrow.text().contains('\n');
  result &= expect(narrow.text().contains("Last activity: 12:00") &&
                       narrow.text().contains("Left ≈180k"),
                   "narrow metadata preserves every field");
  result &= expect(wrappedUsage && fullUsage,
                   "metadata wraps at narrow widths and stays continuous when space permits");
  region.setThreadHeading(QStringLiteral("Empty thread"),
                          {"Tokens 0 | In 0 | Out 0", "No retained usage"},
                          QStringLiteral("Last activity: 12:00"));
  QCoreApplication::processEvents();
  auto *tokens = region.findChild<QLabel *>(QStringLiteral("threadTokenUsage"));
  result &= expect(tokens->text().contains(" | Last activity: 12:00") &&
                       !tokens->text().contains("Left"),
                   "the separator remains when context information is unavailable");
  auto *fileChangesFolding = region.findChild<QToolButton *>(
      QStringLiteral("conversationFileChangesFoldingToggle"));
  result &= expect(
      fileChangesFolding && fileChangesFolding->isCheckable() &&
          fileChangesFolding->toolTip().startsWith(
              QStringLiteral("New file changes cards start ")) &&
          fileChangesFolding->accessibleName() == fileChangesFolding->toolTip(),
      "the Files Changed folding preference matches established header "
      "control semantics");
  region.showSidebar(false);
  region.showInspector(false);
  QCoreApplication::processEvents();
  result &= expect(!region.sidebarVisible() && !region.inspectorVisible(),
                   "pane visibility remains user-controlled");
  region.showSidebar(true);
  region.showInspector(true);
  QCoreApplication::processEvents();
  result &= expect(region.sidebarVisible() && region.inspectorVisible(),
                   "hidden panes restore without reconstructing the shell");
  return result;
}

} // namespace
} // namespace codexui::codex::middle

int main(int argc, char **argv) {
    QTemporaryDir preferences(QDir::tempPath() + "/composer-preferences-XXXXXX");
    const bool draftRestartOnly = argc == 3 && std::string(argv[1]).starts_with("--draft-restart-");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, draftRestartOnly ? QString::fromLocal8Bit(argv[2]) : preferences.path());
    QApplication application(argc, argv);
    using namespace codexui::codex::middle;
    if (argc == 2 && std::string(argv[1]) == "--wheel-routing-performance")
        return nestedWheelGestureHasOneRoutingOwner(true) ? 0 : 1;
    bool passed = true;
    const bool navigationOnly = argc == 2 && std::string(argv[1]) == "--checkpoint-navigation";
    const auto run = [&passed, navigationOnly, draftRestartOnly](const char* name, bool (*test)()) {
        if ((!draftRestartOnly || std::string(name) == "composerDraftsSurviveRestart") &&
            (!navigationOnly || std::string(name) == "checkpointNavigationUsesCardIdentity" ||
             std::string(name) == "turnNavigationUsesTheExistingHeader" ||
             std::string(name) == "completeMiddleSurfaceRetainsPaneAndHeadingBehavior")) {
            const bool casePassed = test();
            if (!casePassed) {
                std::cerr << "CASE FAILED: " << name << '\n';
            }
            passed &= casePassed;
        }
    };
    run("promptKeyboardAndFocusContract", promptKeyboardAndFocusContract);
    run("promptDropCursorContract", promptDropCursorContract);
    run("promptAttachmentAdmission", promptAttachmentAdmission);
    run("promptClipboardAndDropContract", promptClipboardAndDropContract);
    run("promptFileDialogContract", promptFileDialogContract);
    run("workspaceAndSocketSelectionContract", workspaceAndSocketSelectionContract);
    run("desktopFileBrowserContract", desktopFileBrowserContract);
    run("selectionSourcesShareOneView", selectionSourcesShareOneView);
    run("sharedFileSelectionContract", sharedFileSelectionContract);
    run("manualWorkspaceDoesNotWaitForBrowsing", manualWorkspaceDoesNotWaitForBrowsing);
    run("failedUploadBatchIsAtomic", failedUploadBatchIsAtomic);
    run("uploadCompletionPreservesInputOrder", uploadCompletionPreservesInputOrder);
    if (argc == 2 && std::string(argv[1]) == "--attachment-input")
        return passed ? 0 : 1;
    run("turnSettingsAreStableAccessibleProjections", turnSettingsAreStableAccessibleProjections);
    run("inheritedDefaultsRemainPresentationOnly", inheritedDefaultsRemainPresentationOnly);
    run("turnSettingsCatalogProjectionScalesLinearly", turnSettingsCatalogProjectionScalesLinearly);
    run("controlsRetainUsableGeometryAndAuthority", controlsRetainUsableGeometryAndAuthority);
    run("unsentDraftRingUsesTheExistingOwner", unsentDraftRingUsesTheExistingOwner);
    run("composerDraftsFollowThreadIdentity", composerDraftsFollowThreadIdentity);
    run("composerDraftsSurviveRestart", composerDraftsSurviveRestart);
    run("attachmentLayoutFollowsFontAndWidth", attachmentLayoutFollowsFontAndWidth);
    run("threadPaneSnapshotAndActionContract", threadPaneSnapshotAndActionContract);
    run("conversationOwnershipAndAtomicReconcileContract", conversationOwnershipAndAtomicReconcileContract);
    run("nestedWheelGestureHasOneRoutingOwner", [] {
        return nestedWheelGestureHasOneRoutingOwner(false);
    });
    run("tokenDetailsRemainVisible", tokenDetailsRemainVisible);
    run("checkpointNavigationUsesCardIdentity", checkpointNavigationUsesCardIdentity);
    run("turnNavigationUsesTheExistingHeader", turnNavigationUsesTheExistingHeader);
    run("completeMiddleSurfaceRetainsPaneAndHeadingBehavior", completeMiddleSurfaceRetainsPaneAndHeadingBehavior);
    if (passed)
        std::cout << "Established UI/UX compatibility tests passed\n";
    return passed ? 0 : 1;
}
