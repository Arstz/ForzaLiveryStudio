#include "file_picker_style.h"
#include "main_window.h"
#include "theme_manager.h"

#include <QApplication>
#include <QEventLoop>
#include <QFileDialog>
#include <QTemporaryDir>
#include <QTextStream>
#include <QTimer>
#include <stdexcept>

namespace {

void require(bool condition, const char *message) {
    if (!condition) {
        QTextStream(stderr) << message << Qt::endl;
        throw std::runtime_error(message);
    }
}

void click(QWidget *widget, QPoint point, Qt::MouseButton button = Qt::LeftButton) {
    QMouseEvent press(QEvent::MouseButtonPress, point, widget->mapToGlobal(point), button, button, {});
    QApplication::sendEvent(widget, &press);
    QMouseEvent release(QEvent::MouseButtonRelease, point, widget->mapToGlobal(point), button, Qt::NoButton, {});
    QApplication::sendEvent(widget, &release);
    QApplication::processEvents();
}

void enter(QWidget *widget) {
    require(widget != nullptr, "No widget has keyboard focus");
    QKeyEvent press(QEvent::KeyPress, Qt::Key_Return, {});
    QApplication::sendEvent(widget, &press);
    QKeyEvent release(QEvent::KeyRelease, Qt::Key_Return, {});
    QApplication::sendEvent(widget, &release);
    QApplication::processEvents();
}

void verifyFilePickerPath() {
    QTemporaryDir temporary;
    const QDir root(temporary.path());
    const QString folderName = QStringLiteral("Target folder");
    const QString filename = QStringLiteral("project.3so");
    require(temporary.isValid() && root.mkdir(folderName), "Could not create file picker folders");

    QFileDialog dialog;
    dialog.setOption(QFileDialog::DontUseNativeDialog);
    dialog.setAcceptMode(QFileDialog::AcceptSave);
    dialog.setDirectory(root.absolutePath());
    dialog.selectFile(filename);
    dialog.setAttribute(Qt::WA_DontShowOnScreen);
    dialog.show();
    gui::styleFilePicker(dialog);
    QApplication::processEvents();

    auto *path = dialog.findChild<QLineEdit *>("filePickerPath");
    auto *recent = dialog.findChild<QComboBox *>("filePickerRecentFolders");
    auto *back = dialog.findChild<QToolButton *>("backButton");
    require(path && path->isVisible() && recent && recent->isVisible() && !recent->isEditable() && back,
            "File picker is missing separate folder controls");
    require(path->text() == QDir::toNativeSeparators(root.absolutePath()), "Path field missed the initial folder");
    path->setFocus();
    path->setText(QDir::toNativeSeparators(root.absoluteFilePath(folderName)));
    enter(path);
    require(dialog.isVisible() && dialog.directory() == QDir(root.filePath(folderName)),
            "Enter did not navigate to the typed folder");
    require(dialog.selectedFiles() == QStringList{root.filePath(folderName + '/' + filename)},
            "Folder navigation lost the save filename");

    path->setText(QStringLiteral("Missing folder"));
    enter(path);
    require(dialog.isVisible() && dialog.directory() == QDir(root.filePath(folderName)),
            "An invalid path changed folders or accepted the dialog");
    back->click();
    require(dialog.directory() == root && path->text() == QDir::toNativeSeparators(root.absolutePath()),
            "Back did not restore the directory and path text");
    const int recentIndex = recent->findData(root.absoluteFilePath(folderName));
    require(recentIndex >= 0, "Recent folders did not remember the typed destination");
    recent->setCurrentIndex(recentIndex);
    require(QMetaObject::invokeMethod(recent, "activated", Q_ARG(int, recentIndex)),
            "Could not activate a recent folder");
    require(dialog.directory() == QDir(root.filePath(folderName)) && recent->currentIndex() == -1
            && path->text() == QDir::toNativeSeparators(root.absoluteFilePath(folderName)),
            "Recent folder did not update the directory and independent path field");
}

void verifyToolSettings(gui::MainWindow &window) {
    auto *canvas = dynamic_cast<gui::ProjectCanvas *>(window.findChild<QWidget *>("ProjectCanvas"));
    auto *toolbar = window.findChild<QToolBar *>("ToolSettingsBar");
    require(canvas && toolbar, "Canvas or Tool Settings is missing");
    const QSize rowSize = toolbar->size();
    for (const QString &tool : {"pen", "lining", "bucket", "move", "select", "transform", "pipette", "rotate"}) {
        window.findChild<QAction *>("tool_" + tool)->trigger();
        QApplication::processEvents();
        require(toolbar->size() == rowSize, "Tool Settings changes dimensions between tools");
        require(toolbar->width() == window.contentsRect().width(), "Tool Settings does not span the window");
    }
    QApplication::setActiveWindow(&window);
    window.findChild<QAction *>("tool_pen")->trigger();
    canvas->setFocus();
    bool penFill = false;
    canvas->setPenFillRequestedCallback([&](const auto &, const auto &, bool) { penFill = true; });
    const QPoint start(canvas->width() / 4, canvas->height() / 3);
    const QPoint second(canvas->width() * 3 / 4, start.y());
    const QPoint third(second.x(), canvas->height() * 2 / 3);
    click(canvas, start);
    click(canvas, second);
    click(canvas, third);
    click(canvas, start);
    auto *mode = window.findChild<QComboBox *>("toolSettings.contourFillMode");
    mode->setFocus();
    mode->setCurrentIndex(1);
    QMetaObject::invokeMethod(mode, "activated", Q_ARG(int, 1));
    require(QApplication::focusWidget() == canvas, "Pen mode did not return focus to the canvas");
    enter(QApplication::focusWidget());
    require(penFill, "Enter did not request Pen fill after changing its mode");
    canvas->setPenFillRunning(false);
    window.findChild<QAction *>("tool_lining")->trigger();
    bool liningFill = false;
    canvas->setLiningFillRequestedCallback([&](const auto &, double, const auto &) { liningFill = true; });
    click(canvas, start);
    click(canvas, second);
    click(canvas, second, Qt::RightButton);
    auto *width = window.findChild<QDoubleSpinBox *>("toolSettings.liningWidth");
    auto *editor = width->findChild<QLineEdit *>();
    width->setFocus();
    require(width->hasFocus() || editor->hasFocus(), "Numeric field cannot receive focus");
    click(editor, editor->rect().center());
    require(width->hasFocus() || editor->hasFocus(), "Numeric field cannot retain focus for typing");
    editor->setText(width->locale().toString(12.5, 'f', 2));
    enter(QApplication::focusWidget());
    require(QApplication::focusWidget() == canvas && canvas->liningWidth() == 12.5,
            "Committing a typed width did not apply it and return canvas focus");
    require(!liningFill, "Committing a typed width also requested a fill");
    enter(QApplication::focusWidget());
    require(liningFill, "Enter did not request Lining fill after changing width");
    canvas->setLiningFillRunning(false);
    auto *slider = window.findChild<QSlider *>("toolSettings.liningWidth.slider");
    slider->setFocus();
    click(slider, QPoint(slider->width() / 2, slider->height() / 2));
    require(QApplication::focusWidget() == canvas, "Slider edit did not return canvas focus");
    window.findChild<QAction *>("tool_move")->trigger();
    auto *check = window.findChild<QCheckBox *>("toolSettings.moveToolAutoSelect");
    check->setFocus();
    click(check, QPoint(8, check->height() / 2));
    require(QApplication::focusWidget() == canvas, "Checkbox edit did not return canvas focus");
}

void saveLegacyMaximizedLayout() {
    QMainWindow legacy;
    legacy.setAttribute(Qt::WA_DontShowOnScreen);
    legacy.resize(3000, 1800);
    auto *tools = legacy.addToolBar("Tools");
    tools->setObjectName("MainToolBar");
    auto *settings = legacy.addToolBar("Tool Settings");
    settings->setObjectName("ToolSettingsBar");
    settings->setMinimumHeight(4096);
    legacy.layout()->setGeometry(legacy.rect());
    legacy.setWindowState(Qt::WindowMaximized);
    QSettings().setValue("layout/state", legacy.saveState());
    QSettings().setValue("layout/geometry", legacy.saveGeometry());
}

void verifyDockLayout(gui::MainWindow &window) {
    constexpr int kDockCycles = 8;
    const QList<QDockWidget *> docks{window.findChild<QDockWidget *>("HeaderMetadataDock"),
                                    window.findChild<QDockWidget *>("ProjectDock"),
                                    window.findChild<QDockWidget *>("BufferDock")};
    const QSize minimum = window.minimumSizeHint();
    const QSize available = window.screen()->availableGeometry().size();
    auto *reset = window.findChild<QAction *>("reset_layout");

    require(reset != nullptr && !docks.contains(nullptr), "Dock layout controls are missing");
    for (QDockWidget *dock : window.findChildren<QDockWidget *>()) dock->setAttribute(Qt::WA_DontShowOnScreen);
    window.setDockOptions(window.dockOptions() & ~QMainWindow::AnimatedDocks);
    for (int iteration = 0; iteration < kDockCycles; ++iteration) {
        for (QDockWidget *dock : docks) {
            QDockWidget *anchor = dock == docks.front() ? docks[1] : docks.front();
            dock->setFloating(true);
            QApplication::processEvents();
            dock->setFloating(false);
            window.tabifyDockWidget(anchor, dock);
            QApplication::processEvents();
            window.splitDockWidget(anchor, dock, Qt::Horizontal);
            QApplication::processEvents();
            window.tabifyDockWidget(anchor, dock);
            QApplication::processEvents();
            require(window.minimumSizeHint().width() <= minimum.width()
                    && window.minimumSizeHint().height() <= minimum.height(),
                    "Regrouping docks inflates the minimum window size");
        }
        reset->trigger();
        QApplication::processEvents();
        require(window.minimumSizeHint() == minimum, "Dock grouping changes the minimum window size after reset");
    }
    window.showNormal();
    window.resize(available * 2);
#if defined(Q_OS_WIN) && QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    docks[1]->setAttribute(Qt::WA_ContentsMarginsRespectsSafeArea, true);
#endif
    reset->trigger();
    QApplication::processEvents();
    require(window.minimumSizeHint() == minimum, "Reset Layout retains inflated dock constraints");
    require(window.isMaximized() || (window.width() <= available.width() && window.height() <= available.height()),
            "Reset Layout leaves the window larger than the screen");
}

void verifyMaximizedDockRestore() {
    constexpr QSize expandedSize(1600, 1000);
    constexpr QSize normalSize(1000, 600);
    constexpr int bottomHeight = 450;
    QSettings().remove("layout");
    {
        gui::MainWindow window;
        const auto hideBeforeDestruction = qScopeGuard([&]() { window.hide(); });
        auto *dock = window.findChild<QDockWidget *>("ShapesDock");
        window.setAttribute(Qt::WA_DontShowOnScreen);
        window.resize(expandedSize);
        window.showNormal();
        QApplication::processEvents();
        window.resizeDocks({dock}, {bottomHeight}, Qt::Vertical);
        window.layout()->activate();
        require(dock->height() == bottomHeight && window.close(), "Could not save the resized bottom dock");
    }
    QWidget geometry;
    geometry.resize(normalSize);
    geometry.setWindowState(Qt::WindowMaximized);
    QSettings().setValue("layout/geometry", geometry.saveGeometry());

    gui::MainWindow window;
    const auto hideBeforeDestruction = qScopeGuard([&]() { window.hide(); });
    window.setAttribute(Qt::WA_DontShowOnScreen);
    require(window.isMaximized(), "Saved maximized state was not restored");
    window.show();
    window.resize(expandedSize);
    QApplication::processEvents();
    require(window.findChild<QDockWidget *>("ShapesDock")->height() == bottomHeight,
            "The startup resize shrank the restored bottom dock");
}

void verifySideDockWidthsAcrossWindowResizes() {
    constexpr QSize kExtraWindowSize(800, 200);
    constexpr int kExtraDockWidth = 150;
    QSettings().remove("layout");
    gui::MainWindow window;
    const auto hideBeforeDestruction = qScopeGuard([&]() { window.hide(); });
    auto *properties = window.findChild<QDockWidget *>("PropertiesDock");
    auto *layers = window.findChild<QDockWidget *>("LayersDock");
    require(properties && layers, "Side docks are missing");

    window.setAttribute(Qt::WA_DontShowOnScreen);
    window.showNormal();
    QApplication::processEvents();
    const QSize compactSize = window.minimumSizeHint();
    const QSize expandedSize = compactSize + kExtraWindowSize;

    window.resize(expandedSize);
    window.showMaximized();
    window.resizeDocks({properties, layers}, {properties->width() + kExtraDockWidth,
                                             layers->width() + kExtraDockWidth}, Qt::Horizontal);
    QApplication::processEvents();
    const int propertiesWidth = properties->width();
    const int layersWidth = layers->width();

    window.showMinimized();
    window.resize(compactSize);
    window.layout()->setGeometry(window.contentsRect());
    require(properties->width() < propertiesWidth || layers->width() < layersWidth,
            "The minimized layout did not constrain the side docks");
    window.resize(expandedSize);
    window.showMaximized();
    QApplication::processEvents();
    require(properties->width() == propertiesWidth && layers->width() == layersWidth,
            "The side docks did not regain their widths after minimization");

#ifdef Q_OS_WIN
    QResizeEvent restoredGeometry(compactSize, expandedSize);
    QApplication::sendEvent(window.windowHandle(), &restoredGeometry);
    window.showNormal();
    window.resize(compactSize);
    QApplication::processEvents();
    require(properties->width() < propertiesWidth || layers->width() < layersWidth,
            "The restored window did not constrain the side docks");

    QResizeEvent snappedGeometry(expandedSize, compactSize);
    QApplication::sendEvent(window.windowHandle(), &snappedGeometry);
    window.resize(expandedSize);
    window.showMaximized();
    QApplication::processEvents();
    require(properties->width() == propertiesWidth && layers->width() == layersWidth,
            "The side docks did not regain their widths after snap maximize");
#endif
}

} // namespace

int main(int argc, char **argv) {
    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts);
    QApplication application(argc, argv);
    application.setQuitOnLastWindowClosed(false);
    QCoreApplication::setOrganizationName("ForzaLiveryStudioTests");
    QCoreApplication::setApplicationName("GuiStartup-" + QUuid::createUuid().toString(QUuid::WithoutBraces));
    QTemporaryDir settings;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settings.path());
    const bool useSavedSettings = application.arguments().contains("--saved-settings");
    if (useSavedSettings) {
        QSettings saved(QSettings::NativeFormat, QSettings::UserScope, "ForzaTools", "ForzaLiveryStudio");
        for (const auto &key : saved.allKeys()) {
            if (key.startsWith("layout/") || key.startsWith("ui/")) QSettings().setValue(key, saved.value(key));
        }
    }
    QSettings().setValue("ui/behavior/autosaveIntervalMinutes", 0);
    QSettings().setValue("ui/behavior/autoSavePenPaths", false);
    QSettings().setValue("ui/behavior/autoSaveLiningPaths", false);
    try {
    if (application.arguments().contains("--dock-layout")) {
        for (const auto &definition : gui::uiThemes()) {
            gui::applyUiTheme(application, definition.id);
            gui::saveUiTheme(definition.id);
            QSettings().remove("layout");
            gui::MainWindow window;
            const auto hideBeforeDestruction = qScopeGuard([&]() { window.hide(); });
            window.setAttribute(Qt::WA_DontShowOnScreen);
            window.show();
            QApplication::processEvents();
            verifyDockLayout(window);
        }
        verifyMaximizedDockRestore();
        verifySideDockWidthsAcrossWindowResizes();
        QTextStream(stdout) << "Dock layout passed\n";
        return 0;
    }
    verifyFilePickerPath();
    if (application.arguments().contains("--file-picker-path")) {
        QTextStream(stdout) << "File picker path navigation passed\n";
        return 0;
    }
    for (const auto &definition : gui::uiThemes()) {
        const auto theme = definition.id;
        gui::applyUiTheme(application, theme);
        gui::saveUiTheme(theme);
        for (int iteration = 0; iteration < 3; ++iteration) {
            gui::MainWindow window;
            const auto hideBeforeDestruction = qScopeGuard([&]() { window.hide(); });
            window.setAttribute(Qt::WA_DontShowOnScreen);
            QEventLoop loop;
            QTimer::singleShot(0, &window, [&]() {
                window.newProject();
                window.findChild<QAction *>("tool_lining")->trigger();
                window.resize(1000, 700);
                window.findChild<QAction *>("tool_bucket")->trigger();
                window.findChild<QAction *>("tool_select")->trigger();
                QTimer::singleShot(200, &loop, &QEventLoop::quit);
            });
            window.show();
            loop.exec();
            auto *toolbar = window.findChild<QToolBar *>("ToolSettingsBar");
            auto *panel = window.findChild<QScrollArea *>("ToolSettingsPanel");
            if (!toolbar || !panel || toolbar->isHidden() || panel->height() < panel->widget()->sizeHint().height()) {
                QTextStream(stderr) << "Tool Settings did not survive startup\n";
                return 1;
            }
            if (iteration == 0) verifyToolSettings(window);
            window.close();
            if (!useSavedSettings) saveLegacyMaximizedLayout();
        }
    }
    } catch (const std::exception &error) {
        QTextStream(stderr) << error.what() << '\n';
        return 1;
    }
    QTextStream(stdout) << "GUI startup passed\n";
    return 0;
}
