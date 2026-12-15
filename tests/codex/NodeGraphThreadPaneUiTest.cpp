// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT

#include "AccessibilityEventProbe.h"
#include "TimingPolicy.h"
#include "codex/FileSelectionDialog.h"
#include "codex/ForkNaming.h"
#include "codex/NodeGraphJson.h"
#include "codex/ThreadBrowser.h"
#include "codex/UiStatus.h"
#include "codex/middle/ThreadPane.h"
#include "codex/nodegraph/Messages.h"
#include "codex/nodegraph/NodeGraph.h"
#include "codex/nodegraph/ProtocolUpdater.h"
#include "codex/nodegraph/ThreadChannels.h"
#include "codex/nodegraph/Value.h"
#include "codex/nodegraph/WorkerLogic.h"
#include "codex/ui/NodeGraphUiAdapter.h"
#include "codex/ui/UiStyle.h"
#include "codex/ui/UiViewState.h"

#include <QAbstractItemView>
#include <QAccessible>
#include <QApplication>
#include <QClipboard>
#include <QColor>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMetaObject>
#include <QPersistentModelIndex>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProcess>
#include <QProxyStyle>
#include <QPushButton>
#include <QScrollBar>
#include <QSettings>
#include <QTemporaryDir>
#include <QTextDocument>
#include <QThread>
#include <QTimer>
#include <QToolButton>
#include <QToolTip>
#include <QTreeWidget>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <nlohmann/detail/iterators/iter_impl.hpp>
#include <nlohmann/detail/iterators/iteration_proxy.hpp>
#include <nlohmann/detail/json_ref.hpp>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <qaccessible_base.h>
#include <qaction.h>
#include <qbytearray.h>
#include <qcontainerfwd.h>
#include <qcoreapplication.h>
#include <qcoreevent.h>
#include <qcursor.h>
#include <qdebug.h>
#include <qfont.h>
#include <qfontmetrics.h>
#include <qitemselectionmodel.h>
#include <qlist.h>
#include <qmetatype.h>
#include <qminmax.h>
#include <qnamespace.h>
#include <qnumeric.h>
#include <qobject.h>
#include <qpixmap.h>
#include <qpoint.h>
#include <qrect.h>
#include <qregion.h>
#include <qsize.h>
#include <qstring.h>
#include <qstringalgorithms.h>
#include <qstyle.h>
#include <qswap.h>
#include <qtconfigmacros.h>
#include <qtenvironmentvariables.h>
#include <qtgui-config.h>
#include <qtreeview.h>
#include <qtypeinfo.h>
#include <qtypes.h>
#include <qvariant.h>
#include <qwidget.h>
#include <ranges>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace codexui::codex {
    namespace {

        ui::ThreadListRow localDraft(
            std::string id, std::string key, std::string title, std::string cwd, std::string project = {}, std::string section = {}) {
            ui::ThreadListRow row;
            row.id = std::move(id);
            row.presentationKey = std::move(key);
            row.title = std::move(title);
            row.cwd = std::move(cwd);
            row.projectId = std::move(project);
            row.sectionId = std::move(section);
            return row;
        }

        class AnimationDurationStyle final : public QProxyStyle {
        public:
            explicit AnimationDurationStyle(int duration)
                : duration_(duration) {
            }
            AnimationDurationStyle(QStyle* base, int duration)
                : QProxyStyle(base)
                , duration_(duration) {
            }

            int styleHint(StyleHint hint,
                          const QStyleOption* option = nullptr,
                          const QWidget* widget = nullptr,
                          QStyleHintReturn* returnData = nullptr) const override {
                return hint == SH_Widget_Animation_Duration ? duration_ : QProxyStyle::styleHint(hint, option, widget, returnData);
            }

        private:
            int duration_;
        };

        void installAnimationDurationStyle(QWidget& widget, int duration) {
            QStyle* base = widget.style();
            if (base && base->parent() == &widget)
                base->setParent(nullptr);
            else
                base = nullptr;
            auto* style = new AnimationDurationStyle(base, duration);
            style->setParent(&widget);
            widget.setStyle(style);
        }

        bool require(bool condition, const char* message) {
            if (condition)
                return true;
            std::cerr << message << '\n';
            return false;
        }

        QTreeWidget* threadTree(QWidget& owner) {
            return owner.findChild<QTreeWidget*>(QStringLiteral("threadList"));
        }

        void click(QWidget* widget, QPoint position, Qt::MouseButton button = Qt::LeftButton) {
            if (auto* child = widget->childAt(position)) {
                position = child->mapFrom(widget, position);
                widget = child;
            }
            QMouseEvent press(QEvent::MouseButtonPress,
                              QPointF(position),
                              QPointF(position),
                              widget->mapToGlobal(position),
                              button,
                              button,
                              Qt::NoModifier);
            QApplication::sendEvent(widget, &press);
            QMouseEvent release(QEvent::MouseButtonRelease,
                                QPointF(position),
                                QPointF(position),
                                widget->mapToGlobal(position),
                                button,
                                Qt::NoButton,
                                Qt::NoModifier);
            QApplication::sendEvent(widget, &release);
            QApplication::processEvents();
        }

        QTreeWidgetItem* threadItem(QTreeWidget* tree, std::string_view id, QTreeWidgetItem* parent = nullptr) {
            const int count = parent ? parent->childCount() : tree ? tree->topLevelItemCount() : 0;
            for (int index = 0; index < count; ++index) {
                QTreeWidgetItem* item = parent ? parent->child(index) : tree->topLevelItem(index);
                if (item->data(0, Qt::UserRole).toString() == QString::fromUtf8(id.data(), static_cast<qsizetype>(id.size())))
                    return item;
                if (QTreeWidgetItem* found = threadItem(tree, id, item))
                    return found;
            }
            return nullptr;
        }

        QAccessibleInterface* threadAccessible(QTreeWidget* tree, QTreeWidgetItem* item) {
            if (!tree || !item)
                return nullptr;
            std::vector<int> path;
            for (QTreeWidgetItem* current = item; current; current = current->parent())
                path.push_back(current->parent() ? current->parent()->indexOfChild(current) : tree->indexOfTopLevelItem(current));
            QAccessibleInterface* accessible = QAccessible::queryAccessibleInterface(tree);
            for (auto index = path.rbegin(); accessible && index != path.rend(); ++index)
                accessible = accessible->child(*index);
            return accessible;
        }

        bool groupLabelsIdentifyDestinationsWithoutRoutineIds() {
            using namespace nodegraph;
            NodeGraph graph;
            NodeRef thread;
            {
                auto write = graph.write();
                const auto entity = [&](NodeKind kind, std::string id, nlohmann::json fields) {
                    NodeState state;
                    state.fields = *valueFromJson(fields).asObject();
                    return write.upsert({kind, std::move(id)}, std::move(state));
                };
                const auto connection = entity(NodeKind::Connection, "connection", {{"providerState", "ready"}, {"role", "controller"}});
                write.setStatus(connection, NodeStatus::Connected);
                for (const auto method : {"project/list", "threadSection/list"})
                    entity(NodeKind::Catalog, threadBrowserKey(method, nlohmann::json::object()), {{"loaded", true}});
                const auto project = [&](const char* id, const char* name, std::initializer_list<const char*> paths) {
                    nlohmann::json roots = nlohmann::json::array();
                    for (const auto path : paths)
                        roots.push_back({{"path", path}});
                    return entity(NodeKind::Project, id, {{"id", id}, {"name", name}, {"roots", roots}});
                };
                project("unique-project-id", "Research & Design", {"/workspace/design"});
                project("book-first-id", "Book", {"/home/work/book"});
                project("book-second-id", "Book", {"/home/private/book"});
                project("multi-first-id", "Multi", {"/work/shared", "/work/frontend"});
                project("multi-second-id", "Multi", {"/work/shared", "/work/backend"});
                project("shared-root-1111111", "Same", {"/same/root"});
                project("shared-root-2111111", "Same", {"/same/root"});
                project("rootless-aaaaaa", "Rootless", {});
                project("rootless-bbbbbb", "Rootless", {});
                project("windows-first-id", "Windows", {"C:\\work\\book"});
                project("windows-second-id", "Windows", {"D:\\work\\book"});
                project("literal-name-id", "Book — work/book", {});
                entity(NodeKind::ThreadSection,
                       "section-one-1111111",
                       {{"name", "Review"}, {"appearance", {{"icon", "star"}, {"color", "purple"}}}});
                entity(NodeKind::ThreadSection, "section-two-2111111", {{"name", "Review"}});
                entity(NodeKind::ThreadSection, "unique-section-id", {{"name", "Ready"}});
                thread = entity(NodeKind::Thread, "label-thread", {{"name", "Label selection"}});
                static_cast<void>(write.finish());
            }
            ui::NodeGraphUiAdapter adapter(graph);
            middle::ThreadPane pane;
            pane.resize(620, 900);
            std::vector<std::pair<RuntimeActionKind, nlohmann::json>> mutations;
            middle::ThreadPane::Actions actions;
            actions.manage = [&](auto kind, nlohmann::json params) {
                mutations.emplace_back(kind, std::move(params));
            };
            pane.setActions(std::move(actions));
            auto snapshot = adapter.threads(thread, nullptr, &pane.browserOptions());
            if (!require(snapshot.has_value(), "label fixture projects successfully"))
                return false;
            bool passed = true;
            const auto label = [&](const auto& groups, const char* id) {
                const auto found = std::ranges::find(groups, id, &ui::ThreadGroup::id);
                return found == groups.end() ? std::string{} : found->label;
            };
            passed &= require(label(snapshot->projects, "unique-project-id") == "Research & Design" &&
                                  label(snapshot->sections, "unique-section-id") == "Ready",
                              "unique names carry no routine IDs");
            passed &= require(label(snapshot->projects, "book-second-id") == "Book — private/book" &&
                                  label(snapshot->projects, "multi-first-id") == "Multi — shared, frontend" &&
                                  label(snapshot->projects, "multi-second-id") == "Multi — shared, backend",
                              "duplicate project names use distinguishing folder "
                              "suffixes across all roots");
            passed &= require(label(snapshot->projects, "windows-first-id").find("C:/work/book") != std::string::npos &&
                                  label(snapshot->projects, "windows-second-id").find("D:/work/book") != std::string::npos,
                              "remote Windows paths retain their distinguishing drive");
            passed &= require(label(snapshot->sections, "section-one-1111111") == "Review · 1111111" &&
                                  label(snapshot->sections, "section-two-2111111") == "Review · 2111111",
                              "short ID suffixes expand until colliding sections are distinguishable");
            for (const auto* groups : {&snapshot->projects, &snapshot->sections}) {
                std::unordered_set<std::string> labels;
                for (const auto& group : *groups) {
                    passed &= require(labels.insert(group.label).second,
                                      "all displayed choices are distinct, including "
                                      "literal-label and short-ID collisions");
                    passed &= require(group.label.find(group.id) == std::string::npos, "full IDs are absent from routine labels");
                }
            }
            pane.refresh(*snapshot);
            pane.show();
            QApplication::processEvents();
            auto* tree = threadTree(pane);
            const auto openMenu = [&](QTreeWidgetItem* item) -> QMenu* {
                tree->scrollToItem(item);
                QApplication::processEvents();
                QMetaObject::invokeMethod(
                    tree, "customContextMenuRequested", Qt::DirectConnection, Q_ARG(QPoint, tree->visualItemRect(item).center()));
                QApplication::processEvents();
                for (auto* menu : tree->findChildren<QMenu*>())
                    if (menu->isVisible())
                        return menu;
                return nullptr;
            };
            QPointer<QMenu> menu = openMenu(threadItem(tree, "label-thread"));
            passed &= require(menu != nullptr, "actual thread context menu opens");
            if (menu) {
                for (auto* action : menu->actions()) {
                    const bool project = action->text() == "Assign project";
                    if (!project && action->text() != "Assign section")
                        continue;
                    const auto& groups = project ? snapshot->projects : snapshot->sections;
                    auto* submenu = action->menu();
                    passed &=
                        require(submenu && submenu->actions().size() == groups.size() + 2, "assignment menus retain every destination");
                    if (!submenu || submenu->actions().size() != groups.size() + 2)
                        continue;
                    passed &= require(submenu->actions().at(0)->text() == (project ? "New project…" : "New section…") &&
                                          submenu->actions().at(1)->isSeparator(),
                                      "creation is first, separated from existing destinations");
                    for (std::size_t i = 0; i < groups.size(); ++i) {
                        auto* entry = submenu->actions().at(i + 2);
                        const auto& group = groups[i];
                        passed &= require(entry->text() == QString::fromStdString(group.label).replace("&", "&&"),
                                          "menu uses the same label as the sidebar and preserves "
                                          "literal ampersands");
                        entry->trigger();
                        passed &= require(!mutations.empty() &&
                                              mutations.back().first ==
                                                  (project ? RuntimeActionKind::AssignProject : RuntimeActionKind::AssignSection) &&
                                              mutations.back().second.value(project ? "projectId" : "sectionId", "") == group.id,
                                          "disambiguated actions still target the full canonical ID");
                    }
                }
                if (menu)
                    menu->close();
            }
            for (bool project : {true, false}) {
                for (bool cancel : {true, false}) {
                    menu = openMenu(threadItem(tree, "label-thread"));
                    QAction* create = nullptr;
                    if (menu) {
                        for (auto* action : menu->actions()) {
                            if (action->text() == (project ? "Assign project" : "Assign section")) {
                                create = action->menu()->actions().front();
                            }
                        }
                    }
                    passed &= require(create != nullptr, "fresh creation action is reachable");
                    const auto count = mutations.size();
                    if (create) {
                        QTimer::singleShot(0, &pane, [&pane, cancel, &passed] {
                            auto* dialog = pane.findChild<QDialog*>("threadGroupDialog");
                            passed &= require(dialog != nullptr, "assignment opens the existing creation dialog");
                            if (dialog) {
                                if (cancel) {
                                    dialog->reject();
                                } else {
                                    dialog->findChild<QLineEdit*>("groupName")->setText("Created from assignment");
                                    dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Save)->click();
                                }
                            }
                        });
                        create->trigger();
                    }
                    passed &= require(mutations.size() == count + (cancel ? 0 : 1), "creation cancellation preserves assignments");
                    if (!cancel && mutations.size() > count) {
                        passed &= require(mutations.back().first ==
                                                  (project ? RuntimeActionKind::CreateProject : RuntimeActionKind::CreateSection) &&
                                              mutations.back().second.value("threadId", "") == "label-thread",
                                          "creation retains the context thread for assignment after success");
                    }
                    if (menu) {
                        menu->close();
                    }
                }
            }
            for (const auto* groups : {&snapshot->projects, &snapshot->sections})
                for (const auto& group : *groups) {
                    auto* item = threadItem(tree, group.id);
                    const auto* accessible = item ? threadAccessible(tree, item) : nullptr;
                    passed &= require(accessible && accessible->text(QAccessible::Name).endsWith(QString::fromStdString(group.label)),
                                      "accessible sidebar names share the canonical menu labels");
                }
            menu = openMenu(threadItem(tree, "unique-project-id"));
            passed &= require(menu != nullptr, "project ordering menu opens");
            if (menu) {
                for (auto* action : menu->actions()) {
                    if (action->text() != "Move project before")
                        continue;
                    for (auto* entry : action->menu()->actions()) {
                        const auto found = std::ranges::find_if(snapshot->projects, [&](const auto& group) {
                            return entry->text() == QString::fromStdString(group.label).replace("&", "&&");
                        });
                        passed &= require(found != snapshot->projects.end(), "ordering menu shares catalog labels");
                        if (found != snapshot->projects.end()) {
                            entry->trigger();
                            passed &= require(mutations.back().first == RuntimeActionKind::MoveProject &&
                                                  mutations.back().second.value("beforeProjectId", "") == found->id,
                                              "ordering label selects its canonical destination");
                        }
                    }
                }
                if (menu)
                    menu->close();
            }
            for (const auto& [id, name] : std::array{std::pair{"book-first-id", "Book"}, std::pair{"section-one-1111111", "Review"}}) {
                menu = openMenu(threadItem(tree, id));
                passed &= require(menu != nullptr, "group Details menu opens");
                if (!menu)
                    continue;
                for (auto* action : menu->actions()) {
                    if (action->text() != "Details…")
                        continue;
                    bool inspected = false;
                    QTimer::singleShot(0, [&] {
                        auto* dialog = pane.findChild<QDialog*>("threadGroupDialog");
                        if (!dialog)
                            return;
                        const auto* identifier = dialog->findChild<QLineEdit*>("groupId");
                        const auto* authoredName = dialog->findChild<QLineEdit*>("groupName");
                        inspected = identifier && identifier->text() == id && identifier->isReadOnly() && authoredName &&
                                    authoredName->text() == name;
                        if (std::string_view(id) == "section-one-1111111") {
                            inspected &= dialog->findChildren<QLineEdit*>().size() == 2 && authoredName->isReadOnly();
                            if (const QString path = qEnvironmentVariable("CODEXUI_SECTION_DETAILS_SCREENSHOT"); !path.isEmpty()) {
                                passed &= require(dialog->grab().save(path), "section details screenshot saved");
                            }
                        }
                        dialog->reject();
                    });
                    action->trigger();
                    passed &= require(inspected, "Details retains the full copyable ID and original authored name");
                    break;
                }
                if (menu)
                    menu->close();
            }
            {
                auto read = graph.tryRead();
                const auto state = read->state(read->find({NodeKind::Project, "book-first-id"}));
                passed &= require(exactStringFromValue(valueMember(state->fields, "name")) == "Book",
                                  "display disambiguation does not alter authoritative names");
            }
            if (const auto path = qEnvironmentVariable("CODEXUI_GROUP_LABEL_SCREENSHOT"); !path.isEmpty()) {
                tree->scrollToTop();
                QApplication::processEvents();
                passed &= require(pane.grab().save(path), "group label screenshot saved");
            }
            {
                auto write = graph.write();
                write.setField(write.find({NodeKind::Project, "book-first-id"}), "name", "Other book");
                static_cast<void>(write.finish());
            }
            auto changed = adapter.threads(thread, nullptr, &pane.browserOptions());
            passed &= require(changed && label(changed->projects, "book-second-id") == "Book",
                              "renaming a duplicate removes obsolete disambiguation");
            return passed;
        }

        bool localDraftsUseOneGroupingProjection() {
            using namespace nodegraph;
            NodeGraph graph;
            const auto fields = [](nlohmann::json value) {
                return *valueFromJson(value).asObject();
            };
            NodeRef firstProject, secondProject, section;
            {
                auto write = graph.write();
                const auto entity = [&](NodeKind kind, std::string id, nlohmann::json data) {
                    NodeState state;
                    state.fields = fields(std::move(data));
                    return write.upsert({kind, std::move(id)}, std::move(state));
                };
                firstProject = entity(NodeKind::Project, "project-a", {{"name", "OpenWRT"}});
                secondProject = entity(NodeKind::Project, "project-b", {{"name", "CodexUI"}});
                section = entity(NodeKind::ThreadSection, "shared-section", {{"name", "Pinned"}});
                entity(NodeKind::ThreadSection, "standalone-section", {{"name", "Research"}});
                for (const std::string method : {"project/list", "threadSection/list"})
                    entity(
                        NodeKind::Catalog, threadBrowserKey(method, nlohmann::json::object()), {{"loaded", true}, {"unsupported", false}});
                NodeState connection;
                connection.status = NodeStatus::Connected;
                connection.fields = fields({{"providerState", "ready"}, {"role", "controller"}});
                static_cast<void>(write.upsert({NodeKind::Connection, "connection"}, std::move(connection)));
                static_cast<void>(write.finish());
            }
            ui::NodeGraphUiAdapter adapter(graph);
            AnimationDurationStyle normalMotion(100);
            middle::ThreadPane pane;
            pane.resize(330, 680);
            if (const int width = qEnvironmentVariableIntValue("CODEXUI_GROUP_WIDTH"); width > 0)
                pane.resize(width, 680);
            auto snapshot = adapter.threads({}, nullptr, &pane.browserOptions());
            if (!snapshot)
                return false;
            pane.refresh(*snapshot);
            pane.show();
            QApplication::processEvents();
            auto* tree = threadTree(pane);
            tree->setStyle(&normalMotion);
            bool passed = true;
            for (const auto& [project, sectionId] :
                 {std::pair{"project-a", ""}, std::pair{"project-b", "shared-section"}, std::pair{"", "standalone-section"}}) {
                const ui::ThreadListRow local =
                    localDraft("draft:new-thread", "creation:group-draft", "New thread", "/workspace", project, sectionId);
                pane.beginOptimisticThread(local);
                const auto retained = pane.optimisticThread();
                const auto projected = adapter.threads({}, nullptr, &pane.browserOptions(), retained ? &*retained : nullptr);
                passed &= require(projected.has_value(), "local draft projects with graph groups");
                if (!projected)
                    continue;
                pane.refresh(*projected);
                QApplication::processEvents();
                auto* draft = threadItem(tree, local.id);
                auto* const stableDraft = draft;
                auto* parent = draft ? draft->parent() : nullptr;
                passed &= require(draft && !draft->toolTip(0).contains("Thread ID:") && parent && tree->currentItem() == draft &&
                                      parent->data(0, Qt::UserRole).toString().toStdString() ==
                                          (local.sectionId.empty() ? local.projectId : local.sectionId),
                                  "a draft is selected inside its chosen project or section");
                if (!draft)
                    continue;
                if (!local.projectId.empty() && !local.sectionId.empty())
                    passed &=
                        require(parent->parent() == threadItem(tree, local.projectId), "a section draft retains its project ancestry");
                const auto epoch = pane.findChild<QTimer*>(QStringLiteral("optimisticThreadAnimation"));
                const auto accessibleDraft = threadAccessible(tree, draft);
                const auto accessibleId = accessibleDraft ? QAccessible::uniqueId(accessibleDraft) : 0;
                pane.refresh(*projected);
                passed &= require(threadItem(tree, local.id) == stableDraft && stableDraft->parent() == parent &&
                                      tree->currentItem() == stableDraft && pane.optimisticThread() && epoch && epoch->isActive() &&
                                      (!accessibleId || QAccessible::accessibleInterface(accessibleId) == accessibleDraft),
                                  "refresh preserves grouped draft lifetime, selection and animation");
                const QString captures = qEnvironmentVariable("CODEXUI_DRAFT_SCREENSHOT_DIR");
                if (!captures.isEmpty())
                    passed &= require(pane.grab().save(captures + "/draft-dpr-" + QString::number(pane.devicePixelRatioF()) + "-" +
                                                       QString::fromStdString(local.projectId) + "-" +
                                                       QString::fromStdString(local.sectionId) + ".png"),
                                      "grouped draft screenshot is captured");
                ui::ThreadBrowserOptions filtered = pane.browserOptions();
                filtered.title = "does not match the draft";
                filtered.archived = 1;
                const auto filteredProjection = adapter.threads({}, nullptr, &filtered, &local);
                if (filteredProjection)
                    pane.refresh(*filteredProjection);
                passed &= require(threadItem(tree, local.id) == stableDraft && stableDraft->parent() && tree->currentItem() == stableDraft,
                                  "an active local draft remains in its group under browser filters");
                pane.refresh(*projected);
                for (const auto mode : {ui::ThreadGrouping::Sections, ui::ThreadGrouping::Ungrouped, ui::ThreadGrouping::Projects}) {
                    ui::ThreadBrowserOptions browser = pane.browserOptions();
                    browser.grouping = mode;
                    const auto changed = adapter.threads({}, nullptr, &browser, &local);
                    if (changed)
                        pane.refresh(*changed);
                    passed &= require(threadItem(tree, local.id) == stableDraft && tree->currentItem() == stableDraft &&
                                          (mode != ui::ThreadGrouping::Ungrouped || !stableDraft->parent()),
                                      "changing grouping reuses the local draft's row and selection");
                }
                parent = stableDraft->parent();
                const auto admitted = [&] {
                    auto write = graph.write();
                    NodeState state;
                    state.fields = fields({{"name", local.title}, {"creationCorrelation", "group-draft"}, {"local", true}});
                    auto target = write.upsert({NodeKind::Thread, "local-thread:group-draft"}, std::move(state));
                    if (!local.projectId.empty())
                        write.relate(
                            target, RelationKind::ProjectMembership, local.projectId == "project-a" ? firstProject : secondProject);
                    if (!local.sectionId.empty())
                        write.relate(target,
                                     RelationKind::SectionMembership,
                                     local.sectionId == "shared-section" ? section
                                                                         : write.find({NodeKind::ThreadSection, local.sectionId}));
                    static_cast<void>(write.finish());
                    return target;
                }();
                const auto promoted = adapter.threads(admitted, nullptr, &pane.browserOptions(), &local);
                if (promoted)
                    pane.refresh(*promoted);
                passed &= require(threadItem(tree, admitted->id().canonical) == stableDraft && stableDraft->parent() == parent &&
                                      tree->currentItem() == stableDraft && !pane.optimisticThread() && !threadItem(tree, local.id) &&
                                      !stableDraft->toolTip(0).contains("Thread ID:"),
                                  "graph admission promotes the same grouped row without duplication or movement");
                {
                    auto write = graph.write();
                    write.remove(admitted);
                    static_cast<void>(write.finish());
                }
                pane.refresh(*snapshot);
            }
            return passed;
        }

        bool manualProjectsFollowCatalogOrder() {
            using namespace nodegraph;
            std::ifstream input(std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/project-order.json");
            const auto fixture = nlohmann::json::parse(input);
            NodeGraph graph;
            ThreadChannels channels;
            WorkerLogic logic(graph, channels);
            ui::NodeGraphUiAdapter adapter(graph);
            middle::ThreadPane pane;
            pane.resize(480, 760);
            pane.show();
            static_cast<void>(logic.threadBrowserState(threadBrowserKey("threadSection/list", nlohmann::json::object()),
                                                       {{"method", "threadSection/list"}, {"loaded", true}}));
            middle::ThreadPane::Actions actions;
            actions.browserChanged = [&] {
                pane.refresh(*adapter.threads({}, nullptr, &pane.browserOptions()));
            };
            pane.setActions(std::move(actions));
            std::vector<std::string> ids;
            std::unordered_map<std::string, QTreeWidgetItem*> stable;
            bool passed = true;
            int serial = 0;
            for (const auto& step : fixture.at("steps")) {
                if (!step.value("append", false)) {
                    ids.clear();
                }
                nlohmann::json data = nlohmann::json::array();
                for (const auto& id : step.at("ids")) {
                    ids.push_back(id.get<std::string>());
                    const auto found = std::ranges::find(fixture.at("projects"), id, [](const auto& project) {
                        return project.at("id");
                    });
                    data.push_back(*found);
                }
                const ProtocolRequestId requestId("project-order-" + std::to_string(++serial));
                const auto admitted = logic.applyDetailed({DecodedMessageKind::ClientRequest, "project/list", requestId, {}});
                static_cast<void>(logic.applyDetailed(
                    {DecodedMessageKind::ClientResult, "project/list", requestId, {{"data", valueFromJson(data)}}, admitted.primary}));
                static_cast<void>(logic.threadBrowserState(
                    threadBrowserKey("project/list", nlohmann::json::object()),
                    {{"method", "project/list"}, {"loaded", true}, {"ids", valueFromJson(ids)}, {"hasMore", step.contains("cursor")}}));
                pane.refresh(*adapter.threads({}, nullptr, &pane.browserOptions()));
                auto* button = pane.findChild<QToolButton*>("threadGroupingButton");
                for (auto* action : button->menu()->actions()) {
                    if (action->text() == "Manual project order") {
                        action->setChecked(true);
                    }
                }
                QApplication::processEvents();
                auto snapshot = adapter.threads({}, nullptr, &pane.browserOptions());
                auto* tree = threadTree(pane);
                passed &= require(snapshot && snapshot->projects.size() == ids.size(), "all listed projects remain present");
                for (std::size_t index = 0; index < ids.size(); ++index) {
                    auto* item = threadItem(tree, ids[index]);
                    passed &=
                        require(item && tree->topLevelItem(static_cast<int>(index)) == item && snapshot->projects[index].id == ids[index],
                                "project menu catalog and visible panel must follow the server sequence without position");
                    const auto [entry, inserted] = stable.emplace(ids[index], item);
                    passed &= require(inserted || entry->second == item, "project reordering preserves existing row identity");
                }
                auto* contextItem = threadItem(tree, ids.front());
                QMetaObject::invokeMethod(
                    tree, "customContextMenuRequested", Qt::DirectConnection, Q_ARG(QPoint, tree->visualItemRect(contextItem).center()));
                QApplication::processEvents();
                auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
                passed &= require(menu, "project move menu opens");
                if (menu) {
                    for (auto* action : menu->actions()) {
                        if (action->text() == "Move project before") {
                            const auto entries = action->menu()->actions();
                            passed &=
                                require(entries.size() == static_cast<qsizetype>(ids.size() - 1), "move menu has each destination once");
                            for (qsizetype index = 0; index < entries.size(); ++index) {
                                passed &= require(entries[index]->text() == QString::fromStdString(snapshot->projects[index + 1].label),
                                                  "move menu and visible panel retain the same order after refresh and pagination");
                            }
                        }
                    }
                    menu->close();
                }
            }
            return passed;
        }

        bool groupedThreadsPreserveIdentityAndInteractions() {
            using namespace nodegraph;
            NodeGraph graph;
            std::ifstream input(std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/thread-id.json");
            const auto identity = nlohmann::json::parse(input);
            const auto threadId = identity.at("id").get<std::string>();
            NodeRef root, child, sibling, firstProject, secondProject, section;
            const auto fields = [](nlohmann::json value) {
                return *valueFromJson(value).asObject();
            };
            {
                auto write = graph.write();
                NodeState connection;
                connection.status = NodeStatus::Connected;
                connection.fields = fields({{"providerState", "ready"}, {"role", "controller"}});
                static_cast<void>(write.upsert({NodeKind::Connection, "connection"}, std::move(connection)));
                const auto entity = [&](NodeKind kind, std::string id, nlohmann::json data) {
                    NodeState state;
                    state.fields = fields(std::move(data));
                    return write.upsert({kind, std::move(id)}, std::move(state));
                };
                firstProject =
                    entity(NodeKind::Project,
                           "project-a",
                           {{"name", "CodexUI — project"},
                            {"position", 0},
                            {"roots", nlohmann::json::array({{{"path", "/workspace/ui"}}})},
                            {"metadata",
                             {{"codexui.description", "Project description\nNot model instructions"}, {"other-client", "preserved"}}}});
                secondProject = entity(NodeKind::Project,
                                       "project-b",
                                       {{"name", "AISuite — very long project name with Unicode 日本語"},
                                        {"position", 1},
                                        {"metadata", nlohmann::json::object()}});
                section = entity(NodeKind::ThreadSection,
                                 "shared-section",
                                 {{"name", "In progress"}, {"appearance", {{"icon", "star"}, {"color", "purple"}}}});
                root = entity(NodeKind::Thread, "group-parent", {{"name", "Parent"}, {"cwd", "/workspace/ui"}, {"recencyAt", 10}});
                child = entity(NodeKind::Thread, "group-child", {{"name", "Child"}, {"cwd", "/workspace/bridge"}, {"recencyAt", 20}});
                sibling = entity(NodeKind::Thread, "group-sibling", {{"name", "Sibling"}, {"cwd", "/workspace/ui"}, {"recencyAt", 30}});
                write.relate(root, RelationKind::AgentChildThread, child);
                write.relate(root, RelationKind::ProjectMembership, firstProject);
                write.relate(child, RelationKind::ProjectMembership, secondProject);
                write.relate(sibling, RelationKind::ProjectMembership, firstProject);
                for (const auto& thread : {root, child, sibling})
                    write.relate(thread, RelationKind::SectionMembership, section);
                const auto standaloneSection =
                    entity(NodeKind::ThreadSection,
                           "standalone-section",
                           {{"name", "Personal research"}, {"appearance", {{"icon", "folder"}, {"color", "blue"}}}});
                const auto standaloneMember = entity(NodeKind::Thread, "standalone-member", {{"name", "Research outside projects"}});
                write.relate(standaloneMember, RelationKind::SectionMembership, standaloneSection);
                static_cast<void>(entity(NodeKind::Thread, threadId, identity));
                for (std::string method : {"project/list", "threadSection/list"})
                    entity(NodeKind::Catalog,
                           threadBrowserKey(method, nlohmann::json::object()),
                           {{"loaded", true}, {"pending", false}, {"unsupported", false}, {"hasMore", false}});
                static_cast<void>(write.finish());
            }
            ui::NodeGraphUiAdapter adapter(graph);
            middle::ThreadPane pane;
            pane.resize(330, 680);
            if (const int width = qEnvironmentVariableIntValue("CODEXUI_GROUP_WIDTH"); width > 0)
                pane.resize(width, 680);
            if (const int points = qEnvironmentVariableIntValue("CODEXUI_GROUP_FONT"); points > 0) {
                auto font = pane.font();
                font.setPointSize(points);
                pane.setFont(font);
            }
            NodeRef selected;
            int changes = 0;
            std::vector<nlohmann::json> queries;
            std::vector<std::pair<RuntimeActionKind, nlohmann::json>> mutations;
            std::optional<std::array<std::string, 2>> newThreadContext;
            middle::ThreadPane::Actions actions;
            actions.select = [&](const auto& node) {
                selected = node;
            };
            actions.browserChanged = [&] {
                ++changes;
            };
            actions.browse = [&](nlohmann::json query) {
                queries.push_back(std::move(query));
            };
            actions.manage = [&](auto kind, nlohmann::json parameters) {
                mutations.emplace_back(kind, std::move(parameters));
            };
            actions.newGroupedThread = [&](std::string project, std::string section) {
                newThreadContext = std::array{std::move(project), std::move(section)};
            };
            pane.setActions(std::move(actions));
            auto snapshot = adapter.threads(child, nullptr, &pane.browserOptions());
            bool passed = require(snapshot && snapshot->groupingAvailable, "project and section catalogs enable grouped projection");
            if (!snapshot)
                return false;
            pane.refresh(*snapshot);
            pane.show();
            QApplication::processEvents();
            auto* tree = threadTree(pane);
            auto* rootItem = threadItem(tree, "group-parent");
            auto* childItem = threadItem(tree, "group-child");
            auto* siblingItem = threadItem(tree, "group-sibling");
            passed &= require(rootItem && childItem && siblingItem, "grouping preserves all three threads");
            if (!rootItem || !childItem || !siblingItem)
                return false;
            const auto* standalone = threadItem(tree, "standalone-section");
            auto* ungrouped = threadItem(tree, threadId);
            if (standalone && standalone->childCount()) {
                const bool expanded = standalone->isExpanded();
                tree->expandItem(standalone);
                QApplication::processEvents();
                const auto sectionMember = tree->visualItemRect(standalone->child(0));
                const auto bodies = tree->findChildren<QTreeView*>(QStringLiteral("projectThreadBody"));
                const auto projectRow = bodies.isEmpty()
                                            ? QRect{}
                                            : bodies.front()->visualRect(bodies.front()->model()->index(0, 0, bodies.front()->rootIndex()));
                passed &= require(projectRow.isValid() && sectionMember.height() == projectRow.height() &&
                                      sectionMember.height() >= tree->fontMetrics().height(),
                                  "standalone and project members share actual compact geometry without clipping their font");
                passed &= require(tree->visualItemRect(standalone).height() == sectionMember.height() + UiStyle::projectCardEdgePadding,
                                  "expanded section headers reserve only the card's top padding before their first member");
                const auto* last = standalone->child(standalone->childCount() - 1);
                passed &= require(tree->visualItemRect(last).height() == sectionMember.height() + UiStyle::projectCardEdgePadding,
                                  "the terminal section row owns the enclosing card's bottom padding");
                tree->setExpanded(tree->indexFromItem(standalone), expanded);
            }

            for (const auto* id : {"shared-section", "standalone-section"}) {
                const auto tooltip = threadItem(tree, id)->data(0, Qt::ToolTipRole).toString();
                passed &= require(!tooltip.contains("star") && !tooltip.contains("folder") && !tooltip.contains("appearance"),
                                  "nested and standalone section headings and tooltips ignore appearance metadata");
            }
            tree->scrollToItem(ungrouped);
            QApplication::processEvents();
            const auto currentBeforeContext = tree->currentIndex();
            const auto selectionBeforeContext = tree->selectionModel()->selectedRows();
            const auto activeBeforeContext = selected;
            click(tree->viewport(), tree->visualItemRect(ungrouped).center(), Qt::RightButton);
            passed &= require(tree->currentIndex() == currentBeforeContext &&
                                  tree->selectionModel()->selectedRows() == selectionBeforeContext && selected == activeBeforeContext,
                              "an outer-tree context click preserves the current conversation and shared selection");
            const auto id = QString::fromStdString(threadId);
            const auto description = ungrouped->toolTip(0);
            const auto* accessibleThread = threadAccessible(tree, ungrouped);
            passed &= require(
                description.contains("Thread ID: " + id) && description.contains("Created: ") && description.contains("Last activity: ") &&
                    accessibleThread && accessibleThread->text(QAccessible::Description).contains("Thread ID: " + id) &&
                    childItem->toolTip(0).contains("Thread ID: group-child") && !standalone->toolTip(0).contains("Thread ID:"),
                "thread help and accessibility include the complete server ID alongside timestamps for the correct row");
            const auto directory = qEnvironmentVariable("CODEXUI_TEST_EVIDENCE_DIR");
            const auto hover = [&](QWidget* widget, QPoint point, const QString& expected, const QString& name) {
                QHelpEvent help(QEvent::ToolTip, point, widget->mapToGlobal(point));
                QApplication::sendEvent(widget, &help);
                QApplication::processEvents();
                passed &= require(QToolTip::isVisible() && QToolTip::text() == expected, "hover displays the full ID for this row");
                if (!directory.isEmpty()) {
                    for (auto* popup : QApplication::topLevelWidgets()) {
                        if (popup->windowType() == Qt::ToolTip && popup->isVisible()) {
                            passed &= require(popup->grab().save(directory + "/" + name + ".png"), "thread ID tooltip captured");
                        }
                    }
                }
                QToolTip::hideText();
            };
            hover(tree->viewport(), tree->visualItemRect(ungrouped).center(), description, "thread-id-details");
            tree->customContextMenuRequested(tree->visualItemRect(ungrouped).center());
            QApplication::processEvents();
            auto* threadMenu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
            passed &= require(threadMenu && threadMenu->toolTipsVisible(), "thread actions expose their hover information");
            if (threadMenu) {
                QAction* copy = nullptr;
                for (auto* action : threadMenu->actions()) {
                    if (action->text() == "Copy thread ID") {
                        copy = action;
                    }
                }
                passed &= require(copy && copy->toolTip() == id && copy->isEnabled(), "Copy thread ID previews the exact ID");
                if (copy) {
                    threadMenu->setActiveAction(copy);
                    hover(threadMenu, threadMenu->actionGeometry(copy).center(), id, "thread-id-preview");
                    if (!directory.isEmpty()) {
                        passed &= require(threadMenu->grab().save(directory + "/thread-id-menu.png"), "thread menu captured");
                    }
                    QApplication::clipboard()->clear();
                    click(threadMenu, threadMenu->actionGeometry(copy).center());
                    passed &= require(QApplication::clipboard()->text() == id && tree->currentIndex() == currentBeforeContext &&
                                          tree->selectionModel()->selectedRows() == selectionBeforeContext &&
                                          selected == activeBeforeContext && mutations.empty(),
                                      "copying an inactive thread writes only its full ID and leaves the active thread unchanged");
                    passed &= require(!QApplication::activePopupWidget(), "the native copy action dismisses its menu");
                } else {
                    threadMenu->close();
                }
            }
            const auto projectsFirst = [&] {
                const int first = tree->indexOfTopLevelItem(threadItem(tree, "project-a"));
                const int second = tree->indexOfTopLevelItem(threadItem(tree, "project-b"));
                return std::min(first, second) == 0 && std::max(first, second) == 1;
            };
            passed &= require(projectsFirst(), "projects precede standalone threads and sections");
            for (auto criterion : {middle::ThreadPane::SortCriterion::Alphanumeric,
                                   middle::ThreadPane::SortCriterion::Created,
                                   middle::ThreadPane::SortCriterion::Recency}) {
                pane.setSortCriterion(criterion);
                passed &= require(projectsFirst(), "changing thread sort keeps projects first");
            }
            pane.beginOptimisticThread(localDraft("draft-order", "draft-order", "Draft", "/workspace"));
            passed &= require(projectsFirst(), "creating a draft keeps projects first");
            pane.refresh(*snapshot);
            passed &= require(projectsFirst(), "refreshing with a draft keeps projects first");
            pane.discardOptimisticThread("draft-order");
            passed &= require(standalone && !standalone->parent() && ungrouped && !ungrouped->parent() &&
                                  threadItem(tree, "standalone-member")->parent() == standalone,
                              "standalone sections and ungrouped threads are outer cards "
                              "without a synthetic No project container");
            passed &= require(childItem->parent() != rootItem && childItem->parent()->parent() == threadItem(tree, "project-b"),
                              "a cross-project child is shown once in its own project");
            passed &= require(tree->currentItem() == childItem, "selected thread survives grouped population");
            const auto accessible = threadAccessible(tree, childItem);
            const auto accessibleId = accessible ? QAccessible::uniqueId(accessible) : 0;
            const auto before = pane.grab().toImage();
            pane.refresh(*snapshot);
            QApplication::processEvents();
            passed &= require(pane.grab().toImage() == before && threadItem(tree, "group-child") == childItem,
                              "a grouped semantic no-op preserves pixels and row identity");
            {
                auto write = graph.write();
                write.setField(section, "appearance", *valueFromJson({{"icon", "changed-marker"}, {"color", "orange"}}).asObject());
                static_cast<void>(write.finish());
            }
            snapshot = adapter.threads(child, nullptr, &pane.browserOptions());
            pane.refresh(*snapshot);
            QApplication::processEvents();
            passed &=
                require(pane.grab().toImage() == before, "another client's section appearance change leaves native presentation unchanged");
            {
                auto write = graph.write();
                write.replaceRelated(child, RelationKind::ProjectMembership, std::array{firstProject});
                static_cast<void>(write.finish());
            }
            snapshot = adapter.threads(child, nullptr, &pane.browserOptions());
            pane.refresh(*snapshot);
            QApplication::processEvents();
            passed &= require(threadItem(tree, "group-child") == childItem && childItem->parent() == rootItem,
                              "membership reconciliation reparents the existing child row");
            passed &= require(tree->currentItem() == childItem && threadAccessible(tree, childItem) &&
                                  QAccessible::uniqueId(threadAccessible(tree, childItem)) == accessibleId,
                              "reparenting preserves selection and accessible identity");
            auto* groupControl = pane.findChild<QToolButton*>("threadGroupingButton");
            passed &= require(groupControl->property("codexChevron").toBool() && groupControl->minimumHeight() == 28 &&
                                  !groupControl->toolTip().isEmpty(),
                              "grouping uses the same styled single-chevron control as sorting");
            for (auto* action : groupControl->menu()->actions())
                if (action->text() == "Sections")
                    action->trigger();
            QMetaObject::invokeMethod(groupControl->menu(), "aboutToShow", Qt::DirectConnection);
            int checkedModes = 0;
            for (auto* action : groupControl->menu()->actions()) {
                if (!action->actionGroup())
                    continue;
                checkedModes += action->isChecked();
                passed &= require(action->isCheckable() && action->isChecked() == (action->text() == "Sections"),
                                  "grouping menu reflects the authoritative selected mode");
            }
            passed &= require(checkedModes == 1, "exactly one grouping mode is checked");
            snapshot = adapter.threads(child, nullptr, &pane.browserOptions());
            pane.refresh(*snapshot);
            QApplication::processEvents();
            passed &= require(changes > 0 && childItem->parent() == rootItem && rootItem->parent() == threadItem(tree, "shared-section"),
                              "Sections view preserves same-group family nesting");
            passed &= require(!rootItem->parent()->data(0, Qt::ToolTipRole).toString().contains("changed-marker"),
                              "Sections view ignores appearance metadata after regrouping");

            auto* search = pane.findChild<QLineEdit*>("threadTitleSearch");
            search->setText("Sibling");
            QMetaObject::invokeMethod(search, "returnPressed", Qt::DirectConnection);
            snapshot = adapter.threads({}, nullptr, &pane.browserOptions());
            pane.refresh(*snapshot);
            QApplication::processEvents();
            passed &= require(!threadItem(tree, "group-parent") && threadItem(tree, "group-sibling"),
                              "title filtering changes discovery without deleting graph entities");
            passed &= require(!queries.empty() && queries.back().at("parameters").value("searchTerm", "") == "Sibling",
                              "title search submits a server-backed query");
            search->clear();
            auto* archive = pane.findChild<QComboBox*>("threadArchiveFilter");
            archive->setCurrentIndex(1);
            snapshot = adapter.threads({}, nullptr, &pane.browserOptions());
            pane.refresh(*snapshot);
            passed &= require(!threadItem(tree, "group-sibling"), "archive filtering excludes active threads");
            archive->setCurrentIndex(0);
            for (auto* action : groupControl->menu()->actions())
                if (action->text() == "Projects → Sections")
                    action->trigger();
            snapshot = adapter.threads(root, nullptr, &pane.browserOptions());
            pane.refresh(*snapshot);
            tree->expandAll();
            QApplication::processEvents();
            const auto titleImage = [&](const std::string& title) {
                {
                    auto write = graph.write();
                    write.setField(root, "name", title);
                    static_cast<void>(write.finish());
                }
                pane.refresh(*adapter.threads(root, nullptr, &pane.browserOptions()));
                QApplication::processEvents();
                return pane.grab().toImage();
            };
            for (const auto& title : {std::string("First\nSecond"),
                                      std::string("First\r\nSecond"),
                                      std::string("First\xE2\x80\xA8Second"),
                                      std::string("First\nSecond with a very long title 日本語 and more words")}) {
                const auto multiline = titleImage(title);
                auto* row = threadItem(tree, "group-parent");
                const auto geometry = tree->visualItemRect(row);
                passed &= require(threadAccessible(tree, row)->text(QAccessible::Name).contains(QString::fromStdString(title)),
                                  "single-line painting preserves the full accessible title");
                const auto singleline = titleImage(QString::fromStdString(title).simplified().toStdString());
                passed &= require(multiline == singleline && geometry == tree->visualItemRect(row),
                                  "multiline titles paint as one elided line without "
                                  "changing row geometry");
            }
            if (const QString path = qEnvironmentVariable("CODEXUI_GROUP_SCREENSHOT"); !path.isEmpty()) {
                static_cast<void>(titleImage("First\nSecond with a very long title 日本語 and more words"));
                passed &= require(pane.grab().save(path), "grouped live-widget screenshot saved");
            }

            // Exercise the actual edit dialog and emit authored data, not a handcrafted
            // projection of what the dialog ought to send.
            for (const bool project : {true, false}) {
                const auto beforeEdit = mutations.size();
                auto* groupItem = threadItem(tree, project ? "project-a" : "standalone-section");
                tree->scrollToItem(groupItem);
                QApplication::processEvents();
                const QPoint point = tree->visualItemRect(groupItem).topLeft() + QPoint(40, UiStyle::projectCardEdgePadding + 12);
                QMetaObject::invokeMethod(tree, "customContextMenuRequested", Qt::DirectConnection, Q_ARG(QPoint, point));
                QApplication::processEvents();
                QPointer<QMenu> context;
                for (auto* candidate : tree->findChildren<QMenu*>()) {
                    if (candidate->isVisible()) {
                        context = candidate;
                    }
                }
                if (context) {
                    QAction* edit = nullptr;
                    for (auto* action : context->actions()) {
                        if (action->text() == "Edit…") {
                            edit = action;
                        }
                    }
                    QTimer::singleShot(0, [&] {
                        auto* dialog = pane.findChild<QDialog*>("threadGroupDialog");
                        passed &= require(dialog != nullptr, "group edit opens the real dialog");
                        if (dialog) {
                            auto* description = dialog->findChild<QPlainTextEdit*>("projectDescription");
                            if (description) {
                                description->setPlainText("Edited description 日本語");
                            }
                            if (!project) {
                                passed &=
                                    require(dialog->findChildren<QLineEdit*>().size() == 1, "section editing exposes only the name field");
                                dialog->findChild<QLineEdit*>("groupName")->setText("Renamed section");
                            }
                            if (const QString path = qEnvironmentVariable("CODEXUI_GROUP_DIALOG_SCREENSHOT"); !path.isEmpty()) {
                                passed &= require(dialog->grab().save(project ? path : path + ".section.png"),
                                                  "group edit dialog screenshot saved");
                            }
                            auto* buttons = dialog->findChild<QDialogButtonBox*>();
                            if (buttons) {
                                buttons->button(QDialogButtonBox::Save)->click();
                            }
                        }
                    });
                    if (edit) {
                        edit->trigger();
                    }
                    if (context) {
                        context->close();
                    }
                }
                passed &=
                    require(mutations.size() == beforeEdit + 1 &&
                                mutations.back().first == (project ? RuntimeActionKind::UpdateProject : RuntimeActionKind::UpdateSection) &&
                                (project ? mutations.back().second.value("description", "") == "Edited description 日本語"
                                         : mutations.back().second ==
                                               nlohmann::json{{"sectionId", "standalone-section"}, {"name", "Renamed section"}}),
                            "group edits submit authored fields without foreign project metadata or section appearance");
            }
            for (const bool project : {true, false}) {
                const QString label = project ? "New project…" : "New section…";
                const std::string id = project ? "new-empty-project" : "new-empty-section";
                const auto beforeCreate = mutations.size();
                QTimer::singleShot(0, [&] {
                    auto* dialog = pane.findChild<QDialog*>("threadGroupDialog");
                    if (!dialog)
                        return;
                    auto* name = dialog->findChild<QLineEdit*>("groupName");
                    if (!project) {
                        passed &= require(dialog->findChildren<QLineEdit*>().size() == 1, "new section dialog exposes only the name field");
                        if (const QString prefix = qEnvironmentVariable("CODEXUI_GROUP_CREATE_SCREENSHOT"); !prefix.isEmpty()) {
                            passed &= require(dialog->grab().save(prefix + "-empty-section.png"), "empty section dialog screenshot saved");
                        }
                    }
                    auto* save = dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Save);
                    save->click();
                    passed &=
                        require(mutations.size() == beforeCreate && dialog->isVisible(), "empty group names do not dispatch a mutation");
                    name->setText(QString::fromStdString(id));
                    if (project) {
                        auto* roots = dialog->findChild<QPlainTextEdit*>("projectRoots");
                        roots->setPlainText("relative/path");
                        save->click();
                        passed &= require(mutations.size() == beforeCreate && dialog->isVisible(),
                                          "relative project roots are rejected before dispatch");
                        roots->setPlainText("/workspace/new\n/workspace/second");
                        auto* add = dialog->findChild<QPushButton*>("addProjectRoot");
                        passed &= require(add && add->isEnabled(), "a controller can add project roots");
                        if (add) {
                            const auto choose = [&](QString path, bool accept) {
                                QTimer::singleShot(0, dialog, [&, path, accept] {
                                    auto* selection = dynamic_cast<FileSelectionDialog*>(QApplication::activeModalWidget());
                                    passed &= require(selection != nullptr, "Add root opens the existing workspace dialog");
                                    if (selection) {
                                        selection->findChild<QLineEdit*>("codexWorkspaceDirectory")->setText(path);
                                        if (accept) {
                                            selection->accept();
                                        } else {
                                            selection->reject();
                                        }
                                    }
                                });
                                add->click();
                            };
                            choose("/workspace/third", true);
                            choose("/workspace/fourth", true);
                            choose("/workspace/third", true);
                            choose("/cancelled", false);
                            passed &=
                                require(roots->toPlainText() == "/workspace/new\n/workspace/second\n/workspace/third\n/workspace/fourth" &&
                                            mutations.size() == beforeCreate,
                                        "root additions preserve manual lines, reject duplicates and leave cancellation unsent");
                        }

                        dialog->findChild<QPlainTextEdit*>("projectDescription")->setPlainText("Description 日本語");
                    }
                    if (const QString prefix = qEnvironmentVariable("CODEXUI_GROUP_CREATE_SCREENSHOT"); !prefix.isEmpty()) {
                        auto* roots = dialog->findChild<QPlainTextEdit*>("projectRoots");
                        const auto original = roots ? roots->toPlainText() : QString{};
                        if (roots) {
                            roots->appendPlainText("/server/" + QString("long-directory/").repeated(30));
                        }
                        for (const auto width : {dialog->minimumSizeHint().width(), 520}) {
                            dialog->resize(width, dialog->height());
                            QApplication::processEvents();
                            for (auto* label : dialog->findChildren<QLabel*>()) {
                                if (!project && label->wordWrap() && !label->text().isEmpty()) {
                                    passed &= require(label->height() >= label->heightForWidth(label->width()),
                                                      "section dialog text remains fully visible at narrow widths and enlarged fonts");
                                }
                            }
                            passed &= require(
                                dialog->grab().save(prefix + (project ? "-project-" : "-section-") + QString::number(width) + ".png"),
                                "group creation dialog screenshot saved");
                        }
                        if (roots) {
                            roots->setPlainText(original);
                        }
                    }
                    save->click();
                });
                for (auto* action : groupControl->menu()->actions())
                    if (action->text() == label)
                        action->trigger();
                passed &=
                    require(mutations.size() == beforeCreate + 1 &&
                                mutations.back().first == (project ? RuntimeActionKind::CreateProject : RuntimeActionKind::CreateSection) &&
                                mutations.back().second.at("name") == id,
                            "creation menu submits exactly one authored group mutation");
                if (mutations.size() == beforeCreate)
                    continue;
                const auto& parameters = mutations.back().second;
                if (!project) {
                    passed &= require(parameters == nlohmann::json{{"name", id}}, "section creation submits only its name");
                }
                if (project)
                    passed &= require(parameters.at("roots").size() == 4 &&
                                          parameters.at("metadata").at(ProjectDescriptionKey) == "Description 日本語" &&
                                          !parameters.value("idempotencyKey", "").empty(),
                                      "project creation retains roots, description and idempotency key");
                passed &= require(!threadItem(tree, id), "creation does not invent an optimistic group");
                // Deliver the authoritative entity, as the separately tested runtime
                // reducer does after the create response. No thread membership exists yet.
                {
                    auto write = graph.write();
                    NodeState state;
                    state.fields = fields(parameters);
                    static_cast<void>(write.upsert({project ? NodeKind::Project : NodeKind::ThreadSection, id}, std::move(state)));
                    static_cast<void>(write.finish());
                }
                snapshot = adapter.threads(root, nullptr, &pane.browserOptions());
                pane.refresh(*snapshot);
                QApplication::processEvents();
                auto* created = threadItem(tree, id);
                passed &= require(created && !created->parent(),
                                  "new empty projects and sections are visible outer cards "
                                  "in Projects view");
                if (!created)
                    continue;
                tree->scrollToItem(created);
                QApplication::processEvents();
                QMetaObject::invokeMethod(
                    tree, "customContextMenuRequested", Qt::DirectConnection, Q_ARG(QPoint, tree->visualItemRect(created).center()));
                for (auto* menu : tree->findChildren<QMenu*>())
                    if (menu->isVisible()) {
                        for (auto* action : menu->actions())
                            if (action->text() == "New thread here…")
                                action->trigger();
                        menu->close();
                    }
                passed &= require(newThreadContext == std::optional(std::array{project ? id : std::string{}, project ? std::string{} : id}),
                                  "an empty group passes project and section identity to thread creation, "
                                  "which owns workspace selection");
                if (!project) {
                    for (const bool assign : {true, false}) {
                        {
                            auto write = graph.write();
                            const auto member = write.find({NodeKind::Thread, "standalone-member"});
                            if (assign)
                                write.replaceRelated(
                                    member, RelationKind::SectionMembership, std::array{write.find({NodeKind::ThreadSection, id})});
                            else
                                write.replaceRelated(member, RelationKind::SectionMembership, {});
                            static_cast<void>(write.finish());
                        }
                        snapshot = adapter.threads(root, nullptr, &pane.browserOptions());
                        pane.refresh(*snapshot);
                        passed &= require(threadItem(tree, id) == created &&
                                              (threadItem(tree, "standalone-member")->parent() == created) == assign,
                                          "empty-to-populated-to-empty sections retain their "
                                          "existing row identity");
                    }
                }
            }
            snapshot->canControl = false;
            pane.refresh(*snapshot);
            const auto observerPoint =
                tree->visualItemRect(threadItem(tree, "project-a")).topLeft() + QPoint(40, UiStyle::projectCardEdgePadding + 12);
            QMetaObject::invokeMethod(tree, "customContextMenuRequested", Qt::DirectConnection, Q_ARG(QPoint, observerPoint));
            QPointer<QMenu> observerMenu;
            QAction* details = nullptr;
            for (auto* menu : tree->findChildren<QMenu*>()) {
                if (menu->isVisible()) {
                    observerMenu = menu;
                    for (auto* action : menu->actions()) {
                        if (action->text() == "Details…") {
                            details = action;
                        }
                    }
                }
            }
            passed &= require(details != nullptr, "observer project menu offers details");
            if (details) {
                QTimer::singleShot(0, &pane, [&] {
                    auto* dialog = pane.findChild<QDialog*>("threadGroupDialog");
                    passed &= require(dialog != nullptr, "observer can inspect project details");
                    if (dialog) {
                        auto* add = dialog->findChild<QPushButton*>("addProjectRoot");
                        auto* roots = dialog->findChild<QPlainTextEdit*>("projectRoots");
                        passed &= require(add && !add->isEnabled() && roots && roots->isReadOnly(),
                                          "observer project roots cannot be edited through text or Add root");
                        dialog->reject();
                    }
                });
                details->trigger();
            }
            if (observerMenu) {
                observerMenu->close();
            }

            QMetaObject::invokeMethod(groupControl->menu(), "aboutToShow", Qt::DirectConnection);
            for (auto* action : groupControl->menu()->actions())
                if (action->text().startsWith("New "))
                    passed &= require(!action->isEnabled(), "observer group-creation controls are disabled");
            {
                auto write = graph.write();
                write.setField(
                    write.find({NodeKind::Catalog, threadBrowserKey("project/list", nlohmann::json::object())}), "unsupported", true);
                static_cast<void>(write.finish());
            }
            snapshot = adapter.threads(root, nullptr, &pane.browserOptions());
            pane.refresh(*snapshot);
            passed &= require(!snapshot->groupingAvailable && threadItem(tree, "group-parent") &&
                                  !threadItem(tree, "group-parent")->parent() && !threadItem(tree, "project-a"),
                              "older servers retain the existing thread hierarchy "
                              "without invented projects");
            pane.hide();
            return passed;
        }

        bool forkNamesPreserveTheirLineage() {
            const std::vector<std::string> titles{"Original",
                                                  "Original (fork 1)",
                                                  "Original (fork 2)",
                                                  "Original (fork 1.1)",
                                                  "Original (fork 1.3)",
                                                  "Original (fork 1.1.1)"};
            return require(suggestForkName("Original", titles) == "Original (fork 3)",
                           "a repeated root fork did not use the next root number") &&
                   require(suggestForkName("Original (fork 1)", titles) == "Original (fork 1.2)",
                           "a fork of a fork lost its parent lineage") &&
                   require(suggestForkName("Original (fork 1.1)", titles) == "Original (fork 1.1.2)",
                           "a nested fork did not use its own next child number") &&
                   require(suggestForkName("Separate", titles) == "Separate (fork 1)", "an unrelated thread did not start at fork 1");
        }

        bool forkHierarchyIgnoresRootReadOrder() {
            using namespace nodegraph;
            NodeGraph graph;
            ProtocolUpdater updater(graph);
            std::vector<NodeRef> threads;
            for (const char* id : {"origin", "fork", "nested-fork"}) {
                Value::Object fields{{"id", Value(id)}, {"name", Value(id)}, {"projectId", Value("project")}};
                if (std::string_view(id) != "origin") {
                    fields.emplace("forkedFromId", Value(std::string_view(id) == "fork" ? "origin" : "fork"));
                }
                static_cast<void>(
                    updater.apply({DecodedMessageKind::ServerNotification, "thread/started", {}, {{"thread", Value(std::move(fields))}}}));
                auto read = graph.tryRead();
                threads.push_back(read->find({NodeKind::Thread, id}));
            }
            {
                auto write = graph.write();
                for (const char* method : {"project/list", "threadSection/list"}) {
                    static_cast<void>(write.upsert({NodeKind::Catalog, threadBrowserKey(method, nlohmann::json::object())}));
                }
                static_cast<void>(write.finish());
            }
            ui::NodeGraphUiAdapter adapter(graph);
            middle::ThreadPane pane;
            pane.resize(340, 600);
            pane.show();
            bool passed = true;
            QTreeWidgetItem* retainedFork = nullptr;
            for (const auto& selected : {threads[0], threads[1], threads[2], threads[0]}) {
                const ProtocolRequestId requestId("read-" + selected->id().canonical);
                const auto request = updater.apply(
                    {DecodedMessageKind::ClientRequest, "thread/read", requestId, {{"threadId", Value(selected->id().canonical)}}});
                DecodedMessage response{DecodedMessageKind::ClientResult,
                                        "thread/read",
                                        requestId,
                                        {{"thread", Value(Value::Object{{"id", Value(selected->id().canonical)}})}}};
                response.expectedNode = request.primary;
                static_cast<void>(updater.apply(std::move(response)));
                for (const auto grouping : {ui::ThreadGrouping::Ungrouped, ui::ThreadGrouping::Projects, ui::ThreadGrouping::Sections}) {
                    ui::ThreadBrowserOptions browser;
                    browser.grouping = grouping;
                    pane.refresh(*adapter.threads(selected, nullptr, &browser));
                    QApplication::processEvents();
                    auto* tree = threadTree(pane);
                    auto* origin = threadItem(tree, "origin");
                    auto* fork = threadItem(tree, "fork");
                    auto* nested = threadItem(tree, "nested-fork");
                    passed &= require(origin && fork && nested && fork->parent() == origin && nested->parent() == fork &&
                                          tree->currentItem() == threadItem(tree, selected->id().canonical),
                                      "fork lineage and selection must survive read order and grouping");
                    passed &= require(!retainedFork || retainedFork == fork, "fork refresh and regrouping must preserve row identity");
                    retainedFork = fork;
                }
            }
            ui::ThreadBrowserOptions browser;
            browser.title = "nested-fork";
            pane.refresh(*adapter.threads(threads[2], nullptr, &browser));
            auto* tree = threadTree(pane);
            auto* visible = threadItem(tree, "nested-fork");
            passed &= require(visible && visible->parent() && !threadItem(tree, "origin") && !threadItem(tree, "fork"),
                              "a matching nested fork stays visible when its ancestors are filtered");
            {
                auto write = graph.write();
                auto otherProject = write.upsert({NodeKind::Project, "other-project"});
                auto otherSection = write.upsert({NodeKind::ThreadSection, "other-section"});
                for (const auto& thread : {threads[1], threads[2]}) {
                    write.replaceRelated(thread, RelationKind::ProjectMembership, std::array{otherProject});
                    write.replaceRelated(thread, RelationKind::SectionMembership, std::array{otherSection});
                }
                static_cast<void>(write.finish());
            }
            browser.title.clear();
            for (const auto grouping : {ui::ThreadGrouping::Projects, ui::ThreadGrouping::Sections}) {
                browser.grouping = grouping;
                pane.refresh(*adapter.threads(threads[1], nullptr, &browser));
                auto* origin = threadItem(tree, "origin");
                auto* fork = threadItem(tree, "fork");
                auto* nested = threadItem(tree, "nested-fork");
                passed &= require(origin && fork && nested && fork->parent() != origin && fork->parent() != origin->parent() &&
                                      nested->parent() == fork,
                                  "forks in another group retain their membership and nested lineage");
            }
            const auto split = adapter.threads(threads[1], nullptr, &browser);
            const auto checkParent = [&](const auto& self, const std::vector<ui::ThreadListRow>& rows) -> void {
                for (const auto& row : rows) {
                    if (row.target == threads[1]) {
                        passed &= require(row.parentThread == threads[0], "cross-project fork retains Go to parent identity");
                    }
                    self(self, row.children);
                }
            };
            checkParent(checkParent, split->roots);
            return passed;
        }

        bool selectedChildRetainsRootAndCanonicalIdentity() {
            nodegraph::NodeGraph graph;
            nodegraph::NodeRef root;
            nodegraph::NodeRef child;
            {
                auto write = graph.write();
                nodegraph::NodeRef runtime = write.upsert({nodegraph::NodeKind::Runtime, "runtime"});
                nodegraph::NodeState rootState;
                rootState.fields.emplace("name", "Root");
                root = write.upsert({nodegraph::NodeKind::Thread, "root"}, std::move(rootState));
                nodegraph::NodeState childState;
                childState.fields.emplace("name", "Child");
                child = write.upsert({nodegraph::NodeKind::Thread, "child"}, std::move(childState));
                write.relate(runtime, nodegraph::RelationKind::RootThread, root);
                write.relate(root, nodegraph::RelationKind::AgentChildThread, child);
                static_cast<void>(write.finish());
            }

            ui::NodeGraphUiAdapter adapter(graph);
            const auto snapshot = adapter.threads(child);
            if (!require(snapshot.has_value(), "thread adapter read failed"))
                return false;

            middle::ThreadPane pane;
            pane.resize(300, 500);
            nodegraph::NodeRef selected;
            int selectionCount = 0;
            middle::ThreadPane::Actions actions;
            actions.select = [&](const nodegraph::NodeRef& target) {
                selected = target;
                ++selectionCount;
            };
            pane.setActions(std::move(actions));
            pane.refresh(*snapshot);
            pane.show();
            QApplication::processEvents();

            QTreeWidget* tree = threadTree(pane);
            QTreeWidgetItem* rootItem = threadItem(tree, "root");
            QTreeWidgetItem* childItem = threadItem(tree, "child");
            if (!require(tree && tree->topLevelItemCount() == 1 && rootItem && childItem,
                         "selected child did not retain its tree hierarchy") ||
                !require(childItem->parent() == rootItem && rootItem->isExpanded(), "selected child is not nested below its expanded root"))
                return false;
            tree->setCurrentItem(rootItem);
            QApplication::processEvents();
            selected.reset();
            tree->setCurrentItem(childItem);
            QApplication::processEvents();
            if (!require(selected == child, "thread UI changed the exact selection identity"))
                return false;
            selected.reset();
            selectionCount = 0;
            tree->setCurrentItem(rootItem);
            tree->setCurrentItem(childItem);
            tree->setCurrentItem(rootItem);
            QApplication::processEvents();
            return require(selected == root && selectionCount == 1, "queued selection dispatched a stale intermediate target") &&
                   require(tree->topLevelItem(0) == rootItem, "selecting a child removed its root row");
        }

        bool accessibilityFollowsTheNativeHierarchy() {
#if !QT_CONFIG(accessibility)
            return true;
#else
            ui::ThreadListRow root;
            root.id = "accessible-root";
            root.presentationKey = root.id;
            root.title = "Accessible root";
            root.cwd = "/workspace";
            root.status = nodegraph::NodeStatus::Running;
            ui::ThreadListRow child;
            child.id = "accessible-child";
            child.presentationKey = child.id;
            child.title = "Accessible child";
            root.children.push_back(child);
            ui::ThreadListSnapshot snapshot;
            snapshot.selectedThreadId = root.id;
            snapshot.roots.push_back(root);

            middle::ThreadPane pane;
            pane.resize(320, 420);
            pane.refresh(snapshot);
            pane.show();
            QApplication::processEvents();
            QTreeWidget* tree = threadTree(pane);
            QTreeWidgetItem* rootItem = threadItem(tree, root.id);
            QTreeWidgetItem* childItem = threadItem(tree, child.id);
            rootItem->setExpanded(false);
            QApplication::processEvents();
            QAccessibleInterface* treeAccessible = QAccessible::queryAccessibleInterface(tree);
            QAccessibleInterface* rootAccessible = threadAccessible(tree, rootItem);
            QAccessibleInterface* childAccessible = threadAccessible(tree, childItem);
            QAccessibleActionInterface* rootActions = rootAccessible ? rootAccessible->actionInterface() : nullptr;
            QAccessibleActionInterface* childActions = childAccessible ? childAccessible->actionInterface() : nullptr;
            QAccessibleSelectionInterface* selection = treeAccessible ? treeAccessible->selectionInterface() : nullptr;
            if (!require(tree && rootItem && childItem && treeAccessible && rootAccessible && childAccessible && rootActions &&
                             childActions && selection,
                         "thread hierarchy did not expose semantic accessibility"))
                return false;

            tests::AccessibilityEventProbe events;
            const QAccessible::Id treeId = QAccessible::uniqueId(treeAccessible);
            const QAccessible::Id rootId = QAccessible::uniqueId(rootAccessible);
            const QAccessible::Id childId = QAccessible::uniqueId(childAccessible);

            bool passed = true;
            passed &= require(treeAccessible->role() == QAccessible::Tree &&
                                  treeAccessible->text(QAccessible::Name) == QStringLiteral("Threads") &&
                                  rootAccessible->role() == QAccessible::TreeItem && childAccessible->role() == QAccessible::TreeItem &&
                                  treeAccessible->indexOfChild(rootAccessible) == 0 &&
                                  treeAccessible->indexOfChild(childAccessible) == -1 && rootAccessible->parent() == treeAccessible &&
                                  rootAccessible->indexOfChild(childAccessible) == 0 && childAccessible->parent() == rootAccessible &&
                                  selection->selectedItemCount() == 1 && selection->selectedItems().front() == rootAccessible,
                              "accessible parentage does not match the native tree");
            passed &= require(rootAccessible->text(QAccessible::Name) == QStringLiteral("Accessible root") &&
                                  childAccessible->text(QAccessible::Name) == QStringLiteral("Accessible child") &&
                                  rootAccessible->text(QAccessible::Description).contains(QStringLiteral("Status: running")) &&
                                  rootAccessible->text(QAccessible::Description).contains(QStringLiteral("Level 1")) &&
                                  childAccessible->text(QAccessible::Description).contains(QStringLiteral("Level 2")) &&
                                  childAccessible->text(QAccessible::Description).contains(QStringLiteral("Parent: Accessible root")),
                              "accessible names or descriptions diverged from presentation");
            passed &=
                require(rootAccessible->state().collapsed && childAccessible->state().invisible && !childAccessible->state().focusable &&
                            !childAccessible->state().selectable && childAccessible->rect().isEmpty(),
                        "collapsed descendants remained visibly accessible");
            childActions->doAction(QAccessibleActionInterface::setFocusAction());
            passed &= require(childActions->actionNames().isEmpty() && !selection->select(childAccessible) &&
                                  tree->currentItem() == rootItem && !childItem->isSelected(),
                              "collapsed descendant accepted an accessibility action");

            events.clear();
            rootActions->doAction(QAccessibleActionInterface::toggleAction());
            QApplication::processEvents();
            const QRect rootRect = rootAccessible->rect();
            const QRect childRect = childAccessible->rect();
            passed &= require(rootItem->isExpanded() && rootAccessible->state().expanded && !childAccessible->state().invisible &&
                                  !childRect.isEmpty() && rootRect.width() == tree->viewport()->width() &&
                                  childRect.width() == tree->viewport()->width() &&
                                  rootAccessible->childAt(childRect.center().x(), childRect.center().y()) == childAccessible &&
                                  treeAccessible->childAt(childRect.center().x(), childRect.center().y()) == rootAccessible,
                              "accessible expansion, bounds, or hit hierarchy is incorrect");
            const auto expandedEvents = events.events(rootId, QAccessible::StateChanged);
            passed &= require(expandedEvents.size() == 1 && expandedEvents.front().changedStates.expanded &&
                                  expandedEvents.front().changedStates.collapsed && expandedEvents.front().state.expanded,
                              "thread expansion did not emit once on its semantic TreeItem");
            events.clear();
            rootActions->doAction(QAccessibleActionInterface::toggleAction());
            QApplication::processEvents();
            const auto collapsedEvents = events.events(rootId, QAccessible::StateChanged);
            passed &= require(collapsedEvents.size() == 1 && collapsedEvents.front().changedStates.expanded &&
                                  collapsedEvents.front().changedStates.collapsed && collapsedEvents.front().state.collapsed,
                              "thread collapse did not emit once on its semantic TreeItem");
            events.clear();
            rootItem->setExpanded(false);
            QApplication::processEvents();
            passed &= require(events.events(rootId, QAccessible::StateChanged).isEmpty(),
                              "an identical collapsed state emitted accessibility work");
            rootActions->doAction(QAccessibleActionInterface::toggleAction());
            QApplication::processEvents();
            events.clear();
            rootItem->setExpanded(true);
            QApplication::processEvents();
            passed &= require(events.events(rootId, QAccessible::StateChanged).isEmpty(),
                              "an identical expanded state emitted accessibility work");

            tree->setFocus(Qt::OtherFocusReason);
            QApplication::processEvents();
            events.clear();
            passed &= require(!selection->select(childAccessible), "the root selection interface accepted a nested item");
            childActions->doAction(QAccessibleActionInterface::pressAction());
            QApplication::processEvents();
            const auto selectedChild = events.events(childId, QAccessible::SelectionAdd);
            const auto deselectedRoot = events.events(rootId, QAccessible::SelectionRemove);
            int addOrder = -1;
            int removeOrder = -1;
            for (qsizetype event = 0; event < events.all().size(); ++event) {
                const auto& record = events.all().at(event);
                if (record.target == childId && record.type == QAccessible::SelectionAdd)
                    addOrder = static_cast<int>(event);
                if (record.target == rootId && record.type == QAccessible::SelectionRemove)
                    removeOrder = static_cast<int>(event);
            }
            passed &= require(tree->currentItem() == childItem && childAccessible->state().selected && childAccessible->state().focused &&
                                  selection->selectedItemCount() == 0 && selection->selectedItems().isEmpty() &&
                                  selectedChild.size() == 1 && deselectedRoot.size() == 1 && addOrder >= 0 && removeOrder > addOrder &&
                                  events.events(childId, QAccessible::Focus).size() == 1 &&
                                  std::ranges::none_of(events.all(),
                                                       [](const auto& event) {
                                                           return event.target == 0 && (event.type == QAccessible::SelectionAdd ||
                                                                                        event.type == QAccessible::SelectionRemove ||
                                                                                        event.type == QAccessible::Focus);
                                                       }),
                              "accessible focus and selection did not emit once on the "
                              "semantic items");

            events.clear();
            childActions->doAction(QAccessibleActionInterface::pressAction());
            QApplication::processEvents();
            passed &= require(events.events(childId).isEmpty(), "reselecting the current Thread item emitted a semantic event");

            events.clear();
            childItem->setSelected(false);
            passed &= require(tree->currentItem() == childItem && !childAccessible->state().selected && childAccessible->state().focused,
                              "native unselect discarded or hid keyboard focus");
            QApplication::processEvents();
            const auto unselectedChild = events.events(childId, QAccessible::SelectionRemove);
            passed &= require(unselectedChild.size() == 1 && !unselectedChild.front().state.selected,
                              "accessible unselect did not notify its semantic item");
            const QRect focusedRow = tree->visualItemRect(childItem);
            const auto closestFocusColor = [&focusedRow](const QImage& image) {
                const QColor expected(QString::fromLatin1(UiStyle::threadFocusBorder));
                int result = 3 * 255;
                for (int x = 0; x <= 2; ++x)
                    for (int y = focusedRow.top() + 12; y <= focusedRow.bottom() - 12; ++y) {
                        const qreal dpr = image.devicePixelRatio();
                        const QColor actual = image.pixelColor(qRound(x * dpr), qRound(y * dpr));
                        result = std::min(result,
                                          std::abs(actual.red() - expected.red()) + std::abs(actual.green() - expected.green()) +
                                              std::abs(actual.blue() - expected.blue()));
                    }
                return result;
            };
            const QImage focused = tree->viewport()->grab().toImage();
            tree->clearFocus();
            QApplication::processEvents();
            const QImage unfocused = tree->viewport()->grab().toImage();
            const int focusedDistance = closestFocusColor(focused);
            const int unfocusedDistance = closestFocusColor(unfocused);
            passed &= require(focusedDistance <= 20 && focusedDistance + 20 < unfocusedDistance,
                              "unselected keyboard focus lacks its tokenized outline");
            events.clear();
            childActions->doAction(QAccessibleActionInterface::setFocusAction());
            QApplication::processEvents();
            passed &= require(tree->hasFocus() && childItem->isSelected() && events.events(treeId, QAccessible::Focus).size() == 1 &&
                                  events.events(childId, QAccessible::Focus).isEmpty() && treeAccessible->focusChild() == childAccessible &&
                                  events.events(childId, QAccessible::SelectionAdd).size() == 1,
                              "native tree focus did not resolve to its unchanged current item");
            events.clear();
            childActions->doAction(QAccessibleActionInterface::setFocusAction());
            QApplication::processEvents();
            passed &= require(events.events(treeId).isEmpty() && events.events(childId).isEmpty(),
                              "refocusing the current Thread item emitted semantic work");

            events.clear();
            snapshot.selectedThreadId = child.id;
            snapshot.roots.front().title = "Renamed accessible root";
            snapshot.roots.front().cwd = "/renamed/workspace";
            pane.refresh(snapshot);
            QApplication::processEvents();
            passed &= require(events.events(rootId, QAccessible::NameChanged).size() == 1 &&
                                  events.events(rootId, QAccessible::DescriptionChanged).size() == 1 &&
                                  events.events(childId, QAccessible::DescriptionChanged).size() == 1 &&
                                  rootAccessible->text(QAccessible::Name) == QStringLiteral("Renamed accessible root"),
                              "Thread presentation mutation did not notify its retained semantic item");
            events.clear();
            pane.refresh(snapshot);
            QApplication::processEvents();
            passed &= require(events.events(rootId, QAccessible::NameChanged).isEmpty() &&
                                  events.events(rootId, QAccessible::DescriptionChanged).isEmpty() &&
                                  events.events(childId, QAccessible::DescriptionChanged).isEmpty(),
                              "an identical Thread snapshot emitted accessibility changes");
            events.clear();
            snapshot.roots.front().pending = 1;
            pane.refresh(snapshot);
            QApplication::processEvents();
            passed &= require(events.events(rootId, QAccessible::NameChanged).size() == 1 &&
                                  events.events(rootId, QAccessible::DescriptionChanged).size() == 1 &&
                                  events.events(childId, QAccessible::DescriptionChanged).size() == 1,
                              "a pending-derived parent name did not notify its retained subtree once");
            events.clear();
            pane.refresh(snapshot);
            QApplication::processEvents();
            passed &= require(events.events(rootId, QAccessible::NameChanged).isEmpty() &&
                                  events.events(rootId, QAccessible::DescriptionChanged).isEmpty() &&
                                  events.events(childId, QAccessible::DescriptionChanged).isEmpty(),
                              "an identical pending Thread snapshot emitted accessibility changes");

            events.clear();
            snapshot.selectedThreadId = root.id;
            pane.refresh(snapshot);
            QApplication::processEvents();
            const auto rootSelection = events.events(rootId, QAccessible::SelectionAdd);
            const auto childDeselection = events.events(childId, QAccessible::SelectionRemove);
            passed &= require(rootSelection.size() == 1 && childDeselection.size() == 1 &&
                                  events.events(rootId, QAccessible::Focus).size() == 1 && rootSelection.front().state.selected &&
                                  !childDeselection.front().state.selected,
                              "snapshot selection did not publish the final semantic replacement");
            events.clear();
            pane.refresh(snapshot);
            QApplication::processEvents();
            passed &= require(events.events(rootId).isEmpty() && events.events(childId).isEmpty(),
                              "an identical snapshot selection emitted semantic work");
            events.clear();
            snapshot.selectedThreadId = child.id;
            pane.refresh(snapshot);
            QApplication::processEvents();
            passed &= require(events.events(childId, QAccessible::SelectionAdd).size() == 1 &&
                                  events.events(rootId, QAccessible::SelectionRemove).size() == 1 &&
                                  events.events(childId, QAccessible::Focus).size() == 1,
                              "reverse snapshot selection did not publish the semantic replacement");

            tree->setEnabled(false);
            rootActions->doAction(QAccessibleActionInterface::toggleAction());
            passed &= require(rootItem->isExpanded() && !selection->unselect(childAccessible) && childItem->isSelected(),
                              "disabled accessibility actions mutated the tree");
            tree->setEnabled(true);
            tree->clearSelection();
            pane.hide();
            QApplication::processEvents();
            passed &=
                require(rootAccessible->state().invisible && childAccessible->state().invisible && !childAccessible->state().focused &&
                            childActions->actionNames().isEmpty() && treeAccessible->focusChild() == nullptr &&
                            rootAccessible->rect().isEmpty() && childAccessible->rect().isEmpty(),
                        "hidden thread items retained visible accessibility bounds");
            passed &= require(!selection->unselect(childAccessible) && !selection->select(childAccessible),
                              "a hidden nested thread entered root selection semantics");
            childActions->doAction(QAccessibleActionInterface::pressAction());
            passed &= require(!childItem->isSelected(), "a hidden thread accepted an accessible press");

            events.clear();
            ui::ThreadListRow reparentedChild = snapshot.roots.front().children.front();
            reparentedChild.title = "Reparented accessible child";
            reparentedChild.cwd = "/reparented/workspace";
            reparentedChild.status = nodegraph::NodeStatus::Completed;
            snapshot.roots.front().children.clear();
            snapshot.roots.push_back(reparentedChild);
            pane.refresh(snapshot);
            QApplication::processEvents();
            passed &=
                require(QAccessible::accessibleInterface(childId) == childAccessible && childAccessible->parent() == treeAccessible &&
                            events.events(childId, QAccessible::ParentChanged).size() == 1 &&
                            events.events(childId, QAccessible::NameChanged).size() == 1 &&
                            events.events(childId, QAccessible::DescriptionChanged).size() == 1 &&
                            events.events(rootId, QAccessible::StateChanged).size() == 1 &&
                            events.events(rootId, QAccessible::StateChanged).front().changedStates.expandable &&
                            events.events(rootId, QAccessible::StateChanged).front().changedStates.expanded &&
                            !events.events(rootId, QAccessible::StateChanged).front().changedStates.collapsed &&
                            !rootAccessible->state().expandable && !rootAccessible->state().expanded && !rootAccessible->state().collapsed,
                        "Thread reparenting did not preserve and notify the semantic item");
            events.clear();
            snapshot.selectedThreadId = root.id;
            snapshot.roots.pop_back();
            pane.refresh(snapshot);
            QApplication::processEvents();
            passed &= require(events.events(childId, QAccessible::ObjectDestroyed).size() == 1 &&
                                  QAccessible::accessibleInterface(childId) == nullptr,
                              "Thread retirement did not destroy the exact semantic interface once");
            events.clear();
            pane.refresh(snapshot);
            QApplication::processEvents();
            passed &= require(events.events(childId, QAccessible::ObjectDestroyed).isEmpty(),
                              "an identical retired Thread snapshot repeated destruction");
            return passed;
#endif
        }

        bool presentationLifetimeFollowsExactThreadIncarnation() {
            nodegraph::NodeGraph graph;
            nodegraph::NodeRef runtime;
            nodegraph::NodeRef firstRoot;
            nodegraph::NodeRef firstChild;
            {
                auto write = graph.write();
                runtime = write.upsert({nodegraph::NodeKind::Runtime, "runtime"});
                nodegraph::NodeState connectionState;
                connectionState.status = nodegraph::NodeStatus::Connected;
                connectionState.fields = {{"providerState", "ready"}, {"role", "controller"}};
                static_cast<void>(write.upsert({nodegraph::NodeKind::Connection, "connection"}, std::move(connectionState)));
                nodegraph::NodeState rootState;
                rootState.fields.emplace("name", "Stable root");
                firstRoot = write.upsert({nodegraph::NodeKind::Thread, "stable-root"}, std::move(rootState));
                nodegraph::NodeState childState;
                childState.fields.emplace("name", "Stable child");
                firstChild = write.upsert({nodegraph::NodeKind::Thread, "stable-child"}, std::move(childState));
                write.relate(runtime, nodegraph::RelationKind::RootThread, firstRoot);
                write.relate(firstRoot, nodegraph::RelationKind::AgentChildThread, firstChild);
                static_cast<void>(write.finish());
            }

            ui::NodeGraphUiAdapter adapter(graph);
            auto first = adapter.threads(firstRoot);
            if (!require(first && first->roots.size() == 1 && first->roots.front().children.size() == 1 &&
                             first->roots.front().target == firstRoot && first->roots.front().children.front().target == firstChild &&
                             !first->roots.front().presentationKey.empty() &&
                             !first->roots.front().children.front().presentationKey.empty(),
                         "the first exact thread incarnation was not projected"))
                return false;
            const std::string firstRootKey = first->roots.front().presentationKey;
            const std::string firstChildKey = first->roots.front().children.front().presentationKey;

            middle::ThreadPane pane;
            pane.resize(320, 500);
            pane.setSortCriterion(middle::ThreadPane::SortCriterion::Alphanumeric);
            nodegraph::NodeRef reloaded;
            nodegraph::NodeRef selected;
            middle::ThreadPane::Actions actions;
            actions.select = [&](const nodegraph::NodeRef& target) {
                selected = target;
            };
            actions.reload = [&](const nodegraph::NodeRef& target) {
                reloaded = target;
            };
            pane.setActions(std::move(actions));
            pane.refresh(*first);
            pane.show();
            QApplication::processEvents();

            QTreeWidget* tree = threadTree(pane);
            QTreeWidgetItem* firstRootItem = threadItem(tree, "stable-root");
            QTreeWidgetItem* firstChildItem = threadItem(tree, "stable-child");
            if (firstRootItem) {
                firstRootItem->setExpanded(false);
            }
            if (!require(tree && tree->topLevelItemCount() == 1 && firstRootItem && firstRootItem->childCount() == 1 && firstChildItem &&
                             firstChildItem->parent() == firstRootItem && !firstRootItem->isExpanded(),
                         "the first incarnation did not render as one collapsed tree"))
                return false;
            tree->setCurrentItem(firstRootItem);
            QKeyEvent expand(QEvent::KeyPress, Qt::Key_Right, Qt::NoModifier);
            QApplication::sendEvent(tree, &expand);
            QApplication::processEvents();
            if (!require(firstRootItem->isExpanded(), "native tree navigation did not expand the hierarchy"))
                return false;
            const QPersistentModelIndex firstRootIndex(tree->indexFromItem(firstRootItem));
            QAccessibleInterface* treeAccessible = QAccessible::queryAccessibleInterface(tree);
            QAccessibleInterface* firstAccessible = treeAccessible ? treeAccessible->child(0) : nullptr;
            const QAccessible::Id firstAccessibleId = firstAccessible ? QAccessible::uniqueId(firstAccessible) : 0;

            const auto openContextMenu = [&]() -> QMenu* {
                const QPoint position = tree->visualItemRect(tree->topLevelItem(0)).center();
                QMetaObject::invokeMethod(tree, "customContextMenuRequested", Qt::DirectConnection, Q_ARG(QPoint, position));
                QApplication::processEvents();
                for (QMenu* menu : pane.findChildren<QMenu*>()) {
                    if (!menu->isVisible())
                        continue;
                    for (QAction* action : menu->actions())
                        if (action && action->text() == QStringLiteral("Reload"))
                            return menu;
                }
                return nullptr;
            };
            QPointer<QMenu> firstMenu = openContextMenu();
            QPointer<QAction> firstReload;
            if (firstMenu)
                for (QAction* action : firstMenu->actions())
                    if (action && action->text() == QStringLiteral("Reload")) {
                        firstReload = action;
                        break;
                    }
            if (!require(firstMenu && firstMenu->isVisible() && firstReload && firstReload->isEnabled(),
                         "the first incarnation did not own its visible Reload menu"))
                return false;

            ui::ThreadListSnapshot unavailable = *first;
            unavailable.providerReady = false;
            unavailable.canControl = false;
            pane.refresh(unavailable);
            QApplication::processEvents();
            if (!require(!firstMenu || !firstMenu->isVisible(),
                         "a capability transition left stale enabled menu actions "
                         "visible"))
                return false;
            pane.refresh(*first);
            QApplication::processEvents();
            firstMenu = openContextMenu();
            firstReload = nullptr;
            if (firstMenu)
                for (QAction* action : firstMenu->actions())
                    if (action && action->text() == QStringLiteral("Reload")) {
                        firstReload = action;
                        break;
                    }
            if (!require(firstMenu && firstReload && firstReload->isEnabled(),
                         "the restored capability snapshot did not produce a fresh "
                         "exact menu"))
                return false;

            {
                const std::array<nodegraph::NodeRef, 2> oldThreads{firstRoot, firstChild};
                auto write = graph.write();
                write.removeMany(oldThreads);
                static_cast<void>(write.finish());
            }
            nodegraph::NodeRef secondRoot;
            nodegraph::NodeRef secondChild;
            {
                auto write = graph.write();
                nodegraph::NodeState rootState;
                rootState.fields.emplace("name", "Stable root");
                secondRoot = write.upsert({nodegraph::NodeKind::Thread, "stable-root"}, std::move(rootState));
                nodegraph::NodeState childState;
                childState.fields.emplace("name", "Stable child");
                secondChild = write.upsert({nodegraph::NodeKind::Thread, "stable-child"}, std::move(childState));
                write.relate(runtime, nodegraph::RelationKind::RootThread, secondRoot);
                write.relate(secondRoot, nodegraph::RelationKind::AgentChildThread, secondChild);
                static_cast<void>(write.finish());
            }
            auto second = adapter.threads(secondRoot);
            if (!require(second && second->roots.size() == 1 && second->roots.front().children.size() == 1 &&
                             second->roots.front().target == secondRoot && second->roots.front().children.front().target == secondChild &&
                             second->roots.front().presentationKey != firstRootKey &&
                             second->roots.front().children.front().presentationKey != firstChildKey,
                         "same canonical IDs reused the retired presentation lifetime"))
                return false;

            tree->setCurrentItem(firstChildItem);
            QApplication::processEvents();
            if (!require(selected == firstChild && selected != secondChild && pane.visiblySelectedThread() &&
                             pane.visiblySelectedThread()->target == firstChild,
                         "a stale visible selection retargeted the replacement child"))
                return false;
            tree->setCurrentItem(firstRootItem);
            QApplication::processEvents();
            if (!require(pane.visiblySelectedThread() && pane.visiblySelectedThread()->target == firstRoot,
                         "the visible row lost its exact pre-refresh target"))
                return false;
            firstReload->trigger();
            if (!require(reloaded == firstRoot && reloaded != secondRoot, "a delayed row action retargeted the replacement incarnation"))
                return false;
            QPointer<QMenu> staleMenu = openContextMenu();
            ui::ThreadListRow forgedStaleDelta = first->roots.front();
            forgedStaleDelta.target = secondRoot;
            if (!require(!pane.applyRowPresentation(forgedStaleDelta), "an incremental row update accepted a stale exact target"))
                return false;

            pane.refresh(*second);
            QApplication::processEvents();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            QApplication::processEvents();
            QTreeWidgetItem* secondItem = threadItem(tree, "stable-root");
            QAccessibleInterface* secondAccessible = treeAccessible ? treeAccessible->child(0) : nullptr;
            bool result =
                require(tree->topLevelItemCount() == 1 && secondItem && secondItem->childCount() == 1 && secondItem->isExpanded(),
                        "the replacement incarnation did not use initially expanded hierarchy") &&
                require(!firstRootIndex.isValid() && (!firstAccessibleId || !QAccessible::accessibleInterface(firstAccessibleId)),
                        "the replacement incarnation retained retired model or "
                        "accessibility identity") &&
                require(staleMenu.isNull() || !staleMenu->isVisible(), "the replacement incarnation retained the retired context menu") &&
                require(pane.visiblySelectedThread() && pane.visiblySelectedThread()->target == secondRoot &&
                            pane.currentSortCriterion() == middle::ThreadPane::SortCriterion::Alphanumeric,
                        "reincarnation lost canonical navigation or global sorting") &&
                require(secondAccessible && secondAccessible->role() == QAccessible::TreeItem &&
                            secondAccessible->parent() == treeAccessible && secondAccessible->state().expandable &&
                            secondAccessible->state().expanded,
                        "the fresh hierarchy did not expose nested expanded "
                        "accessibility");

            const auto selectedSecond = adapter.threads(secondChild);
            if (!require(selectedSecond.has_value(), "the selected replacement child was not projected"))
                return false;
            pane.refresh(*selectedSecond);
            QApplication::processEvents();
            result &= require(secondItem->isExpanded() && threadItem(tree, "stable-child") && pane.visiblySelectedThread() &&
                                  pane.visiblySelectedThread()->target == secondChild,
                              "selecting a child did not expand its current ancestors");

            {
                const std::array<nodegraph::NodeRef, 2> oldThreads{secondRoot, secondChild};
                auto write = graph.write();
                write.removeMany(oldThreads);
                static_cast<void>(write.finish());
            }
            nodegraph::NodeRef thirdRoot;
            nodegraph::NodeRef thirdChild;
            {
                auto write = graph.write();
                nodegraph::NodeState rootState;
                rootState.fields.emplace("name", "Stable root");
                thirdRoot = write.upsert({nodegraph::NodeKind::Thread, "stable-root"}, std::move(rootState));
                nodegraph::NodeState childState;
                childState.fields.emplace("name", "Stable child");
                thirdChild = write.upsert({nodegraph::NodeKind::Thread, "stable-child"}, std::move(childState));
                write.relate(runtime, nodegraph::RelationKind::RootThread, thirdRoot);
                write.relate(thirdRoot, nodegraph::RelationKind::AgentChildThread, thirdChild);
                static_cast<void>(write.finish());
            }
            const auto third = adapter.threads(thirdChild);
            if (!require(third && third->roots.size() == 1 && third->roots.front().children.size() == 1,
                         "the second replacement tree was not projected"))
                return false;
            pane.refresh(*third);
            QApplication::processEvents();
            result &= require(
                third && third->roots.front().presentationKey != second->roots.front().presentationKey &&
                    third->roots.front().children.front().presentationKey != second->roots.front().children.front().presentationKey &&
                    tree->topLevelItemCount() == 1 && tree->topLevelItem(0)->isExpanded() && tree->topLevelItem(0)->childCount() == 1 &&
                    pane.visiblySelectedThread() && pane.visiblySelectedThread()->target == thirdChild,
                "a reincarnated selected child did not expand only its new ancestor");
            return result;
        }

        bool sortingAndPromptAnimationAreFixed() {
            AnimationDurationStyle normalMotion(100);
            middle::ThreadPane pane;
            pane.resize(300, 500);
            ui::ThreadListSnapshot snapshot;
            ui::ThreadListRow older;
            older.id = "older";
            older.presentationKey = older.id;
            older.title = "20 tasks";
            older.createdAt = 500;
            older.updatedAt = 900;
            older.recencyAt = 10;
            ui::ThreadListRow recent;
            recent.id = "recent";
            recent.presentationKey = recent.id;
            recent.title = "Alpha";
            recent.createdAt = 1;
            recent.updatedAt = 2;
            recent.recencyAt = 30;
            ui::ThreadListRow missing;
            missing.id = "missing";
            missing.presentationKey = missing.id;
            missing.title = "2 tasks";
            snapshot.roots = {older, recent, missing};

            pane.refresh(snapshot);
            pane.show();
            QApplication::processEvents();
            QTreeWidget* tree = threadTree(pane);
            if (tree)
                tree->setStyle(&normalMotion);
            auto* sortButton = pane.findChild<QToolButton*>(QStringLiteral("threadSortButton"));
            if (!require(tree && tree->topLevelItemCount() == 3, "thread tree missing") ||
                !require(sortButton && sortButton->menu(), "thread sort control missing") ||
                !require(tree->topLevelItem(0)->data(0, Qt::UserRole).toString() == QStringLiteral("recent"),
                         "thread rows are not ordered by recencyAt newest first"))
                return false;
            if (!require(tree->topLevelItem(0)->toolTip(0).contains(QStringLiteral("Recent turn:")) &&
                             tree->topLevelItem(0)->toolTip(0).contains(QStringLiteral("Created:")),
                         "thread hover omits provider recent-turn or creation time"))
                return false;

            QStringList sortLabels;
            for (QAction* action : sortButton->menu()->actions())
                sortLabels.push_back(action->text());
            if (!require(sortLabels == QStringList{QStringLiteral("Alphanumeric"),
                                                   QStringLiteral("Created"),
                                                   QStringLiteral("Recent"),
                                                   QStringLiteral("Section order")},
                         "thread sort menu does not expose the four supported contracts"))
                return false;

            pane.setSortCriterion(middle::ThreadPane::SortCriterion::Alphanumeric);
            QApplication::processEvents();
            if (!require(tree->topLevelItem(0)->data(0, Qt::UserRole).toString() == QStringLiteral("missing"),
                         "alphanumeric order is not numeric-aware") ||
                !require(tree->topLevelItem(1)->data(0, Qt::UserRole).toString() == QStringLiteral("older"),
                         "alphanumeric order did not place 20 after 2") ||
                !require(tree->topLevelItem(2)->data(0, Qt::UserRole).toString() == QStringLiteral("recent"),
                         "alphanumeric order did not place letters after numeric titles"))
                return false;

            pane.setSortCriterion(middle::ThreadPane::SortCriterion::Created);
            QApplication::processEvents();
            if (!require(tree->topLevelItem(0)->data(0, Qt::UserRole).toString() == QStringLiteral("older"),
                         "Created order is not newest first") ||
                !require(tree->topLevelItem(1)->data(0, Qt::UserRole).toString() == QStringLiteral("recent"),
                         "Created order did not keep older dated rows before missing") ||
                !require(tree->topLevelItem(2)->data(0, Qt::UserRole).toString() == QStringLiteral("missing"),
                         "Created order did not put missing timestamps last"))
                return false;

            pane.setSortCriterion(middle::ThreadPane::SortCriterion::Recency);
            QApplication::processEvents();

            snapshot.roots[0].recencyAt = 31;
            snapshot.roots[0].awaitingPromptConversation = true;
            snapshot.roots[0].pendingPromptAdmittedAtMs = QDateTime::currentMSecsSinceEpoch() - 1500;
            pane.refresh(snapshot);
            QApplication::processEvents();
            auto* animation = pane.findChild<QTimer*>(QStringLiteral("optimisticThreadAnimation"));
            QTreeWidgetItem* promoted = tree->topLevelItem(0);
            QAccessibleInterface* promotedAccessible = threadAccessible(tree, promoted);
            if (!require(promoted->data(0, Qt::UserRole).toString() == QStringLiteral("older"),
                         "new turn admission did not promote its thread") ||
                !require(promotedAccessible && promotedAccessible->text(QAccessible::Name) == QStringLiteral("20 tasks"),
                         "promotion substituted a canonical ID for the chosen name") ||
                !require(animation && animation->isActive(), "thread-card animation did not follow the pending prompt"))
                return false;

            snapshot.roots[1].status = nodegraph::NodeStatus::Running;
            pane.refresh(snapshot);
            QApplication::processEvents();
            if (!require(animation->isActive(), "unrelated thread traffic stopped pending prompt animation"))
                return false;

            pane.hide();
            if (!require(!animation->isActive(), "hiding the thread pane retained animation work"))
                return false;
            pane.show();
            QApplication::processEvents();
            if (!require(animation->isActive(), "showing the thread pane did not resume visible animation"))
                return false;

            snapshot.roots[0].awaitingPromptConversation = false;
            snapshot.roots[0].pendingPromptAdmittedAtMs.reset();
            pane.refresh(snapshot);
            QApplication::processEvents();
            return require(!animation->isActive(), "prompt acknowledgement did not stop thread-card animation") &&
                   require(tree->topLevelItem(0) == promoted && promotedAccessible && promotedAccessible->isValid() &&
                               promotedAccessible->text(QAccessible::Name) == QStringLiteral("20 tasks"),
                           "prompt acknowledgement changed the chosen name");
        }

        bool reducedMotionStopsThreadFeedbackAtTheStyleBoundary() {
            ui::ThreadListRow row;
            row.id = "reduced-motion-thread";
            row.presentationKey = row.id;
            row.title = "Reduced motion";
            row.cwd = "/workspace";
            row.awaitingPromptConversation = true;
            row.pendingPromptAdmittedAtMs = QDateTime::currentMSecsSinceEpoch() - 1500;
            ui::ThreadListSnapshot snapshot;
            snapshot.roots.push_back(row);

            AnimationDurationStyle normalMotion(100);
            AnimationDurationStyle reducedMotion(0);
            middle::ThreadPane pane;
            pane.resize(320, 240);
            if (QTreeWidget* tree = threadTree(pane))
                tree->setStyle(&normalMotion);
            pane.refresh(snapshot);
            pane.show();
            QApplication::processEvents();
            QTreeWidget* tree = threadTree(pane);
            auto* animation = pane.findChild<QTimer*>(QStringLiteral("optimisticThreadAnimation"));
            bool result = require(animation && animation->isActive(), "normal motion did not start visible thread feedback");

            if (tree)
                tree->setStyle(&reducedMotion);
            QElapsedTimer stopped;
            stopped.start();
            while (animation && animation->isActive() && stopped.elapsed() < 100) {
                QApplication::processEvents(QEventLoop::AllEvents, 10);
                QThread::msleep(1);
            }
            const QImage staticFrame = tree ? tree->viewport()->grab().toImage() : QImage{};
            QElapsedTimer stable;
            stable.start();
            while (stable.elapsed() < 110) {
                QApplication::processEvents(QEventLoop::AllEvents, 10);
                QThread::msleep(1);
            }
            result &= require(tree && animation && !animation->isActive() && tree->viewport()->grab().toImage() == staticFrame,
                              "reduced motion did not stop thread feedback at the style boundary");

            if (tree)
                tree->setStyle(&normalMotion);
            QApplication::processEvents();
            result &= require(animation && animation->isActive(), "restoring motion did not resume visible thread feedback");
            return result;
        }

        int colorDistance(const QColor& left, const QColor& right) {
            return std::abs(left.red() - right.red()) + std::abs(left.green() - right.green()) + std::abs(left.blue() - right.blue());
        }

        QColor logicalPixel(const QImage& image, QPoint point) {
            const qreal dpr = image.devicePixelRatio();
            point = QPoint(qRound(point.x() * dpr), qRound(point.y() * dpr));
            return image.rect().contains(point) ? image.pixelColor(point) : QColor{};
        }

        bool projectBodiesCapVisibleRows() {
            bool passed = true;
            nodegraph::NodeGraph graph;
            std::vector<nodegraph::NodeRef> targets;
            {
                auto write = graph.write();
                for (int index = 0; index < 20; ++index) {
                    targets.push_back(write.upsert({nodegraph::NodeKind::Thread, "cap-" + std::to_string(index)}));
                }
                static_cast<void>(write.finish());
            }
            for (const auto& [width, points] : std::array{std::pair{260, 10}, std::pair{440, 10}, std::pair{260, 16}, std::pair{440, 16}}) {
                middle::ThreadPane pane;
                auto font = pane.font();
                font.setPointSize(points);
                pane.setFont(font);
                pane.resize(width, 800);
                ui::ThreadListRow large;
                large.kind = ui::ThreadRowKind::Project;
                large.id = large.presentationKey = "cap-large";
                large.title = "Large project";
                ui::ThreadListRow section;
                section.kind = ui::ThreadRowKind::Section;
                section.id = section.presentationKey = "cap-section";
                section.title = "Section counts as one row";
                for (int index = 0; index < 20; ++index) {
                    section.children.push_back(localDraft(
                        "cap-" + std::to_string(index), "cap-" + std::to_string(index), "Thread " + std::to_string(index), "/workspace"));
                    section.children.back().target = targets[index];
                }
                ui::ThreadListRow page;
                page.kind = ui::ThreadRowKind::Page;
                page.id = page.presentationKey = "cap-page";
                page.title = "Load more";
                page.query = {{"method", "thread/list"}, {"parameters", {{"projectId", "cap-large"}}}};
                section.children.push_back(page);
                large.children = {section};
                int pagesRequested = 0;
                int selections = 0;
                nodegraph::NodeRef archived;
                middle::ThreadPane::Actions actions;
                actions.select = [&](const nodegraph::NodeRef&) {
                    ++selections;
                };
                actions.toggleArchive = [&](const nodegraph::NodeRef& target) {
                    archived = target;
                };
                actions.browse = [&](const nlohmann::json&) {
                    ++pagesRequested;
                };
                pane.setActions(std::move(actions));
                ui::ThreadListRow small = large;
                small.id = small.presentationKey = "cap-small";
                small.title = "Small project";
                small.children = {localDraft("small-1", "small-1", "First", "/workspace"),
                                  localDraft("small-2", "small-2", "Second", "/workspace")};
                ui::ThreadListSnapshot snapshot;
                snapshot.providerReady = true;
                snapshot.canControl = true;
                snapshot.roots = {large, small};
                for (int index = 0; index < 15; ++index) {
                    ui::ThreadListRow empty;
                    empty.kind = ui::ThreadRowKind::Project;
                    empty.id = empty.presentationKey = "zz-empty-" + std::to_string(index);
                    empty.title = "Empty project " + std::to_string(index);
                    snapshot.roots.push_back(empty);
                }
                pane.refresh(snapshot);
                pane.show();
                auto* tree = threadTree(pane);
                tree->expandAll();
                threadItem(tree, "cap-section")->setExpanded(true);
                QApplication::processEvents();
                QTreeView* largeBody = nullptr;
                QTreeView* smallBody = nullptr;
                for (auto* body : pane.findChildren<QTreeView*>("projectThreadBody")) {
                    if (body->rootIndex().data(Qt::UserRole).toString() == "cap-large") {
                        largeBody = body;
                    }
                    if (body->rootIndex().data(Qt::UserRole).toString() == "cap-small") {
                        smallBody = body;
                    }
                }
                passed &= require(largeBody && smallBody, "expanded projects have native body viewports");
                if (largeBody && smallBody) {
                    auto* group = threadItem(tree, "cap-large");
                    auto* sectionItem = threadItem(tree, "cap-section");
                    const auto sectionIndex = tree->indexFromItem(sectionItem);
                    const int rowHeight = largeBody->visualRect(sectionIndex).height();
                    passed &= require(largeBody->viewport()->height() == 8 * rowHeight && smallBody->viewport()->height() == 2 * rowHeight,
                                      "eight physical rows include section headings, while small projects shrink");
                    passed &= require(largeBody->model() == tree->model() && largeBody->selectionModel() == tree->selectionModel() &&
                                          largeBody->itemDelegate() == tree->itemDelegate(),
                                      "project bodies reuse the authoritative model, selection and row renderer");
                    passed &= require(pagesRequested == 0, "a page beyond the eight visible rows is not requested early");
                    const QRect headerBefore = tree->visualItemRect(group);
                    const QPoint wheelPoint(80, 60);
                    QWheelEvent wheel(QPointF(wheelPoint),
                                      largeBody->viewport()->mapToGlobal(wheelPoint),
                                      QPoint{},
                                      QPoint(0, -120),
                                      Qt::NoButton,
                                      Qt::NoModifier,
                                      Qt::NoScrollPhase,
                                      false);
                    QApplication::sendEvent(largeBody->viewport(), &wheel);
                    QApplication::processEvents();
                    passed &= require(largeBody->verticalScrollBar()->value() > 0 && tree->visualItemRect(group) == headerBefore,
                                      "wheel input scrolls the actual project body while its heading stays fixed");
                    largeBody->verticalScrollBar()->setValue(0);
                    auto* last = threadItem(tree, "cap-19");
                    const auto lastIndex = tree->indexFromItem(last);
                    auto* accessible = threadAccessible(tree, last);
                    const auto identity = accessible ? QAccessible::uniqueId(accessible) : 0;
                    largeBody->scrollTo(lastIndex);
                    QApplication::processEvents();
                    click(largeBody->viewport(), largeBody->visualRect(lastIndex).center());
                    passed &= require(tree->currentItem() == last && tree->visualItemRect(group) == headerBefore &&
                                          smallBody->verticalScrollBar()->value() == 0,
                                      "scrolling and selecting a late thread keeps project headings and other cards fixed");
                    passed &= require(accessible && !accessible->rect().isEmpty() && accessible->state().selected &&
                                          QAccessible::uniqueId(threadAccessible(tree, last)) == identity,
                                      "scrolled thread selection uses its visible accessible geometry and stable identity");
                    largeBody->setFocus();
                    auto* bodyAccessible = QAccessible::queryAccessibleInterface(largeBody);
                    passed &= require(bodyAccessible && bodyAccessible->focusChild() == accessible && accessible->state().focused,
                                      "native body focus resolves to the existing logical row accessible");
                    tree->verticalScrollBar()->setValue(2 * rowHeight);
                    QApplication::processEvents();
                    const int panelScrollBeforeContext = tree->verticalScrollBar()->value();
                    passed &= require(panelScrollBeforeContext > 0 && tree->visualItemRect(group).top() < 0,
                                      "the project heading is clipped above the panel before the context click");
                    const auto selectedBeforeContext = tree->selectionModel()->selectedRows();
                    const auto currentBeforeContext = tree->currentIndex();
                    const int selectionsBeforeContext = selections;
                    const int scrollBeforeContext = largeBody->verticalScrollBar()->value();
                    const QPoint contextPoint(80, std::max(4, -largeBody->geometry().top() + rowHeight / 2));
                    const QPoint contextGlobal = largeBody->viewport()->mapToGlobal(contextPoint);
                    const auto contextIndex = largeBody->indexAt(contextPoint);
                    const auto contextId = contextIndex.data(Qt::UserRole).toString().toStdString();
                    nodegraph::NodeRef expectedArchive;
                    {
                        auto read = graph.tryRead();
                        expectedArchive = read->find({nodegraph::NodeKind::Thread, contextId});
                    }
                    passed &= require(expectedArchive && contextIndex != lastIndex,
                                      "the pointer addresses a different older thread in the scrolled project");
                    QMouseEvent contextPress(QEvent::MouseButtonPress,
                                             QPointF(contextPoint),
                                             QPointF(contextPoint),
                                             largeBody->viewport()->mapToGlobal(contextPoint),
                                             Qt::RightButton,
                                             Qt::RightButton,
                                             Qt::NoModifier);
                    QApplication::sendEvent(largeBody->viewport(), &contextPress);
                    const QPoint releasePoint = largeBody->viewport()->mapFromGlobal(contextGlobal);
                    QMouseEvent contextRelease(QEvent::MouseButtonRelease,
                                               QPointF(releasePoint),
                                               QPointF(releasePoint),
                                               contextGlobal,
                                               Qt::RightButton,
                                               Qt::NoButton,
                                               Qt::NoModifier);
                    QApplication::sendEvent(largeBody->viewport(), &contextRelease);
                    QApplication::processEvents();
                    passed &= require(
                        tree->selectionModel()->selectedRows() == selectedBeforeContext && tree->currentIndex() == currentBeforeContext &&
                            selections == selectionsBeforeContext,
                        "a project-body context click preserves both current and selected thread without activating a conversation");
                    passed &= require(largeBody->verticalScrollBar()->value() == scrollBeforeContext &&
                                          tree->verticalScrollBar()->value() == panelScrollBeforeContext &&
                                          largeBody->indexAt(largeBody->viewport()->mapFromGlobal(contextGlobal)) == contextIndex,
                                      "a context click keeps the older thread under the pointer without moving the project viewport");
                    QContextMenuEvent contextEvent(
                        QContextMenuEvent::Mouse, largeBody->viewport()->mapFromGlobal(contextGlobal), contextGlobal);
                    QApplication::sendEvent(largeBody->viewport(), &contextEvent);
                    QApplication::processEvents();
                    QMenu* contextMenu = nullptr;
                    for (auto* menu : pane.findChildren<QMenu*>()) {
                        if (menu->isVisible()) {
                            contextMenu = menu;
                        }
                    }
                    passed &= require(contextMenu, "the scrolled project's native context menu opens");
                    if (contextMenu) {
                        QAction* archiveAction = nullptr;
                        for (auto* action : contextMenu->actions()) {
                            if (action->text() == "Archive") {
                                archiveAction = action;
                            }
                        }
                        passed &=
                            require(archiveAction && archiveAction->isEnabled(), "the older thread can be archived from its context menu");
                        if (archiveAction) {
                            archiveAction->trigger();
                        }
                        contextMenu->close();
                    }
                    passed &= require(archived == expectedArchive, "Archive targets the older thread originally right-clicked");
                    const int scrollBefore = largeBody->verticalScrollBar()->value();
                    pane.refresh(snapshot);
                    QApplication::processEvents();
                    passed &=
                        require(largeBody->verticalScrollBar()->value() == scrollBefore && tree->selectionModel()->isSelected(lastIndex),
                                "a semantic refresh preserves internal scroll and selection");
                    largeBody->setExpanded(sectionIndex, false);
                    QApplication::processEvents();
                    passed &= require(!sectionItem->isExpanded() && largeBody->viewport()->height() == rowHeight &&
                                          largeBody->verticalScrollBar()->maximum() == 0,
                                      "collapsing a section excludes descendants from the project height");
                    sectionItem->setExpanded(true);
                    QApplication::processEvents();
                    passed &= require(largeBody->isExpanded(sectionIndex) && largeBody->viewport()->height() == 8 * rowHeight,
                                      "the body projects authoritative expansion changes");
                    tree->setCurrentItem(group);
                    tree->setFocus();
                    QKeyEvent down(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);
                    QApplication::sendEvent(tree, &down);
                    passed &=
                        require(tree->currentItem() == sectionItem && largeBody->hasFocus(), "keyboard navigation enters the project body");
                    QKeyEvent up(QEvent::KeyPress, Qt::Key_Up, Qt::NoModifier);
                    QApplication::sendEvent(largeBody, &up);
                    passed &= require(tree->currentItem() == group && tree->hasFocus(),
                                      "keyboard navigation returns to the fixed project heading");
                    if (const auto path = qEnvironmentVariable("CODEXUI_CAP_SCREENSHOT_DIR"); !path.isEmpty()) {
                        passed &=
                            require(pane.grab().save(path + "/project-cap-" + QString::number(width) + "-font-" + QString::number(points) +
                                                     "-dpr-" + QString::number(pane.devicePixelRatioF()) + ".png"),
                                    "capped project screenshot saved");
                    }
                    largeBody->verticalScrollBar()->setValue(largeBody->verticalScrollBar()->maximum());
                    QApplication::processEvents();
                    passed &= require(pagesRequested == 1, "scrolling the project body to its page requests that page once");
                    const int retainedScroll = largeBody->verticalScrollBar()->value();
                    QPointer<QTreeView> retiredBody = largeBody;
                    tree->setFocus();
                    tree->verticalScrollBar()->setValue(tree->verticalScrollBar()->maximum());
                    QApplication::processEvents();
                    passed &= require(!retiredBody, "offscreen projects release their native body widgets");
                    tree->verticalScrollBar()->setValue(0);
                    QApplication::processEvents();
                    largeBody = nullptr;
                    for (auto* body : pane.findChildren<QTreeView*>("projectThreadBody")) {
                        if (body->rootIndex() == tree->indexFromItem(group)) {
                            largeBody = body;
                        }
                    }
                    passed &= require(largeBody && largeBody->verticalScrollBar()->value() == retainedScroll,
                                      "recreating a visible body restores its semantic project scroll position");
                    const QPoint labelPoint(100, tree->visualItemRect(group).top() + UiStyle::projectCardEdgePadding + 12);
                    QMouseEvent doubleClick(QEvent::MouseButtonDblClick,
                                            QPointF(labelPoint),
                                            QPointF(labelPoint),
                                            tree->viewport()->mapToGlobal(labelPoint),
                                            Qt::LeftButton,
                                            Qt::LeftButton,
                                            Qt::NoModifier);
                    QApplication::sendEvent(tree->viewport(), &doubleClick);
                    QApplication::processEvents();
                    passed &= require(!group->isExpanded(), "double-clicking a project label collapses its body");
                    group->setExpanded(false);
                    QApplication::processEvents();
                    passed &= require(!pane.findChild<QTreeView*>("projectThreadBody") ||
                                          pane.findChildren<QTreeView*>("projectThreadBody").size() == 1,
                                      "collapsing the project releases its body view");
                    passed &= require(tree->sizeHintForIndex(tree->indexFromItem(group)).height() == tree->visualItemRect(group).height() &&
                                          sectionItem->childCount() == 21,
                                      "collapse restores the complete one-line card without dropping threads");
                }
            }
            return passed;
        }

        bool projectGapsResizeOnlyTheUpperCard() {
            bool passed = true;
            const auto originalFont = QApplication::font();
            for (const auto& [width, points] : std::array{std::pair{260, 10}, std::pair{440, 10}, std::pair{260, 16}, std::pair{440, 16}}) {
                middle::ThreadPane pane;
                auto font = pane.font();
                font.setPointSize(points);
                qApp->setFont(font);
                pane.setFont(font);
                pane.resize(width, 900);
                pane.setStyleSheet(pane.styleSheet() + UiStyle::applicationStyleSheet());
                ui::ThreadListRow project;
                project.kind = ui::ThreadRowKind::Project;
                project.id = project.presentationKey = "resize-a";
                project.title = "Upper project — 日本語 and a long title";
                ui::ThreadListRow section;
                section.kind = ui::ThreadRowKind::Section;
                section.id = section.presentationKey = "resize-section";
                section.title = "Section";
                for (int row = 0; row < 14; ++row) {
                    section.children.push_back(localDraft("resize-member-" + std::to_string(row),
                                                          "resize-member-" + std::to_string(row),
                                                          "Thread " + std::to_string(row),
                                                          "/workspace"));
                }
                project.children = {section};
                ui::ThreadListRow lower = project;
                lower.id = lower.presentationKey = "resize-b";
                lower.title = "Lower project";
                lower.children = {localDraft("resize-lower", "resize-lower", "Lower thread", "/workspace"),
                                  localDraft("resize-lower-2", "resize-lower-2", "Another thread", "/workspace")};
                ui::ThreadListSnapshot snapshot;
                snapshot.serverIdentity = "resize-" + std::to_string(width) + "-" + std::to_string(points);
                snapshot.roots = {project, lower};
                for (int row = 0; row < 24; ++row) {
                    auto empty = project;
                    empty.id = empty.presentationKey = "resize-empty-" + std::to_string(row);
                    empty.title = "Empty project " + std::to_string(row);
                    empty.children.clear();
                    snapshot.roots.push_back(empty);
                }
                pane.refresh(snapshot);
                pane.show();
                auto* tree = threadTree(pane);
                tree->expandAll();
                QApplication::processEvents();
                auto* upper = threadItem(tree, project.id);
                auto* below = threadItem(tree, lower.id);
                auto* sectionItem = threadItem(tree, section.id);
                const auto bodyFor = [&](QTreeWidgetItem* item) {
                    QTreeView* result = nullptr;
                    for (auto* candidate : pane.findChildren<QTreeView*>("projectThreadBody")) {
                        if (candidate->rootIndex() == tree->indexFromItem(item)) {
                            result = candidate;
                        }
                    }
                    return result;
                };
                auto* body = bodyFor(upper);
                auto* lowerBody = bodyFor(below);
                passed &= require(body && lowerBody, "resize fixture exposes both native project bodies");
                if (body && lowerBody) {
                    const int rowHeight = body->visualRect(tree->indexFromItem(sectionItem)).height();
                    tree->setCurrentItem(threadItem(tree, "resize-lower"));
                    lowerBody->setFocus();
                    body->verticalScrollBar()->setValue(1);
                    QApplication::processEvents();
                    passed &= require(lowerBody->hasFocus(), "resize fixture starts with lower body focus");
                    auto* current = tree->currentItem();
                    const auto selected = tree->selectionModel()->selectedRows();
                    const auto accessibleId = QAccessible::uniqueId(threadAccessible(tree, upper));
                    const QRect original = tree->visualItemRect(upper);
                    const QRect lowerOriginal = tree->visualItemRect(below);
                    const QRect bodyOriginal = body->geometry();
                    const QRect lowerBodyOriginal = lowerBody->geometry();
                    const int widgetCount = pane.findChildren<QWidget*>().size();
                    const auto pointer =
                        [&](QEvent::Type type, QPoint global, Qt::MouseButton button, Qt::MouseButtons buttons, QWidget* target = nullptr) {
                            auto* viewport = target ? target : tree->viewport();
                            const QPoint local = viewport->mapFromGlobal(global);
                            QMouseEvent event(type, QPointF(local), QPointF(local), QPointF(global), button, buttons, Qt::NoModifier);
                            QApplication::sendEvent(viewport, &event);
                            QApplication::processEvents();
                        };
                    const auto capture = [&](const QString& state) {
                        const auto path = qEnvironmentVariable("CODEXUI_RESIZE_SCREENSHOT_DIR");
                        if (!path.isEmpty()) {
                            passed &=
                                require(pane.grab().save(path + "/resize-" + QString::number(width) + "-font-" + QString::number(points) +
                                                         "-dpr-" + QString::number(pane.devicePixelRatioF()) + "-" + state + ".png"),
                                        "project resize screenshot saved");
                        }
                    };
                    const QPoint start = tree->viewport()->mapToGlobal(QPoint(tree->viewport()->width() / 2, original.bottom()));
                    pointer(QEvent::MouseMove, start, Qt::NoButton, Qt::NoButton);
                    passed &=
                        require(tree->viewport()->cursor().shape() == Qt::SizeVerCursor, "project gap offers a vertical resize cursor");
                    capture("hover");
                    auto* rowViewport = lowerBody->viewport();
                    const QPoint rowPoint = lowerBody->visualRect(tree->indexFromItem(current)).center();
                    pointer(QEvent::MouseMove, rowViewport->mapToGlobal(rowPoint), Qt::NoButton, Qt::NoButton, rowViewport);
                    passed &= require(lowerBody->indexAt(rowPoint) == tree->indexFromItem(current) &&
                                          rowViewport->cursor().shape() == Qt::ArrowCursor,
                                      "moving directly from a resize gap to a thread row restores the arrow cursor");
                    pointer(QEvent::MouseButtonPress, start, Qt::LeftButton, Qt::LeftButton);
                    capture("pressed");
                    qint64 slowestMicros = 0;
                    for (const int delta : {-17, -41, 36}) {
                        QElapsedTimer timer;
                        timer.start();
                        pointer(QEvent::MouseMove, start + QPoint(0, delta), Qt::NoButton, Qt::LeftButton);
                        slowestMicros = std::max(slowestMicros, timer.nsecsElapsed() / 1000);
                        passed &= require(tree->visualItemRect(upper) == QRect(original.topLeft(), original.size() + QSize(0, delta)) &&
                                              body->geometry() == QRect(bodyOriginal.topLeft(), bodyOriginal.size() + QSize(0, delta)),
                                          "each drag movement resizes the upper card and its actual viewport by the exact pointer delta");
                        passed &= require(tree->visualItemRect(below) == lowerOriginal.translated(0, delta) &&
                                              lowerBody->geometry() == lowerBodyOriginal.translated(0, delta),
                                          "the following project moves by the same delta without changing either dimension");
                        passed &= require(tree->currentItem() == current && tree->selectionModel()->selectedRows() == selected,
                                          "resizing preserves the current and selected thread");
                        passed &= require(lowerBody->hasFocus(), "resizing preserves keyboard focus in the lower project body");
                        passed &=
                            require(body->verticalScrollBar()->value() == 1, "resizing preserves the upper project's scroll position");
                        passed &= require(QAccessible::uniqueId(threadAccessible(tree, upper)) == accessibleId,
                                          "resizing preserves the project's accessible identity");
                        capture(delta < 0 ? "shrinking-" + QString::number(-delta) : QStringLiteral("growing"));
                    }
                    pointer(QEvent::MouseButtonRelease, start + QPoint(0, 36), Qt::LeftButton, Qt::NoButton);
                    const int chosen = body->height();
                    pane.refresh(snapshot);
                    QApplication::processEvents();
                    passed &=
                        require(bodyFor(upper) == body && body->height() == chosen, "semantic refresh retains the chosen project height");
                    upper->setExpanded(false);
                    QApplication::processEvents();
                    passed &= require(tree->visualItemRect(upper).height() == tree->sizeHintForIndex(tree->indexFromItem(upper)).height(),
                                      "resized project collapses to the canonical heading height");
                    upper->setExpanded(true);
                    QApplication::processEvents();
                    body = bodyFor(upper);
                    passed &= require(body && body->height() == chosen, "expanding restores the chosen project height");
                    tree->setFocus();
                    tree->verticalScrollBar()->setValue(tree->verticalScrollBar()->maximum());
                    QApplication::processEvents();
                    passed &= require(!bodyFor(upper), "offscreen resized project releases its body");
                    tree->verticalScrollBar()->setValue(0);
                    QApplication::processEvents();
                    body = bodyFor(upper);
                    passed &=
                        require(body && body->height() == chosen, "scrolling back restores the chosen height without retaining a widget");
                    if (body) {
                        tree->setCurrentItem(upper);
                        tree->setFocus();
                        auto* accessible = threadAccessible(tree, upper);
                        auto* actions = accessible ? accessible->actionInterface() : nullptr;
                        passed &=
                            require(actions && actions->actionNames().contains(QAccessibleActionInterface::increaseAction()) &&
                                        actions->actionNames().contains(QAccessibleActionInterface::decreaseAction()) &&
                                        actions->keyBindingsForAction(QAccessibleActionInterface::decreaseAction()).contains("Alt+Up"),
                                    "the existing project accessible exposes resize actions and their keyboard binding");
                        const auto lowerBeforeKey = tree->visualItemRect(below);
                        QKeyEvent up(QEvent::KeyPress, Qt::Key_Up, Qt::AltModifier);
                        QApplication::sendEvent(tree, &up);
                        QApplication::processEvents();
                        passed &= require(body->height() == chosen - rowHeight &&
                                              tree->visualItemRect(below) == lowerBeforeKey.translated(0, -rowHeight),
                                          "Alt+Up shrinks the focused project by one row and shifts the next card");
                        capture("keyboard-focus");
                        QKeyEvent down(QEvent::KeyPress, Qt::Key_Down, Qt::AltModifier);
                        QApplication::sendEvent(tree, &down);
                        QApplication::processEvents();
                        passed &= require(body->height() == chosen, "Alt+Down grows the focused project by one row");
                        if (actions) {
                            actions->doAction(QAccessibleActionInterface::decreaseAction());
                            QApplication::processEvents();
                            passed &=
                                require(body->height() == chosen - rowHeight, "accessible decrease removes exactly one row of height");
                            actions->doAction(QAccessibleActionInterface::increaseAction());
                            QApplication::processEvents();
                            passed &= require(body->height() == chosen, "accessible increase restores exactly one row of height");
                        }
                        const auto drag = [&](int delta) {
                            const QPoint origin =
                                tree->viewport()->mapToGlobal(QPoint(tree->viewport()->width() / 2, tree->visualItemRect(upper).bottom()));
                            pointer(QEvent::MouseButtonPress, origin, Qt::LeftButton, Qt::LeftButton);
                            pointer(QEvent::MouseMove, origin + QPoint(0, delta), Qt::NoButton, Qt::LeftButton);
                            pointer(QEvent::MouseButtonRelease, origin + QPoint(0, delta), Qt::LeftButton, Qt::NoButton);
                        };
                        drag(10000);
                        passed &= require(body->height() == 15 * rowHeight && body->verticalScrollBar()->maximum() == 0,
                                          "growing beyond eight rows is bounded by the complete expanded content");
                        capture("maximum");
                        drag(-10000);
                        passed &= require(body->height() == rowHeight && body->verticalScrollBar()->maximum() > 0,
                                          "shrinking keeps one content row and the remaining threads stay scrollable");
                        capture("minimum");
                        const auto normalStyle = pane.styleSheet();
                        const auto normalFont = QApplication::font();
                        auto enlargedFont = normalFont;
                        enlargedFont.setPointSize(points + 8);
                        qApp->setFont(enlargedFont);
                        pane.setStyleSheet(pane.styleSheet() + UiStyle::applicationStyleSheet());
                        QApplication::processEvents();
                        passed &= require(body->height() >= body->visualRect(tree->indexFromItem(sectionItem)).height(),
                                          "enlarging the font preserves at least one complete content row at a chosen minimum");
                        qApp->setFont(normalFont);
                        pane.setStyleSheet(normalStyle);
                        QApplication::processEvents();
                        sectionItem->setExpanded(false);
                        QApplication::processEvents();
                        passed &= require(body->height() == rowHeight, "a folded section does not create blank reserved space");
                        sectionItem->setExpanded(true);
                        QApplication::processEvents();
                        passed &= require(body->height() == rowHeight, "section expansion respects the manually chosen limit");
                        passed &= require(pane.findChildren<QWidget*>().size() == widgetCount,
                                          "project resizing adds no widgets or alternate renderer");
                        const auto gap = [&] {
                            return tree->viewport()->mapToGlobal(
                                QPoint(tree->viewport()->width() / 2, tree->visualItemRect(upper).bottom()));
                        };
                        const QPoint boundary = gap();
                        QHelpEvent help(QEvent::ToolTip, tree->viewport()->mapFromGlobal(boundary), boundary);
                        QApplication::sendEvent(tree->viewport(), &help);
                        QApplication::processEvents();
                        passed &= require(QToolTip::isVisible() && QToolTip::text().contains("Alt+Up/Down"),
                                          "the gap tooltip makes keyboard resizing discoverable");
                        for (auto* popup : QApplication::topLevelWidgets()) {
                            const auto path = qEnvironmentVariable("CODEXUI_RESIZE_SCREENSHOT_DIR");
                            if (popup->windowType() == Qt::ToolTip && popup->isVisible() && !path.isEmpty()) {
                                passed &= require(popup->grab().save(path + "/resize-tooltip-" + QString::number(width) + "-font-" +
                                                                     QString::number(points) + "-dpr-" +
                                                                     QString::number(pane.devicePixelRatioF()) + ".png"),
                                                  "resize tooltip screenshot saved");
                            }
                        }
                        QToolTip::hideText();
                        pointer(QEvent::MouseMove, boundary, Qt::NoButton, Qt::NoButton);
                        QEvent leave(QEvent::Leave);
                        QApplication::sendEvent(tree->viewport(), &leave);
                        passed &= require(tree->viewport()->cursor().shape() != Qt::SizeVerCursor,
                                          "leaving an idle gap clears the resize cursor for project contents");
                        auto* treeAccessible = QAccessible::queryAccessibleInterface(tree);
                        const QPoint lowerHalf = boundary + QPoint(0, 3);
                        passed &= require(treeAccessible && treeAccessible->childAt(lowerHalf.x(), lowerHalf.y()) == accessible,
                                          "both halves of the gap resolve to the upper project's accessible actions");
                        pointer(QEvent::MouseButtonPress, boundary, Qt::LeftButton, Qt::LeftButton);
                        pointer(QEvent::MouseMove, boundary + QPoint(0, 9), Qt::NoButton, Qt::LeftButton);
                        passed &= require(body->height() == rowHeight + 9, "a new drag starts from the chosen minimum without a jump");
                        QEvent ungrab(QEvent::UngrabMouse);
                        QApplication::sendEvent(tree->viewport(), &ungrab);
                        const QRect cancelled = tree->visualItemRect(upper);
                        pointer(QEvent::MouseMove, boundary + QPoint(0, 40), Qt::NoButton, Qt::LeftButton);
                        pointer(QEvent::MouseButtonRelease, boundary + QPoint(0, 40), Qt::LeftButton, Qt::NoButton);
                        passed &= require(tree->visualItemRect(upper) == cancelled, "losing mouse capture ends the resize gesture");
                        sectionItem->setExpanded(false);
                        QApplication::processEvents();
                        passed &= require(body->height() == rowHeight, "a manually enlarged body shrinks naturally to its folded section");
                        sectionItem->setExpanded(true);
                        QApplication::processEvents();
                        passed &=
                            require(body->height() == rowHeight + 9, "unfolding restores the retained height limit after content shrank");
                        const QPoint disabledGap = gap();
                        tree->setEnabled(false);
                        pointer(QEvent::MouseButtonPress, disabledGap, Qt::LeftButton, Qt::LeftButton);
                        pointer(QEvent::MouseMove, disabledGap + QPoint(0, 40), Qt::NoButton, Qt::LeftButton);
                        pointer(QEvent::MouseButtonRelease, disabledGap + QPoint(0, 40), Qt::LeftButton, Qt::NoButton);
                        passed &= require(tree->visualItemRect(upper) == cancelled, "a disabled project gap cannot resize");
                        capture("disabled");
                        tree->setEnabled(true);
                        pointer(QEvent::MouseButtonDblClick, gap(), Qt::LeftButton, Qt::LeftButton);
                        pointer(QEvent::MouseButtonRelease, gap(), Qt::LeftButton, Qt::NoButton);
                        passed &= require(upper->isExpanded(), "double-clicking a resize gap does not fold its project");
                        upper->setExpanded(false);
                        QApplication::processEvents();
                        const QRect collapsed = tree->visualItemRect(upper);
                        pointer(QEvent::MouseMove, gap(), Qt::NoButton, Qt::NoButton);
                        passed &= require(tree->viewport()->cursor().shape() != Qt::SizeVerCursor && actions &&
                                              !actions->actionNames().contains(QAccessibleActionInterface::increaseAction()),
                                          "collapsed headings expose neither an active gap nor accessible resize actions");
                        capture("collapsed");
                        upper->setExpanded(true);
                        QApplication::processEvents();
                        body = bodyFor(upper);
                        passed &=
                            require(body && body->height() == rowHeight + 9 && tree->visualItemRect(upper).height() > collapsed.height(),
                                    "cancelling and disabling a drag preserve the retained height");
                        pointer(QEvent::MouseButtonPress, gap(), Qt::LeftButton, Qt::LeftButton);
                        pane.hide();
                        pane.show();
                        QApplication::processEvents();
                        const QRect shown = tree->visualItemRect(upper);
                        pointer(QEvent::MouseMove, gap() + QPoint(0, 30), Qt::NoButton, Qt::LeftButton);
                        pointer(QEvent::MouseButtonRelease, gap() + QPoint(0, 30), Qt::LeftButton, Qt::NoButton);
                        passed &= require(tree->visualItemRect(upper) == shown, "hiding the panel cancels an active drag");
                        const QRect nextSize = tree->visualItemRect(below);
                        pointer(QEvent::MouseButtonPress, gap(), Qt::LeftButton, Qt::LeftButton);
                        snapshot.roots.erase(snapshot.roots.begin());
                        pane.refresh(snapshot);
                        QApplication::processEvents();
                        pointer(QEvent::MouseMove, boundary + QPoint(0, 50), Qt::NoButton, Qt::LeftButton);
                        pointer(QEvent::MouseButtonRelease, boundary + QPoint(0, 50), Qt::LeftButton, Qt::NoButton);
                        passed &= require(!threadItem(tree, project.id) && tree->visualItemRect(below).size() == nextSize.size(),
                                          "removing a project during its drag cannot resize the following card or retain its index");

                        std::cout << "PROJECT_RESIZE width=" << width << " font=" << points << " dpr=" << pane.devicePixelRatioF()
                                  << " row_height=" << rowHeight << " slowest_input_to_paint_us=" << slowestMicros << '\n';
                        passed &=
                            require(testing::timingLimit(slowestMicros < 100000), "project drag exceeded the 100ms input-to-paint budget");
                    }
                }
            }
            qApp->setFont(originalFont);
            return passed;
        }

        bool projectHeightRestartPhase(const QString& phase) {
            middle::ThreadPane pane;
            pane.resize(qEnvironmentVariableIntValue("CODEXUI_HEIGHT_WIDTH"), 1100);
            pane.setStyleSheet(UiStyle::applicationStyleSheet());
            ui::ThreadListSnapshot snapshot;
            snapshot.serverIdentity = "height-restart-server-a";
            for (int project = 0; project < 3; ++project) {
                ui::ThreadListRow row;
                row.kind = ui::ThreadRowKind::Project;
                row.id = row.presentationKey = "height-restart-" + std::to_string(project);
                row.title = "Restart project " + std::to_string(project);
                for (int child = 0; child < 14; ++child) {
                    const auto key = row.id + "-" + std::to_string(child);
                    row.children.push_back(localDraft(key, key, "Thread 日本語 " + std::to_string(child), "/workspace"));
                }
                snapshot.roots.push_back(std::move(row));
            }
            pane.refresh(snapshot);
            pane.show();
            auto* tree = threadTree(pane);
            QApplication::processEvents();
            const auto height = [&](int project) {
                auto* item = threadItem(tree, "height-restart-" + std::to_string(project));
                int result = 0;
                for (auto* body : pane.findChildren<QTreeView*>("projectThreadBody")) {
                    if (body->rootIndex() == tree->indexFromItem(item)) {
                        result = body->height();
                    }
                }
                return result;
            };
            const auto shrink = [&](int project, int rows) {
                tree->setCurrentItem(threadItem(tree, "height-restart-" + std::to_string(project)));
                for (int row = 0; row < rows; ++row) {
                    QKeyEvent event(QEvent::KeyPress, Qt::Key_Up, Qt::AltModifier);
                    QApplication::sendEvent(tree, &event);
                }
                QApplication::processEvents();
            };
            bool passed = true;
            const auto capture = [&] {
                const auto directory = qEnvironmentVariable("CODEXUI_HEIGHT_SCREENSHOT_DIR");
                if (!directory.isEmpty()) {
                    passed &= require(pane.grab().save(directory + "/restart-" + QString::number(pane.devicePixelRatioF()) + "-" +
                                                       qEnvironmentVariable("CODEXUI_HEIGHT_WIDTH") + "-" +
                                                       qEnvironmentVariable("CODEXUI_GROUP_FONT") + "-" + phase + ".png"),
                                      "restart project-height screenshot saved");
                }
            };
            auto* first = threadItem(tree, "height-restart-0");
            if (phase == "write") {
                tree->expandAll();
                QApplication::processEvents();
            } else {
                passed &= require(!first->isExpanded() && threadItem(tree, "height-restart-1")->isExpanded(),
                                  "a fresh process restores collapsed and expanded projects alongside their sizes");
                first->setExpanded(true);
                QApplication::processEvents();
            }
            const int rowHeight = tree->sizeHintForIndex(tree->indexFromItem(first->child(0))).height();
            if (phase == "write") {
                shrink(0, 5);
                shrink(1, 3);
                passed &= require(height(0) == 3 * rowHeight && height(1) == 5 * rowHeight,
                                  "keyboard resizing chooses distinct project heights before process exit");
                capture();
                first->setExpanded(false);
            } else {
                passed &= require(height(0) == 3 * rowHeight && height(1) == 5 * rowHeight,
                                  "a fresh process restores each project's chosen height");
                capture();
                tree->scrollToItem(threadItem(tree, "height-restart-2"));
                QApplication::processEvents();
                passed &= require(height(2) == 8 * rowHeight, "projects without saved heights retain the eight-row default");
                tree->scrollToTop();
                snapshot.roots.front().title = "Renamed project";
                std::swap(snapshot.roots[0], snapshot.roots[1]);
                pane.refresh(snapshot);
                QApplication::processEvents();
                passed &= require(height(0) == 3 * rowHeight && height(1) == 5 * rowHeight,
                                  "renaming and reordering retain heights by project identity");
                auto& changed = snapshot.roots[1];
                const auto children = changed.children;
                changed.children.resize(2);
                pane.refresh(snapshot);
                QApplication::processEvents();
                passed &= require(height(0) == 2 * rowHeight, "restored height clamps to the currently loaded content");
                changed.children = children;
                pane.refresh(snapshot);
                QApplication::processEvents();
                passed &= require(height(0) == 3 * rowHeight, "loading more content restores the saved height limit");
                snapshot.serverIdentity = "height-restart-server-b";
                pane.refresh(snapshot);
                QApplication::processEvents();
                passed &= require(height(0) == 8 * rowHeight, "another server does not inherit a matching project's saved height");
                shrink(0, 1);
                passed &= require(height(0) == 7 * rowHeight, "the other server owns an independent chosen height");
                snapshot.serverIdentity = "height-restart-server-a";
                pane.refresh(snapshot);
                QApplication::processEvents();
                passed &= require(height(0) == 3 * rowHeight, "switching back restores the original server's project height");
            }
            QSettings().sync();
            return passed;
        }

        bool projectHeightsSurviveRestart() {
            bool passed = true;
            for (const auto& [width, points] : std::array{std::pair{260, 10}, std::pair{440, 10}, std::pair{260, 16}, std::pair{440, 16}}) {
                QTemporaryDir settings;
                for (const auto& phase : {QStringLiteral("write"), QStringLiteral("read")}) {
                    QProcess child;
                    auto environment = QProcessEnvironment::systemEnvironment();
                    environment.insert("CODEXUI_GROUP_FONT", QString::number(points));
                    environment.insert("CODEXUI_HEIGHT_WIDTH", QString::number(width));
                    child.setProcessEnvironment(environment);
                    child.start(QCoreApplication::applicationFilePath(), {"--project-height", phase, settings.path()});
                    const bool finished = child.waitForFinished(5000);
                    passed &= require(
                        finished && child.exitStatus() == QProcess::NormalExit && child.exitCode() == EXIT_SUCCESS,
                        ("project height restart " + phase + " width=" + QString::number(width) + " font=" + QString::number(points))
                            .toStdString()
                            .c_str());
                    std::cout << child.readAllStandardOutput().toStdString();
                    std::cerr << child.readAllStandardError().toStdString();
                }
            }
            return passed;
        }

        bool projectResizingRefreshesVisibleFeedback() {
            middle::ThreadPane pane;
            pane.resize(330, 800);
            int requests = 0;
            middle::ThreadPane::Actions actions;
            actions.browse = [&](const nlohmann::json&) {
                ++requests;
            };
            pane.setActions(std::move(actions));
            ui::ThreadListRow project;
            project.kind = ui::ThreadRowKind::Project;
            project.id = project.presentationKey = "resize-feedback";
            project.title = "Feedback follows the viewport";
            for (int row = 0; row < 10; ++row) {
                project.children.push_back(
                    localDraft("feedback-" + std::to_string(row), "feedback-" + std::to_string(row), "Thread", "/workspace"));
            }
            project.children.back().awaitingPromptConversation = true;
            project.children.back().pendingPromptAdmittedAtMs = QDateTime::currentMSecsSinceEpoch() - 1500;
            ui::ThreadListRow page;
            page.kind = ui::ThreadRowKind::Page;
            page.id = page.presentationKey = "resize-feedback-page";
            page.title = "Load more";
            page.query = {{"method", "thread/list"}, {"parameters", {{"projectId", project.id}}}};
            project.children.push_back(page);
            ui::ThreadListSnapshot snapshot;
            snapshot.providerReady = true;
            snapshot.roots = {project};
            pane.refresh(snapshot);
            pane.show();
            auto* tree = threadTree(pane);
            installAnimationDurationStyle(*tree, 100);
            tree->expandAll();
            QApplication::processEvents();
            auto* item = threadItem(tree, project.id);
            auto* animation = pane.findChild<QTimer*>("optimisticThreadAnimation");
            auto* body = pane.findChild<QTreeView*>("projectThreadBody");
            bool passed = require(body && animation && !animation->isActive() && requests == 0,
                                  "feedback and pagination beyond the default project height remain inactive");
            const auto drag = [&](int delta) {
                const QPoint origin =
                    tree->viewport()->mapToGlobal(QPoint(tree->viewport()->width() / 2, tree->visualItemRect(item).bottom()));
                QMouseEvent press(QEvent::MouseButtonPress,
                                  tree->viewport()->mapFromGlobal(origin),
                                  origin,
                                  Qt::LeftButton,
                                  Qt::LeftButton,
                                  Qt::NoModifier);
                QApplication::sendEvent(tree->viewport(), &press);
                const QPoint destination = origin + QPoint(0, delta);
                QMouseEvent move(QEvent::MouseMove,
                                 tree->viewport()->mapFromGlobal(destination),
                                 destination,
                                 Qt::NoButton,
                                 Qt::LeftButton,
                                 Qt::NoModifier);
                QApplication::sendEvent(tree->viewport(), &move);
                QMouseEvent release(QEvent::MouseButtonRelease,
                                    tree->viewport()->mapFromGlobal(destination),
                                    destination,
                                    Qt::LeftButton,
                                    Qt::NoButton,
                                    Qt::NoModifier);
                QApplication::sendEvent(tree->viewport(), &release);
                QApplication::processEvents();
            };
            if (body) {
                const int growth = body->height() / 2;
                drag(growth);
                passed &= require(animation && animation->isActive() && requests > 0,
                                  "growing a project activates newly visible pending feedback and its page request");
                drag(-growth);
                passed &= require(animation && !animation->isActive(), "shrinking a project stops feedback that is no longer visible");
            }
            return passed;
        }

        bool projectDisclosureRestoresCollapsedGeometry() {
            bool passed = true;
            for (const int points : {10, 16}) {
                for (const int width : {260, 440}) {
                    middle::ThreadPane pane;
                    auto font = pane.font();
                    font.setPointSize(points);
                    pane.setFont(font);
                    pane.resize(width, 680);
                    pane.show();
                    ui::ThreadListRow project;
                    project.kind = ui::ThreadRowKind::Project;
                    project.id = "height-project";
                    project.presentationKey = project.id;
                    project.title = "Project name with Unicode 日本語 and a long label";
                    ui::ThreadListRow section;
                    section.kind = ui::ThreadRowKind::Section;
                    section.id = "height-section";
                    section.presentationKey = section.id;
                    section.title = "Section";
                    ui::ThreadListRow member;
                    member.id = "height-member";
                    member.presentationKey = member.id;
                    member.title = "Member";
                    section.children = {member};
                    project.children = {section, member};
                    // Distinct semantic identities for the two member rows.
                    project.children.back().id = "direct-member";
                    project.children.back().presentationKey = "direct-member";
                    ui::ThreadListRow sibling;
                    sibling.kind = ui::ThreadRowKind::Project;
                    sibling.id = "next-project";
                    sibling.presentationKey = sibling.id;
                    sibling.title = "Next project";
                    ui::ThreadListSnapshot snapshot;
                    snapshot.roots = {project, sibling};
                    pane.refresh(snapshot);
                    auto* tree = threadTree(pane);
                    auto* item = threadItem(tree, project.id);
                    auto* next = threadItem(tree, sibling.id);
                    tree->collapseAll();
                    QApplication::processEvents();
                    QRect initial = tree->visualItemRect(item);
                    initial.setHeight(tree->sizeHintForIndex(tree->indexFromItem(item)).height());
                    auto* accessible = threadAccessible(tree, item);
                    const auto accessibleId = accessible ? QAccessible::uniqueId(accessible) : 0;
                    passed &= require(accessible && accessible->text(QAccessible::Name) == QString::fromStdString(project.title),
                                      "project headings expose the complete authored name without a Project prefix");
                    passed &=
                        require(tree->visualItemRect(item) == initial, "initially collapsed project uses the delegate's canonical height");
                    for (const bool mouseExpand : {true, false}) {
                        tree->setCurrentItem(item);
                        tree->setFocus();
                        if (mouseExpand) {
                            const QRect rect = tree->visualItemRect(item);
                            click(tree->viewport(), QPoint(rect.left() - 1, rect.center().y()));
                        } else {
                            QKeyEvent expand(QEvent::KeyPress, Qt::Key_Right, Qt::NoModifier);
                            QApplication::sendEvent(tree, &expand);
                        }
                        QApplication::processEvents();
                        passed &= require(item->isExpanded(), "project expands through mouse and keyboard input");
                        const QRect expanded = tree->visualItemRect(item);
                        passed &= require(expanded.height() == tree->sizeHintForIndex(tree->indexFromItem(item)).height(),
                                          "expanded project header matches the current delegate geometry");
                        if (const auto path = qEnvironmentVariable("CODEXUI_COLLAPSE_SCREENSHOT_DIR"); !path.isEmpty()) {
                            passed &=
                                require(pane.grab().save(path + "/expanded-" + QString::number(width) + "-font-" + QString::number(points) +
                                                         "-dpr-" + QString::number(pane.devicePixelRatioF()) + ".png"),
                                        "expanded project visual evidence saved");
                        }
                        if (mouseExpand) {
                            QKeyEvent collapse(QEvent::KeyPress, Qt::Key_Left, Qt::NoModifier);
                            QApplication::sendEvent(tree, &collapse);
                        } else {
                            click(tree->viewport(), QPoint(expanded.left() - 1, expanded.top() + UiStyle::projectCardEdgePadding + 12));
                        }
                        QApplication::processEvents();
                        const QRect collapsed = tree->visualItemRect(item);
                        passed &=
                            require(!item->isExpanded() && collapsed == initial && tree->visualItemRect(next).top() == initial.bottom() + 1,
                                    "collapsing a project restores its full one-line card and following-row position");
                        passed &=
                            require(threadAccessible(tree, item) && QAccessible::uniqueId(threadAccessible(tree, item)) == accessibleId &&
                                        tree->currentItem() == item,
                                    "project disclosure retains focus and accessible identity");
                        if (const auto path = qEnvironmentVariable("CODEXUI_COLLAPSE_SCREENSHOT_DIR"); !path.isEmpty()) {
                            passed &= require(pane.grab().save(path + "/collapsed-" + QString::number(width) + "-font-" +
                                                               QString::number(points) + "-dpr-" +
                                                               QString::number(pane.devicePixelRatioF()) + ".png"),
                                              "collapsed project visual evidence saved");
                        }
                    }
                }
            }
            return passed;
        }

        bool groupsReportDescendantThreadStatus() {
            using namespace nodegraph;
            NodeGraph graph;
            std::array<NodeRef, 4> threads;
            {
                auto write = graph.write();
                const auto entity = [&](NodeKind kind, const std::string& id, nlohmann::json fields) {
                    NodeState state;
                    state.fields = *valueFromJson(fields).asObject();
                    return write.upsert({kind, id}, std::move(state));
                };
                const auto project = entity(NodeKind::Project, "status-project", {{"name", "Project"}});
                const auto section =
                    entity(NodeKind::ThreadSection, "status-section", {{"name", "Section"}, {"appearance", {{"color", "#ff0000"}}}});
                static_cast<void>(entity(NodeKind::Project, "empty-project", {{"name", "Empty project"}}));
                static_cast<void>(entity(NodeKind::ThreadSection, "empty-section", {{"name", "Empty section"}}));
                for (std::size_t index = 0; index < threads.size(); ++index) {
                    threads[index] =
                        entity(NodeKind::Thread, "member-" + std::to_string(index), {{"name", "Member " + std::to_string(index)}});
                    write.setStatus(threads[index], NodeStatus::NotLoaded);
                    write.relate(threads[index], RelationKind::ProjectMembership, project);
                    write.relate(threads[index], RelationKind::SectionMembership, section);
                }
                write.relate(threads[0], RelationKind::StructuralChildThread, threads[1]);
                write.relate(threads[1], RelationKind::AgentChildThread, threads[2]);
                for (const auto* method : {"project/list", "threadSection/list"}) {
                    static_cast<void>(entity(
                        NodeKind::Catalog, threadBrowserKey(method, nlohmann::json::object()), {{"loaded", true}, {"hasMore", false}}));
                }
                static_cast<void>(write.finish());
            }
            ui::NodeGraphUiAdapter adapter(graph);
            middle::ThreadPane pane;
            pane.show();
            bool passed = true;
            // Active grandchildren must win over a loaded sibling in either iteration order;
            // terminal errors still mean loaded, and unloading must clear the aggregate.
            const std::array cases{std::array{NodeStatus::NotLoaded, NodeStatus::NotLoaded, NodeStatus::NotLoaded, NodeStatus::NotLoaded},
                                   std::array{NodeStatus::NotLoaded, NodeStatus::NotLoaded, NodeStatus::Completed, NodeStatus::NotLoaded},
                                   std::array{NodeStatus::NotLoaded, NodeStatus::NotLoaded, NodeStatus::Running, NodeStatus::Completed},
                                   std::array{NodeStatus::Completed, NodeStatus::NotLoaded, NodeStatus::Running, NodeStatus::NotLoaded},
                                   std::array{NodeStatus::NotLoaded, NodeStatus::NotLoaded, NodeStatus::Failed, NodeStatus::NotLoaded},
                                   std::array{NodeStatus::NotLoaded, NodeStatus::Interrupted, NodeStatus::NotLoaded, NodeStatus::NotLoaded},
                                   std::array{NodeStatus::Running, NodeStatus::NotLoaded, NodeStatus::NotLoaded, NodeStatus::NotLoaded},
                                   std::array{NodeStatus::NotLoaded, NodeStatus::NotLoaded, NodeStatus::NotLoaded, NodeStatus::NotLoaded}};
            for (const auto grouping : {ui::ThreadGrouping::Projects, ui::ThreadGrouping::Sections}) {
                auto options = pane.browserOptions();
                options.grouping = grouping;
                for (const auto& statuses : cases) {
                    {
                        auto write = graph.write();
                        for (std::size_t index = 0; index < threads.size(); ++index) {
                            write.setStatus(threads[index], statuses[index]);
                        }
                        static_cast<void>(write.finish());
                    }
                    const bool active = std::ranges::find(statuses, NodeStatus::Running) != statuses.end();
                    const bool loaded = std::ranges::any_of(statuses, [](NodeStatus status) {
                        return status != NodeStatus::NotLoaded;
                    });
                    const NodeStatus expected = active ? NodeStatus::Running : loaded ? NodeStatus::Completed : NodeStatus::NotLoaded;
                    const QColor expectedColor(active   ? UiStyle::statusIndirect
                                               : loaded ? UiStyle::statusSuccess
                                                        : UiStyle::threadInactive);
                    const auto snapshot = adapter.threads({}, nullptr, &options);
                    passed &= require(snapshot.has_value(), "group status fixture projects through the adapter");
                    if (snapshot) {
                        const auto checkRows = [&](const auto& self, const std::vector<ui::ThreadListRow>& rows) -> void {
                            for (const auto& row : rows) {
                                if (row.kind == ui::ThreadRowKind::Project || row.kind == ui::ThreadRowKind::Section) {
                                    passed &=
                                        require(row.status.semantic == (row.id.starts_with("empty-") ? NodeStatus::NotLoaded : expected),
                                                "projects and sections aggregate descendant status with active precedence");
                                }
                                self(self, row.children);
                            }
                        };
                        checkRows(checkRows, snapshot->roots);
                        pane.refresh(*snapshot);
                        auto* tree = threadTree(pane);
                        for (const int width : {260, 420}) {
                            pane.resize(width, 1000);
                            for (const bool expanded : {true, false}) {
                                tree->expandAll();
                                if (!expanded) {
                                    threadItem(tree, "member-0")->setExpanded(false);
                                    threadItem(tree, "status-section")->setExpanded(false);
                                }
                                QApplication::processEvents();
                                const QImage image = tree->viewport()->grab().toImage();
                                for (const auto* id : {"status-project", "status-section", "empty-project", "empty-section"}) {
                                    auto* item = threadItem(tree, id);
                                    if (item) {
                                        const bool empty = std::string_view(id).starts_with("empty-");
                                        const QColor color = empty ? QColor(UiStyle::threadInactive) : expectedColor;
                                        const QRect rect = tree->visualItemRect(item);
                                        // Measure the disc's continuous pixel band; later child-row chevrons can share its color.
                                        const qreal dpr = image.devicePixelRatio();
                                        QRect disc;
                                        const QRect search(qRound((rect.left() + 7) * dpr),
                                                           qRound(rect.top() * dpr),
                                                           qRound(15 * dpr),
                                                           qRound(std::min(rect.height(), 40) * dpr));
                                        for (int y = search.top(); y <= search.bottom() && (disc.isEmpty() || y <= disc.bottom() + 1);
                                             ++y) {
                                            for (int x = search.left(); x <= search.right(); ++x) {
                                                if (image.rect().contains(x, y) && colorDistance(image.pixelColor(x, y), color) <= 12) {
                                                    disc = disc.united(QRect(x, y, 1, 1));
                                                }
                                            }
                                        }
                                        passed &= require(!disc.isEmpty() && std::abs(disc.width() - 10 * dpr) <= 2 &&
                                                              std::abs(disc.height() - 10 * dpr) <= 2 &&
                                                              std::abs(disc.center().x() / dpr - (rect.left() + 14)) <= 1,
                                                          "group circle uses the thread color, position and ten-pixel diameter");
                                        const auto* accessible = threadAccessible(tree, item);
                                        passed &= require(accessible && accessible->text(QAccessible::Description)
                                                                            .contains(empty || !loaded ? "Threads: not loaded"
                                                                                      : active         ? "Threads: active"
                                                                                                       : "Threads: loaded"),
                                                          "group aggregate status is available without relying on color");
                                    }
                                }
                                if (const auto path = qEnvironmentVariable("CODEXUI_STATUS_SCREENSHOT_DIR");
                                    !path.isEmpty() && expanded && width == 420) {
                                    passed &=
                                        require(pane.grab().save(path + "/group-status-" + QString::number(static_cast<int>(grouping)) +
                                                                 "-" + QString::number(static_cast<int>(expected)) + "-dpr-" +
                                                                 QString::number(pane.devicePixelRatioF()) + ".png"),
                                                "group status visual evidence saved");
                                }
                            }
                        }
                    }
                }
            }
            return passed;
        }

        bool selectedThreadUsesSemanticSurface() {
            bool passed =
                require(QColor(UiStyle::threadSelected) == QColor("#ffffb3"), "selected thread must use the bright pure-yellow tint");
            for (const bool grouped : {false, true}) {
                middle::ThreadPane pane;
                pane.resize(360, 360);
                ui::ThreadListSnapshot snapshot;
                ui::ThreadListRow row;
                row.id = "color-selected";
                row.presentationKey = row.id;
                row.title = "Selected";
                ui::ThreadListRow other;
                other.id = "color-other";
                other.presentationKey = other.id;
                other.title = "Other";
                if (grouped) {
                    ui::ThreadListRow project;
                    project.kind = ui::ThreadRowKind::Project;
                    project.id = "color-project";
                    project.presentationKey = project.id;
                    project.title = "Project";
                    project.children = {row, other};
                    snapshot.roots = {project};
                } else {
                    snapshot.roots = {row, other};
                }
                snapshot.selectedThreadId = row.id;
                pane.refresh(snapshot);
                pane.show();
                QTreeWidget* tree = threadTree(pane);
                if (!require(tree != nullptr, "color fixture has no thread tree")) {
                    passed = false;
                    continue;
                }
                QApplication::processEvents();
                auto* selected = threadItem(tree, row.id);
                auto* unselected = threadItem(tree, other.id);
                if (!require(selected && unselected, "color fixture has missing rows")) {
                    passed = false;
                    continue;
                }
                const QRect selectedRect = tree->visualItemRect(selected);
                const QRect otherRect = tree->visualItemRect(unselected);
                const QImage rendered = tree->viewport()->grab().toImage();
                const int sampleX = tree->viewport()->width() - 16;
                passed &= require(
                    colorDistance(logicalPixel(rendered, {sampleX, selectedRect.center().y()}), QColor(UiStyle::threadSelected)) == 0,
                    "thread selection must use its semantic surface in grouped and ungrouped views");
                passed &= require(colorDistance(logicalPixel(rendered, {sampleX, otherRect.center().y()}),
                                                QColor(grouped ? UiStyle::activeGroupSurface : UiStyle::panel)) == 0,
                                  "unselected threads must inherit their enclosing surface");
            }
            return passed;
        }

        bool threadDisclosureIsReadyOnFirstPresentation() {
            bool passed = true;
            for (bool grouped : {false, true}) {
                middle::ThreadPane pane;
                pane.resize(340, 650);
                ui::ThreadListRow origin, fork, nested, project;
                origin.id = origin.presentationKey = origin.title = "initial-origin";
                fork.id = fork.presentationKey = fork.title = "initial-fork";
                nested.id = nested.presentationKey = nested.title = "initial-nested";
                project.kind = ui::ThreadRowKind::Project;
                project.id = project.presentationKey = project.title = "initial-project";
                fork.children = {nested};
                origin.children = {fork};
                project.children = {origin};
                ui::ThreadListSnapshot snapshot;
                snapshot.roots = {grouped ? project : origin};
                snapshot.selectedThreadId = origin.id;
                auto initial = snapshot;
                if (grouped) {
                    initial.roots.front().children.front().children.clear();
                } else {
                    initial.roots.front().children.clear();
                }
                pane.refresh(initial);
                pane.show();
                auto* tree = threadTree(pane);
                if (grouped) {
                    tree->topLevelItem(0)->setExpanded(true);
                }
                QApplication::processEvents();
                pane.refresh(snapshot);
                QApplication::processEvents();
                auto* originItem = threadItem(tree, origin.id);
                auto* forkItem = threadItem(tree, fork.id);
                auto* nestedItem = threadItem(tree, nested.id);
                passed &= require(originItem && forkItem && nestedItem && originItem->isExpanded() && forkItem->isExpanded(),
                                  "new thread hierarchies must start expanded without selecting a fork");
                const auto checkChevron = [&](QTreeWidgetItem* item) {
                    const QRect rect = tree->visualItemRect(item);
                    const QImage image = tree->viewport()->grab().toImage();
                    int pixels = 0;
                    for (int y = rect.center().y() - 7; y <= rect.center().y() + 7; ++y) {
                        for (int x = rect.left() - 7; x <= rect.left() + 5; ++x) {
                            if (colorDistance(logicalPixel(image, QPoint(x, y)), QColor(QString::fromLatin1(UiStyle::secondary))) < 40) {
                                ++pixels;
                            }
                        }
                    }
                    passed &= require(rect.isValid() && pixels >= 3,
                                      ("fork-parent chevron missing: " + item->data(0, Qt::UserRole).toString().toStdString() +
                                       " grouped=" + std::to_string(grouped))
                                          .c_str());
                };
                checkChevron(originItem);
                originItem->setExpanded(false);
                QApplication::processEvents();
                pane.refresh(snapshot);
                QApplication::processEvents();
                passed &= require(!originItem->isExpanded(), "refresh must preserve a manually folded thread");
                checkChevron(originItem);
                snapshot.selectedThreadId = nested.id;
                pane.refresh(snapshot);
                QApplication::processEvents();
                passed &= require(originItem->isExpanded() && forkItem->isExpanded() && tree->currentItem() == nestedItem,
                                  "selecting a descendant must reveal its ancestors");
                checkChevron(forkItem);
            }
            return passed;
        }

        bool threadRowsConsumeCanonicalStatusTone() {
            middle::ThreadPane pane;
            pane.resize(300, 300);
            pane.show();
            ui::ThreadListSnapshot snapshot;
            ui::ThreadListRow row;
            row.id = "status-thread";
            row.presentationKey = row.id;
            row.title = "Status thread";
            ui::ThreadListRow child;
            child.id = "status-child";
            child.presentationKey = child.id;
            ui::ThreadListRow grandchild;
            grandchild.id = "status-grandchild";
            grandchild.presentationKey = grandchild.id;
            child.children.push_back(grandchild);
            row.children.push_back(child);
            snapshot.roots.push_back(row);
            const std::array cases{std::pair{nodegraph::NodeStatus::Running, UiStyle::statusActive},
                                   std::pair{nodegraph::NodeStatus::Completed, UiStyle::statusSuccess},
                                   std::pair{nodegraph::NodeStatus::Connected, UiStyle::statusSuccess},
                                   std::pair{nodegraph::NodeStatus::Interrupted, UiStyle::statusWarning},
                                   std::pair{nodegraph::NodeStatus::Failed, UiStyle::statusSuccess},
                                   std::pair{nodegraph::NodeStatus::Disconnected, UiStyle::statusDanger}};
            bool passed = true;
            for (const auto& [status, color] : cases) {
                snapshot.roots.front().status = status;
                pane.refresh(snapshot);
                QTreeWidget* tree = threadTree(pane);
                QTreeWidgetItem* item = tree ? tree->topLevelItem(0) : nullptr;
                if (item) {
                    item->setExpanded(false);
                }
                QApplication::processEvents();
                const QRect rect = item ? tree->visualItemRect(item) : QRect{};
                const QColor actual = rect.isValid()
                                          ? logicalPixel(tree->viewport()->grab().toImage(), QPoint(rect.left() + 14, rect.center().y()))
                                          : QColor{};
                const QColor chevron = rect.isValid()
                                           ? logicalPixel(tree->viewport()->grab().toImage(), QPoint(rect.left() - 1, rect.center().y()))
                                           : QColor{};
                passed &= require(item && colorDistance(actual, QColor(QString::fromLatin1(color))) <= 6,
                                  "thread indicator must show live activity or unacknowledged outcomes; loaded failure history stays calm");
                passed &= require(item && colorDistance(chevron, QColor(QString::fromLatin1(UiStyle::secondary))) <= 30,
                                  "thread disclosure drifted from the status indicator");
            }
            QTreeWidget* tree = threadTree(pane);
            QTreeWidgetItem* item = tree ? tree->topLevelItem(0) : nullptr;
            const QRect rect = item ? tree->visualItemRect(item) : QRect{};
            const QPoint disclosureEdge(rect.left(), rect.center().y());
            const QColor edgePixel = rect.isValid() ? logicalPixel(tree->viewport()->grab().toImage(), disclosureEdge) : QColor{};
            passed &= require(item && !item->isExpanded() && colorDistance(edgePixel, QColor(QString::fromLatin1(UiStyle::panel))) > 50,
                              "disclosure mouse fixture did not target a visible chevron pixel");
            if (tree && item) {
                click(tree->viewport(), QPoint(rect.left() - 12, rect.center().y()));
                passed &= require(!item->isExpanded(),
                                  "mouse disclosure target extended before its legacy "
                                  "leading edge");
                click(tree->viewport(), QPoint(rect.left() - 11, rect.center().y()));
                passed &= require(item->isExpanded(),
                                  "mouse disclosure target omitted its legacy leading "
                                  "edge");
                click(tree->viewport(), QPoint(rect.left() + 13, rect.center().y()));
                passed &= require(item->isExpanded(),
                                  "mouse disclosure target extended after its legacy "
                                  "trailing edge");
                click(tree->viewport(), QPoint(rect.left() + 12, rect.center().y()));
                passed &= require(!item->isExpanded(),
                                  "mouse disclosure target omitted its legacy trailing "
                                  "edge");
                click(tree->viewport(), QPoint(rect.left(), rect.top() + 7));
                passed &= require(!item->isExpanded(),
                                  "mouse disclosure target extended above its legacy "
                                  "leading edge");
                click(tree->viewport(), QPoint(rect.left(), rect.top() + 8));
                passed &= require(item->isExpanded(), "mouse disclosure target omitted its legacy top edge");
                click(tree->viewport(), QPoint(rect.left(), rect.bottom() - 7));
                passed &= require(item->isExpanded(),
                                  "mouse disclosure target extended below its legacy "
                                  "trailing edge");
                click(tree->viewport(), QPoint(rect.left(), rect.bottom() - 8));
                passed &= require(!item->isExpanded(), "mouse disclosure target omitted its legacy bottom edge");
                click(tree->viewport(), disclosureEdge);
                QTreeWidgetItem* nested = item->child(0);
                nested->setExpanded(false);
                QApplication::processEvents();
                const QRect nestedRect = tree->visualItemRect(nested);
                click(tree->viewport(), QPoint(nestedRect.left() - 11, nestedRect.center().y()));
                passed &= require(nested && nested->isExpanded(), "nested disclosure did not share the native target");
                click(tree->viewport(), QPoint(nestedRect.left() + 12, nestedRect.center().y()));
                passed &= require(!nested->isExpanded(), "nested disclosure trailing edge did not collapse");
            }
            return passed;
        }

        bool rowDotUsesColor(QTreeWidget* tree, QTreeWidgetItem* item, const QColor& expected) {
            bool matched = false;
            if (tree && item) {
                QRect rect = tree->visualItemRect(item).intersected(tree->viewport()->rect());
                if (item->childCount() > 0) {
                    const QRect child = tree->visualItemRect(item->child(0));
                    if (child.isValid() && rect.contains(child.center())) {
                        rect.setBottom(child.top() - 1);
                    }
                }
                // Group-card padding is part of the row, not the status dot.
                const QImage image = tree->viewport()->grab().toImage();
                for (int y = rect.top(); rect.isValid() && y <= rect.bottom() && !matched; ++y) {
                    matched = colorDistance(logicalPixel(image, QPoint(rect.left() + 14, y)), expected) <= 6;
                }
            }
            return matched;
        }

        bool uninspectedResultsFollowCompletionAndInspection() {
            using namespace nodegraph;
            std::ifstream input(std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/thread-inspection.json");
            const auto fixture = nlohmann::json::parse(input);
            NodeGraph graph;
            ThreadChannels channels;
            WorkerLogic logic(graph, channels);
            ui::NodeGraphUiAdapter adapter(graph);
            middle::ThreadPane pane;
            pane.resize(480, 780);
            {
                auto write = graph.write();
                for (const auto& [key, kind] :
                     std::array{std::pair{"project", NodeKind::Project}, std::pair{"section", NodeKind::ThreadSection}}) {
                    NodeState state;
                    state.fields = *valueFromJson(fixture.at(key)).asObject();
                    static_cast<void>(write.upsert({kind, fixture.at(key).at("id").get<std::string>()}, std::move(state)));
                }
                for (const auto method : {"project/list", "threadSection/list"}) {
                    NodeState state;
                    state.fields = {{"loaded", true}};
                    static_cast<void>(
                        write.upsert({NodeKind::Catalog, threadBrowserKey(method, nlohmann::json::object())}, std::move(state)));
                }
                static_cast<void>(write.finish());
            }
            for (const auto& thread : fixture.at("threads")) {
                static_cast<void>(
                    logic.apply({DecodedMessageKind::ServerNotification, "thread/started", {}, {{"thread", valueFromJson(thread)}}}));
            }
            NodeRef selected;
            int requestSerial = 0;
            bool passed = true;
            pane.show();
            for (const auto& step : fixture.at("steps")) {
                if (step.contains("select")) {
                    {
                        auto read = graph.tryRead();
                        selected = read->find({NodeKind::Thread, step.at("select").get<std::string>()});
                    }
                } else if (step.contains("inspect")) {
                    NodeRef completedTurn;
                    {
                        auto read = graph.tryRead();
                        const auto thread = read->find({NodeKind::Thread, step.at("inspect").get<std::string>()});
                        completedTurn =
                            read->find({NodeKind::Turn, exactStringFromValue(valueMember(*read->state(thread), "uninspectedResult"))});
                    }
                    static_cast<void>(logic.inspectThread(completedTurn));
                } else if (step.contains("method")) {
                    static_cast<void>(logic.apply({DecodedMessageKind::ServerNotification,
                                                   step.at("method").get<std::string>(),
                                                   {},
                                                   *valueFromJson(step.at("params")).asObject()}));
                } else if (step.contains("history")) {
                    const ProtocolRequestId id("inspection-history-" + std::to_string(++requestSerial));
                    const auto admitted =
                        logic.applyDetailed({DecodedMessageKind::ClientRequest,
                                             "thread/read",
                                             id,
                                             {{"threadId", valueFromJson(step.at("history").at("id"))}, {"includeTurns", true}}});
                    static_cast<void>(logic.applyDetailed({DecodedMessageKind::ClientResult,
                                                           "thread/read",
                                                           id,
                                                           {{"thread", valueFromJson(step.at("history"))}},
                                                           admitted.primary}));
                } else {
                    pane.refresh(*adapter.threads(selected, nullptr, &pane.browserOptions()));
                    auto* tree = threadTree(pane);
                    tree->expandAll();
                    QApplication::processEvents();
                    for (const auto& [id, value] : step.at("expected").items()) {
                        const auto tone = value.get<std::string>();
                        const QColor expected(tone == "active"        ? UiStyle::statusActive
                                              : tone == "indirect"    ? UiStyle::statusIndirect
                                              : tone == "uninspected" ? UiStyle::statusUninspected
                                              : tone == "failed"      ? UiStyle::statusDanger
                                                                      : UiStyle::statusSuccess);
                        auto* item = threadItem(tree, id);
                        const bool correct = item && rowDotUsesColor(tree, item, expected);
                        if (!correct) {
                            std::cerr << "Inspection fixture: " << step.at("label") << " row " << id << " expected " << tone << '\n';
                        }
                        passed &= require(correct, "native indicator violates the shared inspection contract");
                        if (tone == "uninspected" || tone == "failed") {
                            passed &= require(item && item->toolTip(0).contains("not yet inspected"),
                                              "uninspected results have a readable accessible description");
                        }
                    }
                    auto* project = threadItem(tree, "ready-project");
                    project->setExpanded(false);
                    QApplication::processEvents();
                    const auto tone = step.at("expected").at("ready-project").get<std::string>();
                    const QColor expected(tone == "indirect"      ? UiStyle::statusIndirect
                                          : tone == "uninspected" ? UiStyle::statusUninspected
                                          : tone == "failed"      ? UiStyle::statusDanger
                                                                  : UiStyle::statusSuccess);
                    passed &= require(rowDotUsesColor(tree, project, expected), "collapsed projects preserve descendant result attention");
                }
            }
            return passed;
        }

        bool inspectionAttentionFollowsThePresentedHierarchy() {
            using namespace nodegraph;
            const auto fixtures = std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures";
            std::ifstream baseInput(fixtures / "thread-inspection.json");
            std::ifstream casesInput(fixtures / "thread-inspection-visibility.json");
            const auto fixture = nlohmann::json::parse(baseInput);
            const auto cases = nlohmann::json::parse(casesInput);
            bool passed = true;
            for (const auto& scenario : cases) {
                NodeGraph graph;
                ThreadChannels channels;
                WorkerLogic logic(graph, channels);
                ui::NodeGraphUiAdapter adapter(graph);
                {
                    auto write = graph.write();
                    for (const auto& [key, kind] :
                         std::array{std::pair{"project", NodeKind::Project}, std::pair{"section", NodeKind::ThreadSection}}) {
                        NodeState state;
                        state.fields = *valueFromJson(fixture.at(key)).asObject();
                        static_cast<void>(write.upsert({kind, fixture.at(key).at("id").get<std::string>()}, std::move(state)));
                    }
                    for (const auto method : {"project/list", "threadSection/list"}) {
                        NodeState state;
                        state.fields = {{"loaded", true}};
                        static_cast<void>(
                            write.upsert({NodeKind::Catalog, threadBrowserKey(method, nlohmann::json::object())}, std::move(state)));
                    }
                    static_cast<void>(write.finish());
                }
                for (auto thread : fixture.at("threads")) {
                    if (thread.at("id") == "ready-child") {
                        thread.update(scenario.at("child"));
                    }
                    static_cast<void>(
                        logic.apply({DecodedMessageKind::ServerNotification, "thread/started", {}, {{"thread", valueFromJson(thread)}}}));
                }
                NodeRef parent;
                NodeRef child;
                {
                    auto read = graph.tryRead();
                    parent = read->find({NodeKind::Thread, "ready-parent"});
                    child = read->find({NodeKind::Thread, "ready-child"});
                }
                for (const auto id : {"ready-parent", "ready-child"}) {
                    static_cast<void>(
                        logic.apply({DecodedMessageKind::ServerNotification,
                                     "turn/completed",
                                     {},
                                     {{"threadId", id},
                                      {"turn", Value::Object{{"id", "finished"}, {"status", scenario.value("outcome", "completed")}}}}}));
                }
                NodeRef parentResult, childResult;
                {
                    auto read = graph.tryRead();
                    parentResult = read->find(scopedTurnNodeId("ready-parent", "finished"));
                    childResult = read->find(scopedTurnNodeId("ready-child", "finished"));
                }
                static_cast<void>(logic.inspectThread(parentResult));
                middle::ThreadPane pane;
                pane.resize(480, 780);
                pane.show();
                middle::ThreadPane::Actions actions;
                actions.browserChanged = [&] {
                    pane.refresh(*adapter.threads(parent, nullptr, &pane.browserOptions()));
                };
                pane.setActions(std::move(actions));
                pane.refresh(*adapter.threads(parent, nullptr, &pane.browserOptions()));
                const auto grouping = scenario.at("grouping").get<std::string>();
                const int groupingIndex = grouping == "projects" ? 0 : grouping == "sections" ? 1 : 2;
                auto* groupButton = pane.findChild<QToolButton*>(QStringLiteral("threadGroupingButton"));
                groupButton->menu()->actions().at(groupingIndex)->trigger();
                auto* archive = pane.findChild<QComboBox*>(QStringLiteral("threadArchiveFilter"));
                archive->setCurrentIndex(scenario.at("archive") == "all" ? 2 : 0);
                auto* search = pane.findChild<QLineEdit*>(QStringLiteral("threadTitleSearch"));
                search->setText(QString::fromStdString(scenario.at("title").get<std::string>()));
                QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
                QApplication::sendEvent(search, &enter);
                auto* tree = threadTree(pane);
                tree->expandAll();
                QApplication::processEvents();
                auto* parentItem = threadItem(tree, "ready-parent");
                auto* childItem = threadItem(tree, "ready-child");
                const auto& expected = scenario.at("expected");
                const auto label = scenario.at("label").get<std::string>();
                const auto check = [&](bool condition, const char* message) {
                    if (!condition) {
                        std::cerr << "Inspection visibility fixture: " << label << '\n';
                    }
                    passed &= require(condition, message);
                };
                check(parentItem && parentItem == tree->currentItem(), "the inspected parent remains visibly selected");
                check(bool(childItem) == expected.at("childVisible").get<bool>(), "child visibility follows the browser filter");
                check(bool(childItem && childItem->parent() == parentItem) == expected.at("childNested").get<bool>(),
                      "child placement follows the displayed hierarchy");
                for (const auto& [id, key] : std::array{std::pair{"ready-parent", "parent"},
                                                        std::pair{"ready-project", "project"},
                                                        std::pair{"ready-section", "section"}}) {
                    auto* item = threadItem(tree, id);
                    if (item) {
                        const bool attention = expected.at(key).get<bool>();
                        check(rowDotUsesColor(tree,
                                              item,
                                              QColor(attention
                                                         ? (scenario.value("outcome", "completed") == "failed" ? UiStyle::statusDanger
                                                                                                               : UiStyle::statusUninspected)
                                                         : UiStyle::statusSuccess)),
                              "painted attention follows only the displayed descendants");
                        check(item->toolTip(0).contains("not yet inspected") == attention,
                              "accessible attention matches the painted indicator");
                    }
                }
                if (parentItem) {
                    parentItem->setExpanded(false);
                    QApplication::processEvents();
                    check(parentItem->toolTip(0).contains("not yet inspected") == expected.at("parent").get<bool>(),
                          "collapsing a displayed hierarchy preserves attention");
                }
                {
                    auto read = graph.tryRead();
                    check(!valueMember(*read->state(parent), "uninspectedResult"), "inspection clears only the parent's own result");
                    check(valueMember(*read->state(child), "uninspectedResult") != nullptr, "filtering preserves the child's unread state");
                }
                if (const auto path = qEnvironmentVariable("CODEXUI_INSPECTION_SCREENSHOT_DIR"); !path.isEmpty()) {
                    check(pane.grab().save(path + "/" + QString::fromStdString(label) + "-dpr-" +
                                           QString::number(pane.devicePixelRatioF()) + ".png"),
                          "inspection visibility evidence saved");
                }
                archive->setCurrentIndex(2);
                search->clear();
                tree->expandAll();
                QApplication::processEvents();
                check(threadItem(tree, "ready-child"), "changing filters reveals the unread child");
                static_cast<void>(logic.inspectThread(childResult));
                pane.refresh(*adapter.threads(parent, nullptr, &pane.browserOptions()));
                check(!threadItem(tree, "ready-parent")->toolTip(0).contains("not yet inspected"),
                      "inspecting the responsible child clears its displayed ancestors");
                groupButton->menu()->actions().at(0)->trigger();
            }
            return passed;
        }

        bool threadIndicatorsDistinguishDirectAndIndirectActivity() {
            using namespace nodegraph;
            std::ifstream input(std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/thread-activity.json");
            const auto cases = nlohmann::json::parse(input);
            NodeGraph graph;
            ProtocolUpdater updater(graph);
            ui::NodeGraphUiAdapter adapter(graph);
            middle::ThreadPane pane;
            pane.resize(340, 650);
            pane.show();
            bool passed = true;
            const std::array ids{"indicator-origin", "indicator-fork", "indicator-nested"};
            for (const auto& entry : cases) {
                for (std::size_t index = 0; index < ids.size(); ++index) {
                    nlohmann::json fields{{"id", ids[index]}, {"name", ids[index]}, {"status", {{"type", entry.at("statuses").at(index)}}}};
                    if (index != 0) {
                        fields["forkedFromId"] = ids[index - 1];
                    }
                    static_cast<void>(
                        updater.apply({DecodedMessageKind::ServerNotification, "thread/started", {}, {{"thread", valueFromJson(fields)}}}));
                }
                pane.refresh(*adapter.threads({}));
                auto* tree = threadTree(pane);
                auto* origin = threadItem(tree, ids[0]);
                origin->setExpanded(true);
                threadItem(tree, ids[1])->setExpanded(true);
                QApplication::processEvents();
                for (std::size_t index = 0; index < ids.size(); ++index) {
                    const auto tone = entry.at("tones").at(index).get<std::string>();
                    const QColor color(tone == "active"     ? UiStyle::statusActive
                                       : tone == "indirect" ? UiStyle::statusIndirect
                                       : tone == "success"  ? UiStyle::statusSuccess
                                                            : UiStyle::threadInactive);
                    auto* item = threadItem(tree, ids[index]);
                    passed &=
                        require(rowDotUsesColor(tree, item, color), "thread indicator violates shared direct/indirect activity contract");
                    passed &= require(item->toolTip(0).contains("Indirect activity") == (tone == "indirect"),
                                      "indirect activity must have a readable tooltip and accessible description");
                }
                origin->setExpanded(false);
                QApplication::processEvents();
                const auto tone = entry.at("tones").at(0).get<std::string>();
                const QColor color(tone == "active"     ? UiStyle::statusActive
                                   : tone == "indirect" ? UiStyle::statusIndirect
                                   : tone == "success"  ? UiStyle::statusSuccess
                                                        : UiStyle::threadInactive);
                passed &= require(rowDotUsesColor(tree, origin, color), "folding must preserve direct/indirect activity indication");
            }
            return passed;
        }

        bool optimisticCreationHandsOneRowToGraphAuthority() {
            nodegraph::NodeGraph graph;
            nodegraph::NodeRef localTarget;
            nodegraph::NodeRef canonicalTarget;
            {
                auto write = graph.write();
                localTarget = write.upsert({nodegraph::NodeKind::Thread, "local-thread:1"});
                canonicalTarget = write.upsert({nodegraph::NodeKind::Thread, "created-thread"});
                static_cast<void>(write.finish());
            }
            AnimationDurationStyle normalMotion(100);
            middle::ThreadPane pane;
            pane.resize(320, 420);
            if (QTreeWidget* tree = threadTree(pane))
                tree->setStyle(&normalMotion);
            pane.beginOptimisticThread(localDraft("draft:new-thread", "creation:test", "Chosen name", "/workspace"));
            ui::ThreadListSnapshot empty;
            empty.selectedThreadId = "draft:new-thread";
            pane.refresh(empty);
            pane.show();
            QApplication::processEvents();

            QTreeWidget* tree = threadTree(pane);
            auto* animation = pane.findChild<QTimer*>(QStringLiteral("optimisticThreadAnimation"));
            QTreeWidgetItem* draft = tree && tree->topLevelItemCount() == 1 ? tree->topLevelItem(0) : nullptr;
#if QT_CONFIG(accessibility)
            QAccessibleInterface* draftAccessible = threadAccessible(tree, draft);
            const QAccessible::Id draftAccessibleId = draftAccessible ? QAccessible::uniqueId(draftAccessible) : 0;
            tests::AccessibilityEventProbe events;
#endif
            const QColor orange(QString::fromLatin1(UiStyle::statusWarning));
            if (!require(draft && animation && animation->isActive(), "dialog Continue did not immediately animate its draft row") ||
                !require(rowDotUsesColor(tree, draft, orange), "the initial optimistic row is not orange"))
                return false;

            ui::ThreadListSnapshot admitted;
            admitted.selectedThreadId = "local-thread:1";
            ui::ThreadListRow canonical;
            canonical.id = "local-thread:1";
            canonical.presentationKey = "creation:test";
            canonical.target = localTarget;
            canonical.title = "Chosen name";
            canonical.status = nodegraph::NodeStatus::Running;
            canonical.awaitingPromptConversation = true;
            canonical.pendingPromptAdmittedAtMs = QDateTime::currentMSecsSinceEpoch() - 1500;
            admitted.roots.push_back(canonical);
#if QT_CONFIG(accessibility)
            events.clear();
#endif
            pane.refresh(admitted);
            QApplication::processEvents();
            QTreeWidgetItem* promoted = tree->topLevelItem(0);
            const QColor blue(QString::fromLatin1(UiStyle::statusActive));
            if (!require(promoted == draft && animation->isActive(), "graph admission replaced or stopped the draft row") ||
                !require(promoted->data(0, Qt::UserRole).toString() == QStringLiteral("local-thread:1"),
                         "graph admission did not update the row's action identity") ||
                !require(rowDotUsesColor(tree, promoted, blue), "graph admission did not take ownership of pending feedback"))
                return false;
#if QT_CONFIG(accessibility)
            if (!require(QAccessible::accessibleInterface(draftAccessibleId) == draftAccessible &&
                             events.events(draftAccessibleId, QAccessible::SelectionAdd).isEmpty() &&
                             events.events(draftAccessibleId, QAccessible::SelectionRemove).isEmpty() &&
                             events.events(draftAccessibleId, QAccessible::Focus).isEmpty(),
                         "optimistic admission replaced or refocused its semantic item"))
                return false;
            events.clear();
#endif

            admitted.selectedThreadId = "created-thread";
            admitted.roots.front().id = "created-thread";
            admitted.roots.front().target = canonicalTarget;
            pane.refresh(admitted);
            QApplication::processEvents();
            if (!require(tree->topLevelItem(0) == draft && draft->data(0, Qt::UserRole).toString() == QStringLiteral("created-thread"),
                         "canonical attachment replaced the graph-owned row"))
                return false;
#if QT_CONFIG(accessibility)
            if (!require(QAccessible::accessibleInterface(draftAccessibleId) == draftAccessible &&
                             events.events(draftAccessibleId, QAccessible::SelectionAdd).isEmpty() &&
                             events.events(draftAccessibleId, QAccessible::SelectionRemove).isEmpty() &&
                             events.events(draftAccessibleId, QAccessible::Focus).isEmpty(),
                         "canonical promotion replaced or refocused its semantic item"))
                return false;
#endif

            admitted.roots.front().awaitingPromptConversation = false;
            admitted.roots.front().pendingPromptAdmittedAtMs.reset();
            pane.refresh(admitted);
            QApplication::processEvents();
            return require(tree->topLevelItem(0) == draft && !animation->isActive(),
                           "authoritative acknowledgement did not end the same row's "
                           "pending animation") &&
                   require(!rowDotUsesColor(tree, draft, orange), "acknowledged thread row did not return to its native color");
        }

        bool optimisticDiscardRetiresAuthorityBeforeSelectionReentry() {
            nodegraph::NodeGraph graph;
            nodegraph::NodeRef existingTarget;
            {
                auto write = graph.write();
                existingTarget = write.upsert({nodegraph::NodeKind::Thread, "existing-thread"});
                static_cast<void>(write.finish());
            }

            middle::ThreadPane pane;
            ui::ThreadListSnapshot snapshot;
            snapshot.selectedThreadId = "existing-thread";
            ui::ThreadListRow existing;
            existing.id = "existing-thread";
            existing.presentationKey = existing.id;
            existing.target = existingTarget;
            snapshot.roots.push_back(existing);
            pane.refresh(snapshot);

            int selections = 0;
            middle::ThreadPane::Actions actions;
            actions.select = [&](const nodegraph::NodeRef& target) {
                if (target != existingTarget)
                    return;
                ++selections;
                pane.discardOptimisticThread("draft:new-thread");
            };
            pane.setActions(std::move(actions));
            pane.beginOptimisticThread(localDraft("draft:new-thread", "creation:first", "First", "/workspace"));
            pane.show();
            QApplication::processEvents();

            QTreeWidget* tree = threadTree(pane);
            QTreeWidgetItem* existingItem = threadItem(tree, "existing-thread");
            if (!require(tree && existingItem, "reentrant draft-retirement fixture lacks its real row"))
                return false;
            tree->setCurrentItem(existingItem);
            QApplication::processEvents();
            if (!require(selections == 1 && !threadItem(tree, "draft:new-thread") && tree->currentItem() == existingItem &&
                             existingItem->isSelected(),
                         "draft retirement repeated or disturbed the user selection"))
                return false;

            pane.beginOptimisticThread(localDraft("draft:new-thread", "creation:second", "Second", "/workspace"));
            QApplication::processEvents();
            return require(threadItem(tree, "draft:new-thread") == tree->currentItem(),
                           "draft retirement prevented a later creation from starting");
        }

        bool pagingFollowsTheVisibleListEnd() {
            middle::ThreadPane shortPane;
            shortPane.resize(300, 500);
            int shortPageRequests = 0;
            middle::ThreadPane::Actions shortActions;
            shortActions.loadMore = [&] {
                ++shortPageRequests;
            };
            shortPane.setActions(std::move(shortActions));
            ui::ThreadListSnapshot shortSnapshot;
            for (int index = 0; index < 2; ++index) {
                ui::ThreadListRow row;
                row.id = "short-" + std::to_string(index);
                row.presentationKey = row.id;
                shortSnapshot.roots.push_back(std::move(row));
            }
            shortPane.refresh(shortSnapshot);
            shortPane.show();
            QApplication::processEvents();
            if (!require(shortPageRequests == 1, "an initially short thread page did not request more rows"))
                return false;
            shortPageRequests = 0;
            ui::ThreadListRow appended;
            appended.id = "short-2";
            appended.presentationKey = appended.id;
            shortSnapshot.roots.push_back(std::move(appended));
            shortPane.refresh(shortSnapshot);
            QApplication::processEvents();
            if (!require(shortPageRequests == 1, "a still-short appended page did not continue pagination"))
                return false;

            middle::ThreadPane pane;
            pane.resize(300, 500);
            int loadMoreRequests = 0;
            middle::ThreadPane::Actions actions;
            actions.loadMore = [&] {
                ++loadMoreRequests;
            };
            pane.setActions(std::move(actions));

            ui::ThreadListSnapshot longSnapshot;
            for (int index = 0; index < 80; ++index) {
                ui::ThreadListRow row;
                row.id = "long-" + std::to_string(index);
                row.presentationKey = row.id;
                row.title = row.id;
                row.recencyAt = 1000 - index;
                longSnapshot.roots.push_back(std::move(row));
            }
            pane.refresh(longSnapshot);
            pane.show();
            QApplication::processEvents();
            QTreeWidget* tree = threadTree(pane);
            if (!require(tree && tree->verticalScrollBar()->maximum() > 0, "long thread page did not produce a scroll range"))
                return false;
            loadMoreRequests = 0;
            tree->verticalScrollBar()->setValue(tree->verticalScrollBar()->maximum());
            QApplication::processEvents();
            if (!require(loadMoreRequests == 1,
                         "scrolling to the visible list end did not request exactly one "
                         "thread page"))
                return false;
            loadMoreRequests = 0;
            ui::ThreadListRow newest;
            newest.id = "long-newest";
            newest.presentationKey = newest.id;
            newest.title = newest.id;
            newest.recencyAt = 2000;
            longSnapshot.roots.push_back(std::move(newest));
            pane.refresh(longSnapshot);
            QApplication::processEvents();
            if (!require(loadMoreRequests == 0 && tree->verticalScrollBar()->value() == 0,
                         "a new most-recent thread was hidden or requested older history"))
                return false;
            tree->verticalScrollBar()->setValue(tree->verticalScrollBar()->maximum());
            QApplication::processEvents();
            loadMoreRequests = 0;
            appended.id = appended.presentationKey = appended.title = "long-older";
            appended.recencyAt = 500;
            longSnapshot.roots.push_back(std::move(appended));
            pane.refresh(longSnapshot);
            QApplication::processEvents();
            return require(loadMoreRequests == 1,
                           "anchor restoration requested the next thread page more than "
                           "once");
        }

        bool structuralInsertionPreservesTheViewportAnchor() {
            middle::ThreadPane pane;
            pane.resize(300, 500);
            pane.setSortCriterion(middle::ThreadPane::SortCriterion::Alphanumeric);
            ui::ThreadListSnapshot snapshot;
            for (int index = 0; index < 100; ++index) {
                ui::ThreadListRow row;
                row.id = "b-" + std::to_string(index);
                row.presentationKey = row.id;
                row.title = "B " + std::to_string(index);
                snapshot.roots.push_back(std::move(row));
            }
            pane.refresh(snapshot);
            pane.show();
            QApplication::processEvents();
            QTreeWidget* tree = threadTree(pane);
            QTreeWidgetItem* anchor = threadItem(tree, "b-50");
            if (!require(tree && anchor && tree->verticalScrollBar()->maximum() > 0, "anchor fixture did not produce a scrollable tree"))
                return false;
            tree->scrollToItem(anchor, QAbstractItemView::PositionAtTop);
            QApplication::processEvents();
            const QPoint probe(tree->viewport()->width() / 2, 0);
            const QModelIndex before = tree->indexAt(probe);
            const QString beforeId = before.data(Qt::UserRole).toString();
            const int beforeY = tree->visualRect(before).top();
            const int beforeScroll = tree->verticalScrollBar()->value();

            for (int index = 0; index < 10; ++index) {
                ui::ThreadListRow row;
                row.id = "a-" + std::to_string(index);
                row.presentationKey = row.id;
                row.title = "A " + std::to_string(index);
                snapshot.roots.push_back(std::move(row));
            }
            pane.refresh(snapshot);
            QApplication::processEvents();
            const QModelIndex after = tree->indexAt(probe);
            return require(beforeId == QStringLiteral("b-50") && after.data(Qt::UserRole).toString() == beforeId &&
                               tree->visualRect(after).top() == beforeY && tree->verticalScrollBar()->value() > beforeScroll,
                           "structural insertion moved the stable viewport anchor");
        }

        bool authoritativeSelectionWinsOverThePriorViewportAnchor() {
            middle::ThreadPane pane;
            pane.resize(300, 500);
            pane.setSortCriterion(middle::ThreadPane::SortCriterion::Alphanumeric);
            ui::ThreadListSnapshot snapshot;
            snapshot.selectedThreadId = "b-50";
            for (int index = 0; index < 100; ++index) {
                ui::ThreadListRow row;
                row.id = "b-" + std::to_string(index);
                row.presentationKey = row.id;
                row.title = "B " + std::to_string(index);
                snapshot.roots.push_back(std::move(row));
            }
            pane.refresh(snapshot);
            pane.show();
            QApplication::processEvents();
            QTreeWidget* tree = threadTree(pane);
            QTreeWidgetItem* anchor = threadItem(tree, "b-50");
            QTreeWidgetItem* nextSelection = threadItem(tree, "b-99");
            if (!require(tree && anchor && nextSelection, "selection-priority fixture did not populate the tree"))
                return false;
            tree->scrollToItem(anchor, QAbstractItemView::PositionAtTop);
            QApplication::processEvents();
            for (int index = 0; index < 10; ++index) {
                ui::ThreadListRow row;
                row.id = "a-" + std::to_string(index);
                row.presentationKey = row.id;
                row.title = "A " + std::to_string(index);
                snapshot.roots.push_back(std::move(row));
            }
            snapshot.selectedThreadId = "b-99";
            pane.refresh(snapshot);
            QApplication::processEvents();
            return require(tree->currentItem() == nextSelection && nextSelection->isSelected() &&
                               tree->visualItemRect(nextSelection).intersects(tree->viewport()->rect()),
                           "the prior viewport anchor hid the new authoritative "
                           "selection");
        }

        bool retainedSelectionRemainsVisibleAfterReparenting() {
            ui::ThreadListRow moving;
            moving.id = "moving";
            moving.presentationKey = moving.id;
            moving.title = "Moving";
            ui::ThreadListRow parent;
            parent.id = "parent";
            parent.presentationKey = parent.id;
            parent.title = "Parent";
            ui::ThreadListSnapshot snapshot;
            snapshot.selectedThreadId = moving.id;
            snapshot.roots = {moving, parent};
            middle::ThreadPane pane;
            pane.resize(300, 500);
            pane.refresh(snapshot);
            pane.show();
            QApplication::processEvents();
            QTreeWidget* tree = threadTree(pane);
            QTreeWidgetItem* movingItem = threadItem(tree, moving.id);
            if (!require(tree && movingItem && tree->currentItem() == movingItem, "reparenting fixture did not select the original row"))
                return false;

            snapshot.selectedThreadId.clear();
            parent.children.push_back(moving);
            snapshot.roots = {parent};
            pane.refresh(snapshot);
            QApplication::processEvents();
            QTreeWidgetItem* parentItem = threadItem(tree, parent.id);
            return require(threadItem(tree, moving.id) == movingItem && parentItem && movingItem->parent() == parentItem &&
                               parentItem->isExpanded() && tree->currentItem() == movingItem &&
                               tree->visualItemRect(movingItem).intersects(tree->viewport()->rect()),
                           "reparenting hid or replaced the retained current thread");
        }

        bool incrementalRootSortPreservesTheViewportAnchor() {
            nodegraph::NodeGraph graph;
            nodegraph::NodeRef selected;
            {
                auto write = graph.write();
                const nodegraph::NodeRef runtime = write.upsert({nodegraph::NodeKind::Runtime, "sort-runtime"});
                for (int index = 0; index < 100; ++index) {
                    const std::string id = "sort-" + std::to_string(index);
                    nodegraph::NodeState state;
                    state.fields.emplace("name", "Sort " + std::to_string(index));
                    state.fields.emplace("recencyAt", static_cast<std::int64_t>(index));
                    const nodegraph::NodeRef thread = write.upsert({nodegraph::NodeKind::Thread, id}, std::move(state));
                    write.relate(runtime, nodegraph::RelationKind::RootThread, thread);
                    if (index == 50)
                        selected = thread;
                }
                static_cast<void>(write.finish());
            }
            ui::NodeGraphUiAdapter adapter(graph);
            const auto snapshot = adapter.threads(selected);
            middle::ThreadPane pane;
            pane.resize(300, 500);
            if (!require(snapshot && snapshot->roots.size() == 100, "incremental-sort fixture did not project every thread"))
                return false;
            pane.refresh(*snapshot);
            pane.show();
            QApplication::processEvents();
            QTreeWidget* tree = threadTree(pane);
            QTreeWidgetItem* anchor = threadItem(tree, "sort-50");
            if (!require(tree && anchor, "incremental-sort fixture did not retain its selected row"))
                return false;
            tree->scrollToItem(anchor, QAbstractItemView::PositionAtTop);
            QApplication::processEvents();
            const QPoint probe(tree->viewport()->width() / 2, 0);
            const QModelIndex before = tree->indexAt(probe);
            const QString beforeId = before.data(Qt::UserRole).toString();
            const int beforeY = tree->visualRect(before).top();
            const auto promoted = std::ranges::find(snapshot->roots, std::string("sort-0"), &ui::ThreadListRow::id);
            if (!require(promoted != snapshot->roots.end(), "incremental-sort fixture omitted the promoted row"))
                return false;
            ui::ThreadListRow row = *promoted;
            row.recencyAt = 75;
            if (!require(pane.applyRowPresentation(row), "incremental root presentation update was rejected"))
                return false;
            QApplication::processEvents();
            const QModelIndex after = tree->indexAt(probe);
            bool passed = require(beforeId == QStringLiteral("sort-50") && after.data(Qt::UserRole).toString() == beforeId &&
                                      tree->visualRect(after).top() == beforeY,
                                  "incremental root sorting moved the stable viewport anchor");
            row.recencyAt = 99;
            passed &= require(pane.applyRowPresentation(row), "tied recency was rejected");
            QApplication::processEvents();
            passed &= require(tree->indexAt(probe).data(Qt::UserRole).toString() == beforeId, "a recency tie stole the viewport");
            row.recencyAt = 75;
            passed &= require(pane.applyRowPresentation(row), "recency demotion was rejected");
            row.recencyAt = 1000;
            passed &= require(pane.applyRowPresentation(row), "most-recent incremental update was rejected");
            QApplication::processEvents();
            passed &= require(tree->topLevelItem(0) == threadItem(tree, row.id) && tree->verticalScrollBar()->value() == 0,
                              "incremental promotion hid the new most-recent thread");
            return passed;
        }

        bool newestThreadPromotionRevealsOnce() {
            bool passed = true;
            for (const bool incremental : {false, true}) {
                for (const bool startAtTop : {false, true}) {
                    nodegraph::NodeGraph graph;
                    ui::ThreadListSnapshot snapshot;
                    {
                        auto write = graph.write();
                        for (int index = 0; index < 100; ++index) {
                            ui::ThreadListRow row;
                            row.id = row.presentationKey = row.title = std::to_string(index);
                            row.recencyAt = 100 - index;
                            row.target = write.upsert({nodegraph::NodeKind::Thread, row.id});
                            snapshot.roots.push_back(std::move(row));
                        }
                        static_cast<void>(write.finish());
                    }
                    snapshot.selectedThreadId = "50";
                    middle::ThreadPane pane;
                    pane.resize(300, 500);
                    pane.refresh(snapshot);
                    pane.show();
                    QApplication::processEvents();
                    QTreeWidget* tree = threadTree(pane);
                    QTreeWidgetItem* promoted = threadItem(tree, "50");
                    if (!require(tree && promoted, "promotion fixture is missing its thread"))
                        return false;
                    tree->scrollToItem(startAtTop ? tree->topLevelItem(0) : promoted, QAbstractItemView::PositionAtTop);
                    QApplication::processEvents();
                    auto& row = snapshot.roots[50];
                    const auto apply = [&] {
                        if (incremental)
                            passed &= require(pane.applyRowPresentation(row), "prompt promotion update was rejected");
                        else
                            pane.refresh(snapshot);
                        QApplication::processEvents();
                    };
                    row.recencyAt = 1000;
                    apply();
                    passed &= require(tree->topLevelItem(0) == promoted && tree->visualItemRect(promoted).top() == 0 &&
                                          tree->verticalScrollBar()->value() == 0,
                                      "prompt-promoted thread was left above the viewport");
                    tree->scrollToItem(threadItem(tree, "70"), QAbstractItemView::PositionAtTop);
                    QApplication::processEvents();
                    const int detachedScroll = tree->verticalScrollBar()->value();
                    row.status = nodegraph::NodeStatus::Running;
                    apply();
                    row.recencyAt = 1001;
                    apply();
                    passed &=
                        require(tree->verticalScrollBar()->value() == detachedScroll, "already-first thread updates stole the viewport");
                    if (!incremental) {
                        snapshot.selectedThreadId = "70";
                        pane.refresh(snapshot);
                        QApplication::processEvents();
                        snapshot.roots.erase(snapshot.roots.begin() + 50);
                        QTreeWidgetItem* anchor = threadItem(tree, "70");
                        const int anchorY = tree->visualItemRect(anchor).top();
                        pane.refresh(snapshot);
                        QApplication::processEvents();
                        passed &= require(tree->visualItemRect(anchor).top() == anchorY, "removing the newest thread stole the viewport");
                    }
                }
            }
            return passed;
        }

        class ViewportPaintProbe final : public QObject {
        public:
            void reset(QAbstractItemView* nextView, QRect nextAllowed = {}) {
                view = nextView;
                allowed = nextAllowed;
                paints = 0;
                bounded = true;
            }

            int paints = 0;
            bool bounded = true;

        protected:
            bool eventFilter(QObject* watched, QEvent* event) override {
                if (view && watched == view->viewport() && event->type() == QEvent::Paint) {
                    ++paints;
                    if (!allowed.isNull()) {
                        const QRect dirty = static_cast<QPaintEvent*>(event)->region().boundingRect();
                        bounded = bounded && allowed.adjusted(-2, -2, 2, 2).contains(dirty);
                    }
                }
                return false;
            }

        private:
            QPointer<QAbstractItemView> view;
            QRect allowed;
        };

        void settleThreadPane() {
            for (int pass = 0; pass < 4; ++pass) {
                QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                QApplication::processEvents(QEventLoop::AllEvents, 10);
            }
        }

        void waitThreadPane(int milliseconds) {
            QEventLoop loop;
            QTimer::singleShot(milliseconds, &loop, &QEventLoop::quit);
            loop.exec();
            settleThreadPane();
        }

        quint64 imageChecksum(const QImage& image) {
            quint64 result = 1469598103934665603ULL;
            const uchar* bits = image.constBits();
            for (qsizetype offset = 0; offset < image.sizeInBytes(); offset += 97) {
                result ^= bits[offset];
                result *= 1099511628211ULL;
            }
            return result ^ static_cast<quint64>(image.width()) ^ (static_cast<quint64>(image.height()) << 32U);
        }

        std::string benchmarkThreadId(std::size_t index) {
            std::ostringstream value;
            value << "thread-" << std::setw(6) << std::setfill('0') << index;
            return value.str();
        }

#if defined(__SANITIZE_ADDRESS__)
        constexpr bool InstrumentedBuild = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
        constexpr bool InstrumentedBuild = true;
#else
        constexpr bool InstrumentedBuild = false;
#endif
#else
        constexpr bool InstrumentedBuild = false;
#endif

        bool threadPerformanceProfile(std::size_t count, qreal expectedDpr, bool enforceGates, bool grouped = false) {
            QStringList failures;
            const auto gate = [&failures](bool condition, QString message) {
                if (condition)
                    return;
                failures.push_back(std::move(message));
                std::cerr << "THREAD PERFORMANCE GATE FAILED: " << failures.back().toStdString() << '\n';
            };

            nodegraph::NodeGraph graph;
            nodegraph::NodeRef selected;
            nodegraph::NodeRef offscreenThread;
            {
                auto write = graph.write();
                const nodegraph::NodeRef runtime = write.upsert({nodegraph::NodeKind::Runtime, "runtime"});
                std::vector<nodegraph::NodeRef> projects;
                if (grouped) {
                    for (int i = 0; i != 10; ++i) {
                        nodegraph::NodeState state;
                        state.fields.emplace("name", "Project " + std::to_string(i));
                        projects.push_back(write.upsert({nodegraph::NodeKind::Project, std::to_string(i)}, std::move(state)));
                    }
                    for (const auto method : {"project/list", "threadSection/list"}) {
                        nodegraph::NodeState state;
                        state.fields.emplace("loaded", true);
                        static_cast<void>(write.upsert({nodegraph::NodeKind::Catalog, threadBrowserKey(method, nlohmann::json::object())},
                                                       std::move(state)));
                    }
                }
                for (std::size_t index = 0; index < count; ++index) {
                    nodegraph::NodeState state;
                    const std::string id = benchmarkThreadId(index);
                    state.fields.emplace("name", "Thread " + id);
                    state.fields.emplace("cwd", "/workspace/" + id);
                    state.fields.emplace("createdAt", static_cast<std::int64_t>(index + 1));
                    state.fields.emplace("recencyAt", static_cast<std::int64_t>(index + 1));
                    const nodegraph::NodeRef thread = write.upsert({nodegraph::NodeKind::Thread, id}, std::move(state));
                    write.relate(runtime, nodegraph::RelationKind::RootThread, thread);
                    if (grouped)
                        write.relate(thread, nodegraph::RelationKind::ProjectMembership, projects[index % projects.size()]);
                    offscreenThread = thread;
                    if (index == count / 2)
                        selected = thread;
                }
                static_cast<void>(write.finish());
            }

            ui::NodeGraphUiAdapter adapter(graph);
            QElapsedTimer adapterTimer;
            adapterTimer.start();
            const ui::ThreadBrowserOptions browser;
            const std::optional<ui::ThreadListSnapshot> snapshot = adapter.threads(selected, nullptr, grouped ? &browser : nullptr);
            const qint64 adapterMicros = adapterTimer.nsecsElapsed() / 1000;
            const auto countThreads = [&](const auto& self, const std::vector<ui::ThreadListRow>& rows) -> std::size_t {
                std::size_t total = 0;
                for (const auto& row : rows)
                    total += (row.kind == ui::ThreadRowKind::Thread) + self(self, row.children);
                return total;
            };
            gate(snapshot && countThreads(countThreads, snapshot->roots) == count,
                 QStringLiteral("actual graph projection lost thread rows"));
            if (!snapshot)
                return false;

            middle::ThreadPane pane;
            pane.resize(320, 520);
            const int fixedWidgets = pane.findChildren<QWidget*>().size();
            const int fixedDocuments = pane.findChildren<QTextDocument*>().size();
            auto* view = pane.findChild<QAbstractItemView*>(QStringLiteral("threadList"));
            gate(view != nullptr, QStringLiteral("thread item view missing"));
            if (!view)
                return false;
            installAnimationDurationStyle(*view, 100);

            ViewportPaintProbe paints;
            qApp->installEventFilter(&paints);
            paints.reset(view);
            QElapsedTimer populationTimer;
            populationTimer.start();
            pane.refresh(*snapshot);
            if (grouped)
                qobject_cast<QTreeWidget*>(view)->expandAll();
            pane.show();
            settleThreadPane();
            const qint64 populationMicros = populationTimer.nsecsElapsed() / 1000;
            const qreal actualDpr = pane.devicePixelRatioF();
            const int populatedWidgets = pane.findChildren<QWidget*>().size();
            const int documents = pane.findChildren<QTextDocument*>().size();
            const int rootRows = view->model()->rowCount();
            const std::function<int(const QModelIndex&)> countIndexWidgets = [&](const QModelIndex& parent) {
                int result = 0;
                for (int row = 0; row < view->model()->rowCount(parent); ++row) {
                    const QModelIndex index = view->model()->index(row, 0, parent);
                    result += view->indexWidget(index) != nullptr;
                    result += countIndexWidgets(index);
                }
                return result;
            };
            const int indexWidgets = countIndexWidgets({});

            QTreeWidget* tree = qobject_cast<QTreeWidget*>(view);
            qint64 resizeMicros = 0;
            bool resizeStable = true;
            if (grouped && tree && tree->topLevelItemCount() > 1) {
                tree->scrollToTop();
                settleThreadPane();
                auto* upper = tree->topLevelItem(0);
                auto* following = tree->topLevelItem(1);
                const QRect upperBefore = tree->visualItemRect(upper);
                const QRect followingBefore = tree->visualItemRect(following);
                const auto drag = [&](int delta) {
                    const QPoint origin =
                        view->viewport()->mapToGlobal(QPoint(view->viewport()->width() / 2, tree->visualItemRect(upper).bottom()));
                    QMouseEvent press(QEvent::MouseButtonPress,
                                      view->viewport()->mapFromGlobal(origin),
                                      origin,
                                      Qt::LeftButton,
                                      Qt::LeftButton,
                                      Qt::NoModifier);
                    QApplication::sendEvent(view->viewport(), &press);
                    const QPoint destination = origin + QPoint(0, delta);
                    QMouseEvent move(QEvent::MouseMove,
                                     view->viewport()->mapFromGlobal(destination),
                                     destination,
                                     Qt::NoButton,
                                     Qt::LeftButton,
                                     Qt::NoModifier);
                    QApplication::sendEvent(view->viewport(), &move);
                    QApplication::processEvents();
                    QMouseEvent release(QEvent::MouseButtonRelease,
                                        view->viewport()->mapFromGlobal(destination),
                                        destination,
                                        Qt::LeftButton,
                                        Qt::NoButton,
                                        Qt::NoModifier);
                    QApplication::sendEvent(view->viewport(), &release);
                    QApplication::processEvents();
                };
                QElapsedTimer timer;
                timer.start();
                drag(-12);
                resizeMicros = timer.nsecsElapsed() / 1000;
                resizeStable = tree->visualItemRect(upper) == QRect(upperBefore.topLeft(), upperBefore.size() - QSize(0, 12)) &&
                               tree->visualItemRect(following) == followingBefore.translated(0, -12);
                drag(12);
                resizeStable &= tree->visualItemRect(upper) == upperBefore && tree->visualItemRect(following) == followingBefore;
            }
            QTreeWidgetItem* selectedItem = tree ? threadItem(tree, snapshot->selectedThreadId) : nullptr;
            const QModelIndex selectedIndex = selectedItem ? tree->indexFromItem(selectedItem) : QModelIndex{};
            gate(selectedIndex.isValid(), QStringLiteral("authoritative selection is absent from the tree"));
            view->setCurrentIndex(selectedIndex);
            view->scrollTo(selectedIndex, QAbstractItemView::PositionAtCenter);
            view->setFocus();
            settleThreadPane();
            const int anchorX = view->viewport()->width() / 2;
            const QModelIndex anchorBefore = view->indexAt(QPoint(anchorX, 1));
            const QString anchorIdBefore = anchorBefore.data(Qt::UserRole).toString();
            const int anchorYBefore = anchorBefore.isValid() ? view->visualRect(anchorBefore).top() : 0;
            const int scrollBefore = view->verticalScrollBar()->value();
            const QPersistentModelIndex persistentSelected(selectedIndex);
            const quint64 pixelsBefore = imageChecksum(view->viewport()->grab().toImage());

            int modelMutations = 0;
            const auto mutation = [&modelMutations] {
                ++modelMutations;
            };
            QObject::connect(view->model(), &QAbstractItemModel::modelReset, &pane, mutation);
            QObject::connect(view->model(), &QAbstractItemModel::layoutChanged, &pane, mutation);
            QObject::connect(view->model(), &QAbstractItemModel::rowsInserted, &pane, [&modelMutations] {
                ++modelMutations;
            });
            QObject::connect(view->model(), &QAbstractItemModel::rowsRemoved, &pane, [&modelMutations] {
                ++modelMutations;
            });
            QObject::connect(view->model(), &QAbstractItemModel::rowsMoved, &pane, [&modelMutations] {
                ++modelMutations;
            });
            QObject::connect(view->model(), &QAbstractItemModel::dataChanged, &pane, [&modelMutations] {
                ++modelMutations;
            });

            paints.reset(view);
            QElapsedTimer noOpTimer;
            noOpTimer.start();
            pane.refresh(*snapshot);
            settleThreadPane();
            const qint64 noOpMicros = noOpTimer.nsecsElapsed() / 1000;
            const int noOpPaints = paints.paints;
            const QModelIndex anchorAfter = view->indexAt(QPoint(anchorX, 1));
            const bool noOpStable = modelMutations == 0 && persistentSelected.isValid() && persistentSelected == view->currentIndex() &&
                                    view->verticalScrollBar()->value() == scrollBefore &&
                                    anchorAfter.data(Qt::UserRole).toString() == anchorIdBefore &&
                                    (!anchorAfter.isValid() || view->visualRect(anchorAfter).top() == anchorYBefore) &&
                                    imageChecksum(view->viewport()->grab().toImage()) == pixelsBefore;

            ui::ThreadListRow offscreen = *adapter.threadRow(offscreenThread);
            offscreen.awaitingPromptConversation = true;
            offscreen.pendingPromptAdmittedAtMs = QDateTime::currentMSecsSinceEpoch() - 1500;
            paints.reset(view);
            const bool offscreenApplied = pane.applyRowPresentation(offscreen);
            settleThreadPane();
            paints.reset(view);
            waitThreadPane(170);
            const int offscreenAnimationPaints = paints.paints;
            auto* animation = pane.findChild<QTimer*>(QStringLiteral("optimisticThreadAnimation"));
            const bool offscreenTimerActive = animation && animation->isActive();
            offscreen.awaitingPromptConversation = false;
            offscreen.pendingPromptAdmittedAtMs.reset();
            static_cast<void>(pane.applyRowPresentation(offscreen));
            settleThreadPane();

            const auto selectedRow = adapter.threadRow(selected);
            gate(selectedRow.has_value(), QStringLiteral("selected row is absent from the snapshot"));
            ui::ThreadListRow visible = selectedRow.value_or(ui::ThreadListRow{});
            visible.awaitingPromptConversation = true;
            visible.pendingPromptAdmittedAtMs = QDateTime::currentMSecsSinceEpoch() - 1500;
            QRect visibleRect = view->visualRect(view->currentIndex());
            visibleRect.setLeft(view->viewport()->rect().left());
            visibleRect.setRight(view->viewport()->rect().right());
            const bool visibleApplied = pane.applyRowPresentation(visible);
            settleThreadPane();
            QAbstractItemView* visibleView = view;
            for (auto* body : pane.findChildren<QTreeView*>("projectThreadBody")) {
                QModelIndex root = view->currentIndex();
                while (root.parent().isValid()) {
                    root = root.parent();
                }
                if (body->rootIndex() == root) {
                    visibleView = body;
                }
            }
            if (visibleView != view) {
                visibleRect = visibleView->visualRect(view->currentIndex());
                visibleRect.setLeft(0);
                visibleRect.setWidth(visibleView->viewport()->width());
            }
            paints.reset(visibleView, visibleRect);
            constexpr int AnimationTicks = 6;
            int visibleAnimationTicks = 0;
            QEventLoop animationLoop;
            QElapsedTimer animationWindow;
            const auto tick = QObject::connect(animation, &QTimer::timeout, &animationLoop, [&] {
                if (++visibleAnimationTicks == AnimationTicks) {
                    animation->stop();
                    animationLoop.quit();
                }
            });
            animationWindow.start();
            QTimer::singleShot(2000, &animationLoop, &QEventLoop::quit);
            animationLoop.exec();
            const qint64 visibleAnimationMillis = animationWindow.elapsed();
            QObject::disconnect(tick);
            settleThreadPane();
            const int visibleAnimationPaints = paints.paints;
            const bool visiblePaintsBounded = paints.bounded;
            visible.awaitingPromptConversation = false;
            visible.pendingPromptAdmittedAtMs.reset();
            static_cast<void>(pane.applyRowPresentation(visible));
            settleThreadPane();

            std::cout << "THREAD_PROFILE grouped=" << grouped << " rows=" << count << " expected_dpr=" << expectedDpr
                      << " actual_dpr=" << actualDpr << " adapter_us=" << adapterMicros << " population_us=" << populationMicros
                      << " fixed_widgets=" << fixedWidgets << " populated_widgets=" << populatedWidgets << " index_widgets=" << indexWidgets
                      << " documents=" << documents << " no_op_us=" << noOpMicros << " no_op_paints=" << noOpPaints
                      << " no_op_stable=" << noOpStable << " resize_us=" << resizeMicros << " resize_stable=" << resizeStable
                      << " offscreen_animation_paints=" << offscreenAnimationPaints << " offscreen_timer_active=" << offscreenTimerActive
                      << " visible_animation_paints=" << visibleAnimationPaints << " visible_animation_ticks=" << visibleAnimationTicks
                      << " visible_animation_ms=" << visibleAnimationMillis << " visible_paints_bounded=" << visiblePaintsBounded
                      << '\n';

            gate(std::abs(actualDpr - expectedDpr) < 0.02, QStringLiteral("actual DPR did not match the requested profile"));
            gate(rootRows == static_cast<int>(snapshot->roots.size()), QStringLiteral("thread model cardinality is not exact"));
            gate(offscreenApplied && visibleApplied, QStringLiteral("exact row update was rejected"));
            if (enforceGates) {
                const qint64 scaleAllowance = InstrumentedBuild ? 4 : 1;
                gate(indexWidgets == 0, QStringLiteral("thread rows retained index widgets"));
                gate(resizeStable && testing::timingLimit(resizeMicros < 100000 * scaleAllowance),
                     QStringLiteral("project resizing changed following card sizes or exceeded the 100ms complete gesture budget"));
                const int projectBodies = pane.findChildren<QTreeView*>("projectThreadBody").size();
                gate(projectBodies <= 3 && populatedWidgets <= fixedWidgets + 12 * projectBodies + 4,
                     QStringLiteral("QWidget residency grew with thread count"));
                gate(documents == fixedDocuments, QStringLiteral("thread rows retained QTextDocuments"));
                gate(noOpStable && noOpPaints == 0, QStringLiteral("semantic no-op changed model, pixels, focus, or anchor"));
                gate(codexui::testing::timingLimit(noOpMicros <= 100000 * scaleAllowance),
                     QStringLiteral("10k semantic no-op exceeded the work budget"));
                gate(codexui::testing::timingLimit(adapterMicros <= 500000 * scaleAllowance),
                     QStringLiteral("thread projection exceeded the quantitative budget"));
                gate(codexui::testing::timingLimit(populationMicros <= 2000000 * scaleAllowance),
                     QStringLiteral("thread population exceeded the quantitative budget"));
                gate(!offscreenTimerActive && offscreenAnimationPaints == 0,
                     QStringLiteral("offscreen animation retained timer or paint work"));
                gate(visibleAnimationTicks == AnimationTicks && visibleAnimationPaints >= 2 && visibleAnimationPaints <= 8 &&
                         visiblePaintsBounded,
                     QStringLiteral("visible animation did not remain row-local"));
            }
            qApp->removeEventFilter(&paints);
            return failures.isEmpty();
        }

    } // namespace
} // namespace codexui::codex

int main(int argc, char** argv) {
    QApplication application(argc, argv);
    if (const int points = qEnvironmentVariableIntValue("CODEXUI_GROUP_FONT"); points > 0) {
        auto font = application.font();
        font.setPointSize(points);
        application.setFont(font);
        application.setStyleSheet(codexui::UiStyle::applicationStyleSheet());
    }
    QTemporaryDir settings;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    const bool heightRestart = argc == 4 && std::string_view(argv[1]) == "--project-height";
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, heightRestart ? QString::fromLocal8Bit(argv[3]) : settings.path());
    bool passed = true;
    if (heightRestart) {
        passed = codexui::codex::projectHeightRestartPhase(QString::fromLocal8Bit(argv[2]));
    } else if (argc >= 3) {
        const std::size_t count = std::max<std::size_t>(1, std::strtoull(argv[1], nullptr, 10));
        const qreal expectedDpr = std::max(0.1, std::strtod(argv[2], nullptr));
        const bool enforceGates = argc < 4 || std::string_view(argv[3]) != "baseline";
        passed =
            codexui::codex::threadPerformanceProfile(count, expectedDpr, enforceGates, argc >= 5 && std::string_view(argv[4]) == "grouped");
    } else {
        const QString expectedDprValue = qEnvironmentVariable("CODEXUI_EXPECTED_DPR");
        if (!expectedDprValue.isEmpty()) {
            bool validDpr = false;
            const qreal expectedDpr = expectedDprValue.toDouble(&validDpr);
            QWidget probe;
            probe.show();
            QApplication::processEvents();
            passed &= codexui::codex::require(validDpr && std::abs(probe.devicePixelRatioF() - expectedDpr) < 0.02,
                                              "ThreadPane visual test did not run at its requested DPR");
        }
        passed &= codexui::codex::forkNamesPreserveTheirLineage();
        passed &= codexui::codex::groupLabelsIdentifyDestinationsWithoutRoutineIds();
        passed &= codexui::codex::localDraftsUseOneGroupingProjection();
        passed &= codexui::codex::groupedThreadsPreserveIdentityAndInteractions();
        passed &= codexui::codex::manualProjectsFollowCatalogOrder();
        passed &= codexui::codex::forkHierarchyIgnoresRootReadOrder();
        passed &= codexui::codex::selectedChildRetainsRootAndCanonicalIdentity();
        passed &= codexui::codex::accessibilityFollowsTheNativeHierarchy();
        passed &= codexui::codex::presentationLifetimeFollowsExactThreadIncarnation();
        passed &= codexui::codex::sortingAndPromptAnimationAreFixed();
        passed &= codexui::codex::reducedMotionStopsThreadFeedbackAtTheStyleBoundary();
        passed &= codexui::codex::projectBodiesCapVisibleRows();
        passed &= codexui::codex::projectGapsResizeOnlyTheUpperCard();
        passed &= codexui::codex::projectHeightsSurviveRestart();
        passed &= codexui::codex::projectResizingRefreshesVisibleFeedback();
        passed &= codexui::codex::projectDisclosureRestoresCollapsedGeometry();
        passed &= codexui::codex::groupsReportDescendantThreadStatus();
        passed &= codexui::codex::selectedThreadUsesSemanticSurface();
        passed &= codexui::codex::threadDisclosureIsReadyOnFirstPresentation();
        passed &= codexui::codex::threadRowsConsumeCanonicalStatusTone();
        passed &= codexui::codex::threadIndicatorsDistinguishDirectAndIndirectActivity();
        passed &= codexui::codex::uninspectedResultsFollowCompletionAndInspection();
        passed &= codexui::codex::inspectionAttentionFollowsThePresentedHierarchy();
        passed &= codexui::codex::optimisticCreationHandsOneRowToGraphAuthority();
        passed &= codexui::codex::optimisticDiscardRetiresAuthorityBeforeSelectionReentry();
        passed &= codexui::codex::pagingFollowsTheVisibleListEnd();
        passed &= codexui::codex::structuralInsertionPreservesTheViewportAnchor();
        passed &= codexui::codex::authoritativeSelectionWinsOverThePriorViewportAnchor();
        passed &= codexui::codex::retainedSelectionRemainsVisibleAfterReparenting();
        passed &= codexui::codex::incrementalRootSortPreservesTheViewportAnchor();
        passed &= codexui::codex::newestThreadPromotionRevealsOnce();
        if (passed) {
            std::cout << "NodeGraph ThreadPane UI tests passed\n";
        }
    }
    return passed ? EXIT_SUCCESS : EXIT_FAILURE;
}
