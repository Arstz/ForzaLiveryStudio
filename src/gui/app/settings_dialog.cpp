#include "settings_dialog.h"

#include "gui_assets.h"
#include "game_paths.h"
#include "gui/key_bindings.h"

#include <QtCore>
#include <QtGui>
#include <QtWidgets>

#include <algorithm>

namespace gui {
namespace {

struct SettingTip {
    bool hasTip = false;
    QString tip;
};

using SettingTips = QHash<QString, SettingTip>;

constexpr int kThemeColorValueRole = Qt::UserRole + 1;
constexpr int kThemeColorSwatchExtent = 16;

struct ThemeColorGroup {
    QColor color;
    QStringList roles;
    QStringList labels;
};

QVector<ThemeColorGroup> themeColorGroups(UiTheme theme) {
    const UiColors colors = uiColors(theme);
    QVector<ThemeColorGroup> groups;
    QMap<QRgb, qsizetype> indexes;

    for (const UiColorRole &role : uiColorRoles()) {
        const QColor color = colors.*role.member;
        const QRgb value = color.rgba();
        if (!indexes.contains(value)) {
            indexes.insert(value, groups.size());
            groups.push_back({color, {}, {}});
        }
        ThemeColorGroup &group = groups[indexes.value(value)];
        group.roles.push_back(role.id);
        group.labels.push_back(role.label);
    }

    return groups;
}

class ImmediateToolTipButton final : public QToolButton {
public:
    using QToolButton::QToolButton;

protected:
    void enterEvent(QEnterEvent *event) override {
        QToolButton::enterEvent(event);
        if (!toolTip().isEmpty()) {
            QToolTip::showText(
                mapToGlobal(QPoint(0, height())), toolTip(), this, rect());
        }
    }

    void leaveEvent(QEvent *event) override {
        QToolTip::hideText();
        QToolButton::leaveEvent(event);
    }
};

void setShortcutConflictStyle(QKeySequenceEdit *edit, bool conflict) {
    if (edit == nullptr) {
        return;
    }
    QLineEdit *field = edit->findChild<QLineEdit *>();
    QWidget *target = field != nullptr
        ? static_cast<QWidget *>(field)
        : static_cast<QWidget *>(edit);
    setUiState(target, conflict ? QStringLiteral("error") : QString());
}

void updateColorButton(QPushButton *button,
                        const QColor &color,
                        bool customEnabled) {
    if (button == nullptr) {
        return;
    }
    button->setEnabled(customEnabled);
    button->setText(color.name(QColor::HexRgb).toUpper());
    button->setStyleSheet(colorSwatchStyle(color));
}

SettingTips loadSettingTips() {
    QFile file(assetPath(QStringLiteral("settings_tips.json")));
    if (!file.open(QIODevice::ReadOnly)) {
        qWarning().noquote() << QStringLiteral("Could not open settings tips: %1").arg(file.fileName());
        return {};
    }
    QJsonParseError error{};
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) {
        qWarning().noquote() << QStringLiteral("Could not parse settings tips: %1").arg(error.errorString());
        return {};
    }

    SettingTips result;
    const QJsonObject root = document.object();
    for (auto it = root.constBegin(); it != root.constEnd(); ++it) {
        const QJsonObject object = it.value().toObject();
        result.insert(it.key(), {
            object.value(QStringLiteral("hasTip")).toBool(false),
            object.value(QStringLiteral("tip")).toString(),
        });
    }

    return result;
}

QWidget *settingLabel(const QString &text,
                      const QString &id,
                      const SettingTips &tips,
                      QWidget *parent) {
    auto *container = new QWidget(parent);
    auto *layout = new QHBoxLayout(container);
    layout->setContentsMargins(0, 8, 0, 8);
    layout->setSpacing(5);
    auto *label = new QLabel(text, container);
    label->setProperty("uiControlLabel", true);
    label->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    label->setWordWrap(true);
    layout->addWidget(label);
    layout->addStretch(1);
    const SettingTip tip = tips.value(id);
    if (tip.hasTip && !tip.tip.isEmpty()) {
        auto *help = new ImmediateToolTipButton(container);
        help->setText(QStringLiteral("?"));
        help->setProperty("uiHelpButton", true);
        help->setFixedSize(kUiControlHeight, kUiControlHeight);
        help->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        help->setAutoRaise(true);
        help->setCursor(Qt::WhatsThisCursor);
        help->setToolTip(tip.tip);
        help->setAccessibleName(QStringLiteral("Help for %1").arg(text));
        layout->addWidget(help, 0, Qt::AlignVCenter);
    }

    return container;
}

struct SettingsPage {
    QWidget *widget = nullptr;
    QGridLayout *grid = nullptr;
    int nextRow = 0;
};

struct SettingsSurface {
    QWidget *page = nullptr;
    QFrame *content = nullptr;
    QVBoxLayout *layout = nullptr;
};

SettingsSurface createSettingsSurface(QStackedWidget *pages) {
    auto *page = new QWidget(pages);
    auto *pageLayout = new QVBoxLayout(page);
    auto *scroll = new QScrollArea(page);
    auto *content = new QFrame(scroll);
    auto *contentLayout = new QVBoxLayout(content);
    content->setFrameShape(QFrame::StyledPanel);
    content->setBackgroundRole(QPalette::Base);
    content->setAutoFillBackground(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    scroll->setWidget(content);
    pageLayout->setContentsMargins(0, 0, 0, 0);
    pageLayout->addWidget(scroll);
    pages->addWidget(page);

    return {page, content, contentLayout};
}

void addSettingRow(SettingsPage &page,
                   const QString &id,
                   const QString &label,
                   QWidget *field,
                   const SettingTips &tips) {
    if (page.nextRow > 0) {
        auto *leftSeparator = new QFrame(page.widget);
        auto *middleSeparator = new QFrame(page.widget);
        auto *rightSeparator = new QFrame(page.widget);
        leftSeparator->setFrameShape(QFrame::HLine);
        leftSeparator->setFrameShadow(QFrame::Sunken);
        middleSeparator->setFrameShape(QFrame::VLine);
        middleSeparator->setFrameShadow(QFrame::Sunken);
        rightSeparator->setFrameShape(QFrame::HLine);
        rightSeparator->setFrameShadow(QFrame::Sunken);
        page.grid->addWidget(leftSeparator, page.nextRow, 0);
        page.grid->addWidget(middleSeparator, page.nextRow, 1);
        page.grid->addWidget(rightSeparator, page.nextRow++, 2);
    }
    auto *verticalSeparator = new QFrame(page.widget);
    auto *fieldContainer = new QWidget(page.widget);
    auto *fieldLayout = new QHBoxLayout(fieldContainer);
    verticalSeparator->setFrameShape(QFrame::VLine);
    verticalSeparator->setFrameShadow(QFrame::Sunken);
    fieldLayout->setContentsMargins(0, 8, 0, 8);
    fieldLayout->addWidget(field, 1);
    field->setSizePolicy(QSizePolicy::Expanding, field->sizePolicy().verticalPolicy());
    page.grid->addWidget(settingLabel(label, id, tips, page.widget),
                         page.nextRow, 0, Qt::AlignVCenter);
    page.grid->addWidget(verticalSeparator, page.nextRow, 1);
    page.grid->addWidget(fieldContainer, page.nextRow, 2);
    ++page.nextRow;
}

SettingsPage createSettingsPage(QStackedWidget *pages) {
    const SettingsSurface surface = createSettingsSurface(pages);
    auto *grid = new QGridLayout;
    grid->setColumnStretch(0, 3);
    grid->setColumnMinimumWidth(1, 1);
    grid->setColumnStretch(2, 7);
    grid->setHorizontalSpacing(10);
    grid->setVerticalSpacing(0);
    surface.layout->addLayout(grid);
    surface.layout->addStretch(1);

    return {surface.content, grid, 0};
}

class ShortcutSequenceEdit final : public QKeySequenceEdit {
public:
    using QKeySequenceEdit::QKeySequenceEdit;

protected:
    bool event(QEvent *event) override {
        if (event->type() == QEvent::ShortcutOverride
            || event->type() == QEvent::KeyPress) {
            auto *keyEvent = static_cast<QKeyEvent *>(event);
            const std::optional<QKeySequence> captured = capturedTabShortcut(*keyEvent);
            if (captured.has_value()) {
                if (event->type() == QEvent::KeyPress) {
                    setKeySequence(captured.value());
                }
                event->accept();
                return true;
            }
        }
        if (event->type() == QEvent::KeyPress) {
            auto *keyEvent = static_cast<QKeyEvent *>(event);
            const QKeyCombination combination = keyBindingCombination(*keyEvent);
            QKeyEvent physicalEvent(
                QEvent::KeyPress,
                combination.key(),
                combination.keyboardModifiers(),
                keyEvent->text(),
                keyEvent->isAutoRepeat(),
                keyEvent->count());
            return QKeySequenceEdit::event(&physicalEvent);
        }
        return QKeySequenceEdit::event(event);
    }
};

} // namespace

SettingsDialog::SettingsDialog(UiTheme theme,
                               const CanvasColorSettings &canvasSettings,
                               const PreviewBackgroundSettings &previewBackgroundSettings,
                               const BehaviorSettings &behaviorSettings,
                               const QVector<ShortcutSettingsItem> &shortcuts,
                               QWidget *parent)
    : QDialog(parent)
    , canvasSettings_(canvasSettings)
    , themeColorOverrides_(themeColorOverrides())
    , previewBackgroundSettings_(previewBackgroundSettings)
    , behaviorSettings_(behaviorSettings)
    , shortcuts_(shortcuts) {
    setWindowTitle(QStringLiteral("Settings"));
    resize(940, 680);

    const SettingTips tips = loadSettingTips();
    auto *layout = new QVBoxLayout(this);
    auto *contentLayout = new QHBoxLayout;
    auto *navigation = new QListWidget(this);
    auto *pages = new QStackedWidget(this);
    navigation->addItems({QStringLiteral("General"), QStringLiteral("Theme"),
                          QStringLiteral("Tools"), QStringLiteral("Editor"),
                          QStringLiteral("Keybinds"), QStringLiteral("System")});
    navigation->setCurrentRow(0);
    navigation->setFixedWidth(150);
    navigation->setSpacing(3);
    navigation->setUniformItemSizes(true);
    contentLayout->addWidget(navigation);
    contentLayout->addWidget(pages, 1);
    layout->addLayout(contentLayout, 1);

    SettingsPage general = createSettingsPage(pages);
    for (const QString &game : fls::carModelGames()) {
        auto *gameFolderRow = new QWidget(general.widget);
        auto *gameFolderLayout = new QHBoxLayout(gameFolderRow);
        auto *edit = new QLineEdit(gameFolderRow);
        auto *browse = new QPushButton(QStringLiteral("Browse"), gameFolderRow);
        gameFolderLayout->setContentsMargins(0, 0, 0, 0);
        gameFolderLayout->setSpacing(8);
        edit->setObjectName(QStringLiteral("gameFolder.") + game);
        edit->setText(behaviorSettings_.gameFolders.value(game));
        edit->setPlaceholderText(QStringLiteral("Game install or media folder"));
        edit->setClearButtonEnabled(true);
        gameFolders_.insert(game, edit);
        QObject::connect(browse, &QPushButton::clicked, this, [this, edit, game]() {
            const QString picked = QFileDialog::getExistingDirectory(
                this, QStringLiteral("%1 Game Folder").arg(game), edit->text());
            if (!picked.isEmpty()) edit->setText(picked);
        });
        gameFolderLayout->addWidget(edit, 1);
        gameFolderLayout->addWidget(browse);
        addSettingRow(general, QStringLiteral("general.game_folder"),
                      QStringLiteral("%1 game folder").arg(game), gameFolderRow, tips);
    }

    autosaveIntervalMinutes_ = new QSpinBox(general.widget);
    autosaveIntervalMinutes_->setRange(0, 1440);
    autosaveIntervalMinutes_->setSingleStep(1);
    autosaveIntervalMinutes_->setSuffix(QStringLiteral(" min"));
    autosaveIntervalMinutes_->setSpecialValueText(QStringLiteral("Disabled"));
    autosaveIntervalMinutes_->setValue(
        std::clamp(behaviorSettings_.autosaveIntervalMinutes, 0, 1440));
    addSettingRow(general, QStringLiteral("general.autosave_interval"),
                  QStringLiteral("Autosave interval"), autosaveIntervalMinutes_, tips);

    SettingsPage themePage = createSettingsPage(pages);
    themeCombo_ = new QComboBox(themePage.widget);
    for (const UiThemeDefinition &definition : uiThemes()) {
        themeCombo_->addItem(definition.name, definition.id);
    }
    themeCombo_->setCurrentIndex(themeCombo_->findData(themeSettingsValue(theme)));
    QObject::connect(themeCombo_, &QComboBox::currentIndexChanged, this, [this]() {
        if (themeChangedCallback_) {
            themeChangedCallback_(selectedTheme());
        }
        rebuildThemeColorGroups();
        updateCanvasColorControls();
        updatePreviewBackgroundControls();
    });
    addSettingRow(themePage, QStringLiteral("theme.theme"),
                  QStringLiteral("Theme"), themeCombo_, tips);

    const auto makeColorRow = [&](bool checkerboard, QComboBox **modeOut,
                                  QPushButton **buttonOut, auto updateControls, auto chooseColor) {
        auto *row = new QWidget(themePage.widget);
        auto *rowLayout = new QHBoxLayout(row);
        rowLayout->setContentsMargins(0, 0, 0, 0);
        rowLayout->setSpacing(8);
        auto *mode = new QComboBox(row);
        mode->addItem(QStringLiteral("Theme default"), QStringLiteral("default"));
        if (checkerboard) {
            mode->addItem(QStringLiteral("Checkerboard"), QStringLiteral("checkerboard"));
        }
        mode->addItem(QStringLiteral("Custom"), QStringLiteral("custom"));
        auto *button = new QPushButton(row);
        QObject::connect(mode, &QComboBox::currentIndexChanged, this, updateControls);
        QObject::connect(button, &QPushButton::clicked, this, chooseColor);
        rowLayout->addWidget(mode, 1);
        rowLayout->addWidget(button);
        *modeOut = mode;
        *buttonOut = button;

        return row;
    };
    addSettingRow(themePage, QStringLiteral("theme.canvas"),
                  QStringLiteral("Canvas"),
                  makeColorRow(false, &canvasMode_, &canvasColorButton_,
                      [this]() {
                          canvasSettings_[selectedTheme()].mode = canvasMode_->currentData().toString() == QStringLiteral("custom")
                              ? CanvasColorMode::Custom : CanvasColorMode::ThemeDefault;
                          updateCanvasColorControls();
                      },
                      [this]() { chooseCanvasColor(); }), tips);

    themeColorGroup_ = new QComboBox(themePage.widget);
    themeColorGroup_->setIconSize(QSize(kThemeColorSwatchExtent, kThemeColorSwatchExtent));
    QObject::connect(themeColorGroup_, &QComboBox::currentIndexChanged,
                     this, [this]() { updateThemeColorControls(); });
    addSettingRow(themePage, QStringLiteral("theme.color_group"),
                  QStringLiteral("UI color"), themeColorGroup_, tips);
    auto *colorRow = new QWidget(themePage.widget);
    auto *colorLayout = new QHBoxLayout(colorRow);
    colorLayout->setContentsMargins(0, 0, 0, 0);
    themeColorButton_ = new QPushButton(colorRow);
    resetThemeColorButton_ = new QPushButton(QStringLiteral("Reset color"), colorRow);
    resetThemeColorsButton_ = new QPushButton(QStringLiteral("Reset theme colors"), colorRow);
    colorLayout->addWidget(themeColorButton_, 1);
    colorLayout->addWidget(resetThemeColorButton_);
    colorLayout->addWidget(resetThemeColorsButton_);
    QObject::connect(themeColorButton_, &QPushButton::clicked, this, [this]() { chooseThemeColor(); });
    QObject::connect(resetThemeColorButton_, &QPushButton::clicked, this, [this]() {
        const QStringList roles = themeColorGroup_->currentData().toStringList();
        for (const QString &role : roles) {
            themeColorOverrides_[selectedTheme()].remove(role);
        }
        previewThemeColors();
    });
    QObject::connect(resetThemeColorsButton_, &QPushButton::clicked, this, [this]() {
        themeColorOverrides_.remove(selectedTheme());
        previewThemeColors();
    });
    addSettingRow(themePage, QStringLiteral("theme.color_override"),
                  QStringLiteral("Color override"), colorRow, tips);
    rebuildThemeColorGroups();

    addSettingRow(themePage, QStringLiteral("theme.buffer_background"),
                  QStringLiteral("Buffer background"),
                  makeColorRow(true, &bufferBackgroundMode_, &bufferBackgroundColorButton_,
                      [this]() { updatePreviewBackgroundControls(); },
                      [this]() { choosePreviewBackgroundColor(true); }), tips);
    addSettingRow(themePage, QStringLiteral("theme.layer_background"),
                  QStringLiteral("Layer background"),
                  makeColorRow(true, &layersBackgroundMode_, &layersBackgroundColorButton_,
                      [this]() { updatePreviewBackgroundControls(); },
                      [this]() { choosePreviewBackgroundColor(false); }), tips);
    const auto backgroundModeIndex = [](PreviewBackgroundMode mode) {
        return mode == PreviewBackgroundMode::Checkerboard ? 1
            : mode == PreviewBackgroundMode::Custom ? 2 : 0;
    };
    bufferBackgroundMode_->setCurrentIndex(
        backgroundModeIndex(previewBackgroundSettings_.buffer.mode));
    layersBackgroundMode_->setCurrentIndex(
        backgroundModeIndex(previewBackgroundSettings_.layers.mode));

    guidelineColorButton_ = new QPushButton(themePage.widget);
    QObject::connect(guidelineColorButton_, &QPushButton::clicked,
                     this, &SettingsDialog::chooseGuidelineColor);
    addSettingRow(themePage, QStringLiteral("theme.guideline_color"),
                  QStringLiteral("Guideline color"), guidelineColorButton_, tips);

    SettingsPage toolsPage = createSettingsPage(pages);
    const auto makeNudgeSpinBox = [toolsPage](double value) {
        auto *spin = new QDoubleSpinBox(toolsPage.widget);
        spin->setDecimals(3);
        spin->setRange(0.001, 1000.0);
        spin->setSingleStep(0.1);
        spin->setValue(value);
        return spin;
    };
    nudgeStep_ = makeNudgeSpinBox(behaviorSettings_.nudgeStep);
    addSettingRow(toolsPage, QStringLiteral("tools.nudge_small"),
                  QStringLiteral("Arrow nudge small step"), nudgeStep_, tips);
    nudgeShiftStep_ = makeNudgeSpinBox(behaviorSettings_.nudgeShiftStep);
    addSettingRow(toolsPage, QStringLiteral("tools.nudge_big"),
                  QStringLiteral("Arrow nudge big step"), nudgeShiftStep_, tips);
    toolbarViewCombo_ = new QComboBox(toolsPage.widget);
    toolbarViewCombo_->addItem(QStringLiteral("Horizontal with labels"), false);
    toolbarViewCombo_->addItem(QStringLiteral("Vertical icons only"), true);
    toolbarViewCombo_->setCurrentIndex(behaviorSettings_.verticalToolbar ? 1 : 0);
    addSettingRow(toolsPage, QStringLiteral("tools.toolbar_view"),
                  QStringLiteral("Toolbar view"), toolbarViewCombo_, tips);
    separateSelectAndMarqueeToolsCheck_ = new QCheckBox(toolsPage.widget);
    separateSelectAndMarqueeToolsCheck_->setChecked(behaviorSettings_.separateSelectAndMarqueeTools);
    addSettingRow(toolsPage, QStringLiteral("tools.separate_select_marquee"),
                  QStringLiteral("Separate Select and Marquee tools"), separateSelectAndMarqueeToolsCheck_, tips);
    separateOpacityAndSkewToolsCheck_ = new QCheckBox(toolsPage.widget);
    separateOpacityAndSkewToolsCheck_->setChecked(
        behaviorSettings_.separateOpacityAndSkewTools);
    addSettingRow(toolsPage, QStringLiteral("tools.separate_opacity_skew"),
                  QStringLiteral("Separate opacity and skew tools"),
                  separateOpacityAndSkewToolsCheck_, tips);

    SettingsPage editorPage = createSettingsPage(pages);
    visibilityBordersCheck_ = new QCheckBox(editorPage.widget);
    visibilityBordersCheck_->setChecked(behaviorSettings_.visibilityBordersEnabled);
    addSettingRow(editorPage, QStringLiteral("editor.visibility_borders"),
                  QStringLiteral("Show visibility borders"), visibilityBordersCheck_, tips);
    generatePreviewsWithTransformations_ = new QCheckBox(editorPage.widget);
    generatePreviewsWithTransformations_->setChecked(
        behaviorSettings_.generatePreviewsWithTransformations);
    addSettingRow(editorPage, QStringLiteral("editor.transformed_previews"),
                  QStringLiteral("Generate previews with transformations applied"),
                  generatePreviewsWithTransformations_, tips);
    visibilityBorderResolution_ = new QComboBox(editorPage.widget);
    const QVector<QSize> visibilityResolutions = {
        QSize(1920, 1080), QSize(2560, 1440), QSize(3840, 2160),
    };
    for (const QSize &resolution : visibilityResolutions) {
        visibilityBorderResolution_->addItem(
            QStringLiteral("%1x%2").arg(resolution.width()).arg(resolution.height()), resolution);
    }
    const int resolutionIndex = visibilityBorderResolution_->findData(
        behaviorSettings_.visibilityBorderResolution);
    visibilityBorderResolution_->setCurrentIndex(resolutionIndex >= 0 ? resolutionIndex : 0);
    addSettingRow(editorPage, QStringLiteral("editor.border_resolution"),
                  QStringLiteral("Border resolution"), visibilityBorderResolution_, tips);
    liveryTextureScale_ = new QSpinBox(editorPage.widget);
    liveryTextureScale_->setRange(1, 8);
    liveryTextureScale_->setSingleStep(1);
    liveryTextureScale_->setValue(std::clamp(behaviorSettings_.liveryTextureScale, 1, 8));
    addSettingRow(editorPage, QStringLiteral("editor.livery_texture_scale"),
                  QStringLiteral("3D livery texture scale"), liveryTextureScale_, tips);
    valueEditingWheelCheck_ = new QCheckBox(editorPage.widget);
    valueEditingWheelCheck_->setChecked(behaviorSettings_.valueEditingWheelEnabled);
    addSettingRow(editorPage, QStringLiteral("editor.value_wheel"),
                  QStringLiteral("Edit values with mouse wheel"), valueEditingWheelCheck_, tips);
    pasteInPlace_ = new QCheckBox(editorPage.widget);
    pasteInPlace_->setChecked(behaviorSettings_.pasteInPlace);
    addSettingRow(editorPage, QStringLiteral("editor.paste_in_place"),
                  QStringLiteral("Paste copied selection in place"), pasteInPlace_, tips);
    discardModelOnLiveryOpen_ = new QCheckBox(editorPage.widget);
    discardModelOnLiveryOpen_->setChecked(behaviorSettings_.discardModelOnLiveryOpen);
    addSettingRow(editorPage, QStringLiteral("editor.discard_model"),
                  QStringLiteral("Discard current model on livery open"),
                  discardModelOnLiveryOpen_, tips);
    loadCarTextures_ = new QCheckBox(editorPage.widget);
    loadCarTextures_->setChecked(behaviorSettings_.loadCarTextures);
    addSettingRow(editorPage, QStringLiteral("editor.load_car_textures"),
                  QStringLiteral("Load car textures"), loadCarTextures_, tips);
    shapeCatalogue_ = new QComboBox(editorPage.widget);
    shapeCatalogue_->setObjectName(QStringLiteral("editorShapeCatalogue"));
    for (const auto catalogue : {fls::ShapeCatalogue::XboxOnePc, fls::ShapeCatalogue::Horizon2,
                                 fls::ShapeCatalogue::Motorsport4Horizon1,
                                 fls::ShapeCatalogue::Motorsport2, fls::ShapeCatalogue::Motorsport3}) {
        shapeCatalogue_->addItem(fls::shapeCatalogueLabel(catalogue), static_cast<int>(catalogue));
    }
    shapeCatalogue_->setCurrentIndex(shapeCatalogue_->findData(static_cast<int>(behaviorSettings_.shapeCatalogue)));
    addSettingRow(editorPage, QStringLiteral("editor.shape_catalogue"),
                  QStringLiteral("Shapes catalogue"), shapeCatalogue_, tips);

    SettingsPage keybindsPage = createSettingsPage(pages);
    shortcutEdits_.reserve(shortcuts_.size());
    for (int row = 0; row < shortcuts_.size(); ++row) {
        auto *controls = new QWidget(keybindsPage.widget);
        auto *controlsLayout = new QHBoxLayout(controls);
        auto *edit = new ShortcutSequenceEdit(shortcuts_[row].currentSequence, controls);
        auto *reset = new QPushButton(QStringLiteral("Reset"), controls);
        controlsLayout->setContentsMargins(0, 0, 0, 0);
        controlsLayout->setSpacing(8);
        controlsLayout->addWidget(edit, 1);
        controlsLayout->addWidget(reset);
        shortcutEdits_.append(edit);
        QObject::connect(edit, &QKeySequenceEdit::keySequenceChanged,
                         this, [this]() { updateShortcutConflicts(false); });
        QObject::connect(reset, &QPushButton::clicked,
                         this, [this, row]() { resetShortcutRow(row); });
        addSettingRow(keybindsPage, QStringLiteral("keybinds.shortcuts"),
                      shortcuts_[row].label, controls, tips);
    }
    auto *resetControls = new QWidget(keybindsPage.widget);
    auto *resetLayout = new QHBoxLayout(resetControls);
    auto *resetAll = new QPushButton(QStringLiteral("Reset All"), resetControls);
    validationLabel_ = new QLabel(resetControls);
    validationLabel_->setWordWrap(true);
    setUiState(validationLabel_, QStringLiteral("error"));
    resetLayout->setContentsMargins(0, 0, 0, 0);
    resetLayout->setSpacing(8);
    resetLayout->addWidget(validationLabel_, 1);
    resetLayout->addWidget(resetAll);
    QObject::connect(resetAll, &QPushButton::clicked,
                     this, [this]() { resetAllShortcuts(); });
    addSettingRow(keybindsPage, QStringLiteral("keybinds.shortcuts"),
                  QStringLiteral("All keybinds"), resetControls, tips);
    updateShortcutConflicts(false);

    SettingsPage systemPage = createSettingsPage(pages);
    const SystemIconSet iconSet = loadSystemIconSet();
    systemIconSetCombo_ = new QComboBox(systemPage.widget);
    systemIconSetCombo_->addItem(
        QStringLiteral("Light"), systemIconSetSettingsValue(SystemIconSet::Light));
    systemIconSetCombo_->addItem(
        QStringLiteral("Dark"), systemIconSetSettingsValue(SystemIconSet::Dark));
    systemIconSetCombo_->setCurrentIndex(iconSet == SystemIconSet::Dark ? 1 : 0);
    addSettingRow(systemPage, QStringLiteral("system.icon_pack"),
                  QStringLiteral("Icon pack"), systemIconSetCombo_, tips);

    auto *association = new QWidget(systemPage.widget);
    auto *associationLayout = new QVBoxLayout(association);
    associationLayout->setContentsMargins(0, 0, 0, 0);
    projectFileAssociationCheck_ = new QCheckBox(
        QStringLiteral("Associate .3so files with this application"), association);
    projectFileAssociationStatus_ = new QLabel(association);
    projectFileAssociationStatus_->setWordWrap(true);
    const ProjectFileAssociationState associationState = projectFileAssociationState(iconSet);
    projectFileAssociationCheck_->setChecked(
        associationState != ProjectFileAssociationState::NotRegistered);
    associationLayout->addWidget(projectFileAssociationCheck_);
    associationLayout->addWidget(projectFileAssociationStatus_);
    addSettingRow(systemPage, QStringLiteral("system.file_association"),
                  QStringLiteral("File association"), association, tips);
    const auto updateAssociationStatus = [this]() {
        if (!projectFileAssociationCheck_->isChecked()) {
            projectFileAssociationStatus_->setText(QStringLiteral("Not registered"));
            return;
        }
        const ProjectFileAssociationState state =
            projectFileAssociationState(selectedSystemIconSet());
        projectFileAssociationStatus_->setText(
            state == ProjectFileAssociationState::Registered
                ? QStringLiteral("Registered to this application")
                : state == ProjectFileAssociationState::NeedsRepair
                    ? QStringLiteral("Registered; apply settings to update it")
                    : QStringLiteral("Will be registered when settings are applied"));
    };
    QObject::connect(projectFileAssociationCheck_, &QCheckBox::toggled,
                     this, [updateAssociationStatus](bool) { updateAssociationStatus(); });
    QObject::connect(systemIconSetCombo_, &QComboBox::currentIndexChanged,
                     this, [updateAssociationStatus](int) { updateAssociationStatus(); });
    updateAssociationStatus();

    updateCanvasColorControls();
    updatePreviewBackgroundControls();
    QObject::connect(navigation, &QListWidget::currentRowChanged,
                     pages, &QStackedWidget::setCurrentIndex);

    auto *buttons = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    QObject::connect(buttons, &QDialogButtonBox::accepted, this, &SettingsDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, this, &SettingsDialog::reject);
    layout->addWidget(buttons);
}

UiTheme SettingsDialog::selectedTheme() const {
    return themeFromSettingsValue(themeCombo_->currentData().toString());
}

CanvasColorSettings SettingsDialog::selectedCanvasSettings() const {
    return canvasSettings_;
}

ThemeColorOverrides SettingsDialog::selectedThemeColorOverrides() const {
    return themeColorOverrides_;
}

PreviewBackgroundSettings SettingsDialog::selectedPreviewBackgroundSettings() const {
    PreviewBackgroundSettings result = previewBackgroundSettings_;
    const auto selectedMode = [](const QComboBox *mode) {
        const QString value = mode->currentData().toString();
        if (value == QStringLiteral("checkerboard")) {
            return PreviewBackgroundMode::Checkerboard;
        }
        if (value == QStringLiteral("custom")) {
            return PreviewBackgroundMode::Custom;
        }
        return PreviewBackgroundMode::ThemeDefault;
    };
    result.buffer.mode = selectedMode(bufferBackgroundMode_);
    result.layers.mode = selectedMode(layersBackgroundMode_);
    if (!result.buffer.custom.isValid()) {
        result.buffer.custom = defaultPreviewBackgroundColor(selectedTheme());
    }
    if (!result.layers.custom.isValid()) {
        result.layers.custom = defaultPreviewBackgroundColor(selectedTheme());
    }

    return result;
}

BehaviorSettings SettingsDialog::selectedBehaviorSettings() const {
    const BehaviorSettings defaults;
    BehaviorSettings result = behaviorSettings_;
    const QSize resolution = visibilityBorderResolution_->currentData().toSize();

    result.visibilityBordersEnabled = visibilityBordersCheck_->isChecked();
    result.generatePreviewsWithTransformations = generatePreviewsWithTransformations_->isChecked();
    result.visibilityBorderResolution = resolution.isValid()
        ? resolution : defaults.visibilityBorderResolution;
    result.nudgeStep = nudgeStep_->value();
    result.nudgeShiftStep = nudgeShiftStep_->value();
    result.liveryTextureScale = liveryTextureScale_->value();
    result.autosaveIntervalMinutes = autosaveIntervalMinutes_->value();
    result.valueEditingWheelEnabled = valueEditingWheelCheck_->isChecked();
    result.pasteInPlace = pasteInPlace_->isChecked();
    result.verticalToolbar = toolbarViewCombo_->currentData().toBool();
    result.separateSelectAndMarqueeTools = separateSelectAndMarqueeToolsCheck_->isChecked();
    result.separateOpacityAndSkewTools = separateOpacityAndSkewToolsCheck_->isChecked();
    for (auto folder = gameFolders_.cbegin(); folder != gameFolders_.cend(); ++folder) {
        result.gameFolders.insert(folder.key(), folder.value()->text().trimmed());
    }
    result.discardModelOnLiveryOpen = discardModelOnLiveryOpen_->isChecked();
    result.loadCarTextures = loadCarTextures_->isChecked();
    result.shapeCatalogue = static_cast<fls::ShapeCatalogue>(shapeCatalogue_->currentData().toInt());

    return result;
}

SystemIconSet SettingsDialog::selectedSystemIconSet() const {
    return systemIconSetFromSettingsValue(systemIconSetCombo_->currentData().toString());
}

bool SettingsDialog::projectFileAssociationEnabled() const {
    return projectFileAssociationCheck_->isChecked();
}

QVector<ShortcutSettingsItem> SettingsDialog::shortcutItems() const {
    QVector<ShortcutSettingsItem> result = shortcuts_;
    for (int row = 0; row < result.size(); ++row) {
        if (row < shortcutEdits_.size()) {
            result[row].currentSequence = shortcutEdits_[row]->keySequence();
        }
    }
    return result;
}

void SettingsDialog::setThemeChangedCallback(std::function<void(UiTheme)> callback) {
    themeChangedCallback_ = std::move(callback);
}

void SettingsDialog::resetShortcutRow(int row) {
    if (row < 0 || row >= shortcuts_.size() || row >= shortcutEdits_.size()) {
        return;
    }
    shortcutEdits_[row]->setKeySequence(shortcuts_[row].defaultSequence);
    updateShortcutConflicts(false);
}

void SettingsDialog::resetAllShortcuts() {
    for (int row = 0; row < shortcuts_.size(); ++row) {
        resetShortcutRow(row);
    }
}

void SettingsDialog::chooseCanvasColor() {
    const UiTheme theme = selectedTheme();
    const QColor custom = canvasSettings_.value(theme).custom;
    const QColor current = custom.isValid() ? custom : defaultCanvasColor(theme);
    const QColor picked = QColorDialog::getColor(current, this, QStringLiteral("Canvas Color"));

    if (!picked.isValid()) {
        return;
    }
    canvasSettings_[theme].custom = picked;
    canvasSettings_[theme].mode = CanvasColorMode::Custom;
    updateCanvasColorControls();
}

void SettingsDialog::chooseThemeColor() {
    const QStringList roles = themeColorGroup_->currentData().toStringList();
    const QColor current = themeColorGroup_->currentData(kThemeColorValueRole).value<QColor>();
    const QColor picked = QColorDialog::getColor(
        current, this, QStringLiteral("UI Color"), QColorDialog::ShowAlphaChannel);

    if (!picked.isValid()) {
        return;
    }
    for (const QString &role : roles) {
        themeColorOverrides_[selectedTheme()].insert(role, picked);
    }
    previewThemeColors();
}

void SettingsDialog::rebuildThemeColorGroups() {
    const QString selectedRole = themeColorGroup_->currentData().toStringList().value(0);
    const QVector<ThemeColorGroup> groups = themeColorGroups(selectedTheme());
    const UiColors colors = uiColors(selectedTheme());
    const QSignalBlocker blocker(themeColorGroup_);
    int selectedIndex = 0;

    themeColorGroup_->clear();
    for (const ThemeColorGroup &group : groups) {
        const QString label = group.labels.front();
        const QString tooltip = group.labels.mid(1).join(QStringLiteral(", "));
        QPixmap swatch(kThemeColorSwatchExtent, kThemeColorSwatchExtent);
        const int index = themeColorGroup_->count();

        swatch.fill(group.color);
        QPainter painter(&swatch);
        painter.setPen(colors.border);
        painter.drawRect(swatch.rect().adjusted(0, 0, -1, -1));
        painter.end();
        themeColorGroup_->addItem(QIcon(swatch), label, group.roles);
        themeColorGroup_->setItemData(index, group.color, kThemeColorValueRole);
        themeColorGroup_->setItemData(index, tooltip, Qt::ToolTipRole);
        if (group.roles.contains(selectedRole)) {
            selectedIndex = index;
        }
    }
    themeColorGroup_->setCurrentIndex(selectedIndex);
    updateThemeColorControls();
}

void SettingsDialog::updateThemeColorControls() {
    if (themeColorButton_ == nullptr) {
        return;
    }
    const QStringList roles = themeColorGroup_->currentData().toStringList();
    const QMap<QString, QColor> overrides = themeColorOverrides_.value(selectedTheme());
    const QColor color = themeColorGroup_->currentData(kThemeColorValueRole).value<QColor>();
    const bool custom = std::any_of(roles.cbegin(), roles.cend(), [&](const QString &role) {
        return overrides.contains(role);
    });

    updateColorButton(themeColorButton_, color, true);
    themeColorButton_->setText(color.name(QColor::HexArgb).toUpper());
    themeColorGroup_->setToolTip(themeColorGroup_->currentData(Qt::ToolTipRole).toString());
    resetThemeColorButton_->setEnabled(custom);
    resetThemeColorsButton_->setEnabled(!overrides.isEmpty());
}

void SettingsDialog::previewThemeColors() {
    setThemeColorOverrides(themeColorOverrides_);
    if (themeChangedCallback_) {
        themeChangedCallback_(selectedTheme());
    }
    rebuildThemeColorGroups();
    updateCanvasColorControls();
    updatePreviewBackgroundControls();
}

void SettingsDialog::choosePreviewBackgroundColor(bool buffer) {
    PreviewBackground &background = buffer
        ? previewBackgroundSettings_.buffer : previewBackgroundSettings_.layers;
    const QColor current = background.custom.isValid()
        ? background.custom : defaultPreviewBackgroundColor(selectedTheme());
    const QColor picked = QColorDialog::getColor(
        current, this, buffer ? QStringLiteral("Buffer Background Color")
                              : QStringLiteral("Layer Background Color"));
    if (!picked.isValid()) {
        return;
    }
    background.custom = picked;
    QComboBox *mode = buffer ? bufferBackgroundMode_ : layersBackgroundMode_;
    mode->setCurrentIndex(mode->findData(QStringLiteral("custom")));
    updatePreviewBackgroundControls();
}

void SettingsDialog::chooseGuidelineColor() {
    const QColor current = behaviorSettings_.guidelineColor.isValid()
        ? behaviorSettings_.guidelineColor : QColor(0, 170, 255);
    const QColor picked = QColorDialog::getColor(
        current, this, QStringLiteral("Guideline Color"), QColorDialog::ShowAlphaChannel);
    if (!picked.isValid()) {
        return;
    }
    behaviorSettings_.guidelineColor = picked;
    updateCanvasColorControls();
}

void SettingsDialog::updateCanvasColorControls() {
    const UiTheme theme = selectedTheme();
    const CanvasColorPreference preference = canvasSettings_.value(theme);
    const QSignalBlocker blocker(canvasMode_);
    canvasMode_->setCurrentIndex(preference.mode == CanvasColorMode::Custom ? 1 : 0);
    updateColorButton(canvasColorButton_, canvasColorForTheme(theme, canvasSettings_),
                      preference.mode == CanvasColorMode::Custom);
    updateColorButton(guidelineColorButton_,
                 behaviorSettings_.guidelineColor.isValid()
                     ? behaviorSettings_.guidelineColor : QColor(0, 170, 255),
                 true);
}

void SettingsDialog::updatePreviewBackgroundControls() {
    const auto updateButton = [this](QPushButton *button,
                                     const PreviewBackground &background) {
        if (button == nullptr) {
            return;
        }
        const bool custom = background.mode == PreviewBackgroundMode::Custom;
        const QColor color = custom && background.custom.isValid()
            ? background.custom : defaultPreviewBackgroundColor(selectedTheme());
        updateColorButton(button, color, custom);
    };
    const PreviewBackgroundSettings settings = selectedPreviewBackgroundSettings();
    updateButton(bufferBackgroundColorButton_, settings.buffer);
    updateButton(layersBackgroundColorButton_, settings.layers);
}

bool SettingsDialog::shortcutsAreValid() {
    return updateShortcutConflicts(true);
}

bool SettingsDialog::updateShortcutConflicts(bool showDialog) {
    validationLabel_->clear();
    for (QKeySequenceEdit *edit : std::as_const(shortcutEdits_)) {
        setShortcutConflictStyle(edit, false);
    }
    const QVector<ShortcutSettingsItem> items = shortcutItems();
    QHash<QString, int> seen;
    QSet<int> conflictRows;
    QString conflictMessage;
    for (int row = 0; row < items.size(); ++row) {
        const ShortcutSettingsItem &item = items[row];
        if (item.currentSequence.isEmpty()) {
            continue;
        }
        const QString normalized = item.currentSequence.toString(QKeySequence::PortableText);
        const auto it = seen.constFind(normalized);
        if (it != seen.constEnd()) {
            conflictRows.insert(it.value());
            conflictRows.insert(row);
            if (conflictMessage.isEmpty()) {
                conflictMessage = QStringLiteral("%1 conflicts with %2 (%3).")
                    .arg(items[it.value()].label, item.label,
                         item.currentSequence.toString(QKeySequence::NativeText));
            }
        } else {
            seen.insert(normalized, row);
        }
    }
    for (int row : std::as_const(conflictRows)) {
        if (row >= 0 && row < shortcutEdits_.size()) {
            setShortcutConflictStyle(shortcutEdits_[row], true);
        }
    }
    validationLabel_->setText(conflictMessage);
    if (showDialog && !conflictMessage.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("Conflicting keybinds"), conflictMessage);
    }

    return conflictMessage.isEmpty();
}

void SettingsDialog::accept() {
    if (!shortcutsAreValid()) {
        return;
    }
    QDialog::accept();
}

} // namespace gui
