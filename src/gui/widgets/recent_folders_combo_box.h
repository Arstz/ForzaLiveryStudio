#pragma once

#include <QComboBox>

namespace gui {

class RecentFoldersComboBox final : public QComboBox {
public:
    RecentFoldersComboBox(const QString &settingsKey, QWidget *parent);

    void rememberFolder(const QString &directory);

private:
    QString settingsKey_;
};

} // namespace gui
