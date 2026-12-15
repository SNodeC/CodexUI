// SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
#pragma once
#include "codex/ui/UiStyle.h"
#include "manager/Profile.h"

#include <functional>
#include <qcontainerfwd.h>
#include <qlist.h>

class QWidget;

namespace codexui::manager {
    class ProfileEditor final : public UiStyle::ScrollFormDialog {
    public:
        ProfileEditor(Profile profile, QVector<Profile> others, QWidget* parent = nullptr);
        [[nodiscard]] Profile profile() const;

    private:
        int revision_ = 0;
        Profile profile_;
        QVector<Profile> others_;
        QVector<std::function<void(Profile&)>> readers_;
    };
} // namespace codexui::manager
