#include "recent_folders_combo_box.h"

#include <QDir>
#include <QFileInfo>
#include <QSettings>
#include <QSignalBlocker>
#include <QStyle>

#include <algorithm>

namespace gui {
namespace {

constexpr int kMaximumRecentFolders = 10;

} // namespace

RecentFoldersComboBox::RecentFoldersComboBox(const QString &settingsKey, QWidget *parent)
    : QComboBox(parent), settingsKey_(settingsKey) {
    setProperty("uiCompactDropDown", true);
    setStyleSheet(QStringLiteral("QComboBox { padding-right: 0; }"));
    setPlaceholderText(QStringLiteral("Recent folders"));
    setToolTip(QStringLiteral("Recently visited folders"));
    setMaxVisibleItems(kMaximumRecentFolders);
    setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    setSizePolicy(QSizePolicy::Fixed, sizePolicy().verticalPolicy());
}

void RecentFoldersComboBox::rememberFolder(const QString &directory) {
    QSettings settings;
    const QStringList savedFolders = settings.value(settingsKey_).toStringList();
    const QIcon folderIcon = style()->standardIcon(QStyle::SP_DirIcon);
    const QSignalBlocker blocker(this);
    QStringList folders;

    if (!directory.isEmpty()) {
        folders.push_back(directory);
    }
    for (const QString &path : savedFolders) {
        if (folders.size() >= kMaximumRecentFolders) {
            break;
        }
        if (path.isEmpty()) {
            continue;
        }
        const QDir savedFolder(QFileInfo(path).absoluteFilePath());
        const bool duplicate = std::any_of(folders.cbegin(), folders.cend(), [&savedFolder](const QString &folder) {
            return QDir(folder) == savedFolder;
        });
        if (!duplicate) {
            folders.push_back(savedFolder.absolutePath());
        }
    }
    if (!directory.isEmpty()) {
        settings.setValue(settingsKey_, folders);
    }
    clear();
    for (const QString &folder : folders) {
        const QString label = QDir::toNativeSeparators(folder);

        addItem(folderIcon, label, folder);
        setItemData(count() - 1, label, Qt::ToolTipRole);
    }
    setCurrentIndex(-1);
}

} // namespace gui
