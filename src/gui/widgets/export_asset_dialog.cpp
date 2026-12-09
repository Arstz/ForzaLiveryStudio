#include "export_asset_dialog.h"
#include "car_registry.h"
#include "shapes_browser_widget.h"
#include "theme_manager.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCompleter>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMap>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollArea>
#include <QSettings>
#include <QSignalBlocker>
#include <QStandardItemModel>
#include <QStyle>
#include <QStyleOptionComboBox>
#include <QVariant>
#include <QVBoxLayout>

#include <algorithm>
#include <exception>

namespace gui {

bool supportsExportContainer(ExportGameVersion game, ExportContainerFormat format, bool livery) {
    const bool xbox360 = fls::isXbox360ExportGame(game);

    switch (format) {
    case ExportContainerFormat::PgsFolder:
        return !xbox360;
    case ExportContainerFormat::WgsAppend:
        return game != ExportGameVersion::Motorsport2023 && fls::supportsWgsAppend(game);
    case ExportContainerFormat::WgsFh5ToMotorsport:
        return game == ExportGameVersion::Motorsport2023;
    case ExportContainerFormat::Xbox360PlainFile:
        return xbox360;
    case ExportContainerFormat::Xbox360SignedFile:
        return fls::xbox360SupportsEncryption(game, livery ? fls::Xbox360FileKind::Livery : fls::Xbox360FileKind::Group);
    }

    return false;
}

namespace {

constexpr int kDialogWidth = 640;
constexpr int kDialogHeight = 400;
constexpr QSize kRemappingDialogSize(700, 520);
constexpr QSize kRemappingPreviewSize(52, 52);
constexpr int kLayoutMargin = kUiMargin;
constexpr int kLayoutSpacing = kUiSpacing;
constexpr int kComboLabelInset = 2;
constexpr char kGeometrySettingsKey[] = "export/dialogGeometry";
constexpr char kLastGameSettingsKey[] = "export/lastGame";
constexpr char kLastContainerFormatSettingsKey[] = "export/lastContainerFormat";
constexpr char kNativeIndexSettingsKey[] = "export/wgsFh5Index";
constexpr char kImportIndexSettingsKey[] = "export/wgsFh5ImportIndex";
const QString kDiscardChoiceText = QStringLiteral("Discard");
const QString kKeepChoiceText = QStringLiteral("Keep");
const QString kRemapChoiceText = QStringLiteral("Remap");
enum class WarningChoice { Discard, Keep, Remap };

struct ExportContainerOption {
    ExportContainerFormat format;
    const char *label;
};

constexpr ExportContainerOption kContainerOptions[] = {
    {ExportContainerFormat::PgsFolder, "PGS / asset folder"},
    {ExportContainerFormat::WgsAppend, "WGS / add new container"},
    {ExportContainerFormat::WgsFh5ToMotorsport, "WGS (FH5->FM2023)"},
    {ExportContainerFormat::Xbox360PlainFile, "Xbox 360 plaintext file"},
    {ExportContainerFormat::Xbox360SignedFile, "Xbox 360 encrypted file"},
};

QString wgsPathSettingsKey(ExportGameVersion game) {
    switch (game) {
    case ExportGameVersion::Horizon5:
        return QLatin1String(kNativeIndexSettingsKey);
    case ExportGameVersion::Motorsport2023:
        return QLatin1String(kImportIndexSettingsKey);
    default:
        return QStringLiteral("export/wgs%1Index").arg(fls::exportGameCode(game));
    }
}

QString azimuthPathSettingsKey(ExportGameVersion game) {
    return QStringLiteral("export/azimuth%1Profile").arg(fls::exportGameCode(game));
}

void sizeWarningChoice(QComboBox &choice) {
    QStyleOptionComboBox option;

    choice.ensurePolished();
    option.initFrom(&choice);
    const QRect labelRect = choice.style()->subControlRect(
        QStyle::CC_ComboBox, &option, QStyle::SC_ComboBoxEditField, &choice);
    const int horizontalInsets = option.rect.width() - labelRect.width();
    const auto metrics = choice.fontMetrics();
    const int labelWidth = std::max({metrics.horizontalAdvance(kDiscardChoiceText),
        metrics.horizontalAdvance(kKeepChoiceText), metrics.horizontalAdvance(kRemapChoiceText)});
    choice.setFixedWidth(labelWidth + kComboLabelInset + horizontalInsets);
}

struct ExportWarningRow {
    QWidget *row = nullptr;
    QLabel *label = nullptr;
    QComboBox *choice = nullptr;

    bool keepsWarning() const {
        return !row->isHidden() && choice->currentData().toInt() == static_cast<int>(WarningChoice::Keep);
    }

    bool remapsWarning() const {
        return !row->isHidden() && choice->currentData().toInt() == static_cast<int>(WarningChoice::Remap);
    }

    void update(const QString &text, bool visible) const {
        label->setText(text);
        choice->setAccessibleName(text);
        label->setVisible(visible);
        row->setVisible(visible);
    }
};

QString remappingShapeLabel(quint16 id) {
    const QString name = fls::friendlyShapeLayerName(id);

    return name.isEmpty() ? QStringLiteral("Shape %1").arg(id) : name;
}

std::optional<QHash<quint16, quint16>> selectShapeRemappings(
    QWidget *parent, const QHash<quint16, quint64> &sourceIds, ExportGameVersion game,
    const QHash<quint16, quint16> &previous) {
    ShapeGeometryStore geometry;
    geometry.loadDefault();
    QDialog dialog(parent);
    dialog.setWindowTitle(QStringLiteral("Select remappings"));
    dialog.resize(kRemappingDialogSize);
    auto *layout = new QVBoxLayout(&dialog);
    auto *scroll = new QScrollArea(&dialog);
    scroll->setWidgetResizable(true);
    auto *contents = new QWidget(scroll);
    auto *grid = new QGridLayout(contents);
    const auto targetCatalogue = fls::exportShapeCatalogue(game);
    grid->addWidget(new QLabel(QStringLiteral("Source shape"), contents), 0, 0, 1, 2);
    grid->addWidget(new QLabel(QStringLiteral("Destination shape — %1").arg(
        fls::shapeCatalogueLabel(targetCatalogue)), contents), 0, 3, 1, 2);
    grid->setColumnStretch(4, 1);
    grid->setAlignment(Qt::AlignTop);

    auto *targets = new QStandardItemModel(&dialog);
    const auto addTarget = [targets](const QString &label, int id) {
        auto *item = new QStandardItem(label);
        item->setData(id, Qt::UserRole);
        targets->appendRow(item);
    };
    addTarget(kDiscardChoiceText, 0);
    for (const int id : fls::catalogueShapeIds(targetCatalogue)) {
        if (fls::exportSupportsShape(static_cast<quint16>(id), game)) {
            addTarget(remappingShapeLabel(static_cast<quint16>(id)), id);
        }
    }

    auto ids = sourceIds.keys();
    std::ranges::sort(ids);
    QHash<quint16, QComboBox *> selectors;
    const QColor ink = uiColors(currentUiTheme()).text;
    int row = 1;
    const auto setPreview = [&geometry, ink](QLabel *label, quint16 id) {
        label->setPixmap(id == 0 ? QPixmap() : QPixmap::fromImage(
            renderShapePreviewImage(geometry, id, kRemappingPreviewSize, ink)));
    };
    for (const quint16 id : ids) {
        auto *source = new QLabel(contents);
        auto *target = new QLabel(contents);
        source->setFixedSize(kRemappingPreviewSize);
        target->setFixedSize(kRemappingPreviewSize);
        setPreview(source, id);
        auto *label = new QLabel(QStringLiteral("%1\n%2 layer(s)")
            .arg(remappingShapeLabel(id)).arg(sourceIds.value(id)), contents);
        label->setWordWrap(true);
        auto *choice = new QComboBox(contents);
        choice->setModel(targets);
        choice->setObjectName(QStringLiteral("shapeRemapping%1").arg(id));
        choice->setEditable(true);
        choice->setInsertPolicy(QComboBox::NoInsert);
        choice->completer()->setCaseSensitivity(Qt::CaseInsensitive);
        choice->completer()->setFilterMode(Qt::MatchContains);
        choice->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        const int suggested = choice->findData(previous.value(id, fls::suggestedExportShape(id, game)));
        choice->setCurrentIndex(std::max(0, suggested));
        setPreview(target, static_cast<quint16>(choice->currentData().toInt()));
        QObject::connect(choice, &QComboBox::editTextChanged, &dialog, [setPreview, choice, target](const QString &text) {
            const int index = choice->findText(text);
            setPreview(target, static_cast<quint16>(choice->itemData(index).toInt()));
        });
        selectors.insert(id, choice);
        grid->addWidget(source, row, 0);
        grid->addWidget(label, row, 1);
        grid->addWidget(new QLabel(QStringLiteral("→"), contents), row, 2, Qt::AlignCenter);
        grid->addWidget(target, row, 3);
        grid->addWidget(choice, row++, 4);
    }
    scroll->setWidget(contents);
    layout->addWidget(scroll, 1);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    layout->addWidget(buttons);
    QHash<quint16, quint16> result;
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        for (auto it = selectors.cbegin(); it != selectors.cend(); ++it) {
            QComboBox *choice = it.value();
            const int index = choice->findText(choice->currentText());
            if (index < 0) {
                choice->setFocus();
                QMessageBox::information(&dialog, QStringLiteral("Select remappings"),
                    QStringLiteral("Choose a shape from the target catalogue or select Discard."));
                return;
            }
            result.insert(it.key(), static_cast<quint16>(choice->itemData(index).toInt()));
        }
        dialog.accept();
    });
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    return dialog.exec() == QDialog::Accepted ? std::optional(result) : std::nullopt;
}

class ExportAssetDialog final : public QDialog {
public:
    ExportAssetDialog(QWidget *parent, const QString &startDirectory,
                      const QString &projectName, bool livery, int carId,
                      const std::function<fls::ExportLayerWarnings(ExportGameVersion)> &layerWarnings)
        : QDialog(parent), pgsDirectory_(startDirectory), layerWarnings_(layerWarnings), livery_(livery), carId_(carId) {
        setWindowTitle(QStringLiteral("Export"));
        setModal(true);
        resize(kDialogWidth, kDialogHeight);

        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(kLayoutMargin, kLayoutMargin, kLayoutMargin, kLayoutMargin);
        layout->setSpacing(kLayoutSpacing);

        auto *project = new QLabel(
            QStringLiteral("%1 — %2").arg(
                projectName.isEmpty() ? QStringLiteral("Untitled") : projectName,
                livery ? QStringLiteral("Livery") : QStringLiteral("Layer group")), this);
        project->setTextFormat(Qt::PlainText);
        project->setWordWrap(true);
        project->setTextInteractionFlags(Qt::TextSelectableByMouse);
        layout->addWidget(project);

        auto *form = new QFormLayout();
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        form->setSpacing(kLayoutSpacing);
        auto *destination = new QHBoxLayout();
        directoryEdit_ = new QLineEdit(QDir::toNativeSeparators(startDirectory), this);
        directoryEdit_->setClearButtonEnabled(true);
        directoryEdit_->setPlaceholderText(QStringLiteral("Destination folder"));
        browse_ = new QPushButton(QStringLiteral("Browse…"), this);
        browse_->setAutoDefault(false);
        destination->addWidget(directoryEdit_, 1);
        destination->addWidget(browse_);
        form->addRow(QStringLiteral("Destination path"), destination);

        gameVersion_ = new QComboBox(this);
        gameVersion_->addItem(QStringLiteral("Forza Horizon 6"),
                              static_cast<int>(ExportGameVersion::Horizon6));
        gameVersion_->addItem(QStringLiteral("Forza Horizon 5"),
                              static_cast<int>(ExportGameVersion::Horizon5));
        gameVersion_->addItem(QStringLiteral("Forza Motorsport 2023"),
                              static_cast<int>(ExportGameVersion::Motorsport2023));
        gameVersion_->addItem(QStringLiteral("Forza Horizon 2"),
                              static_cast<int>(ExportGameVersion::Horizon2));
        gameVersion_->addItem(QStringLiteral("Forza Horizon 3"),
                              static_cast<int>(ExportGameVersion::Horizon3));
        gameVersion_->addItem(QStringLiteral("Forza Motorsport 5"),
                              static_cast<int>(ExportGameVersion::Motorsport5));
        gameVersion_->addItem(QStringLiteral("Forza Motorsport 6"),
                              static_cast<int>(ExportGameVersion::Motorsport6));
        gameVersion_->addItem(QStringLiteral("Forza Motorsport 7"),
                              static_cast<int>(ExportGameVersion::Motorsport7));
        gameVersion_->addItem(QStringLiteral("Forza Horizon 4"),
                              static_cast<int>(ExportGameVersion::Horizon4));
        gameVersion_->addItem(QStringLiteral("Forza Motorsport 2"),
                              static_cast<int>(ExportGameVersion::Motorsport2));
        gameVersion_->addItem(QStringLiteral("Forza Motorsport 3"),
                              static_cast<int>(ExportGameVersion::Motorsport3));
        gameVersion_->addItem(QStringLiteral("Forza Motorsport 4"),
                              static_cast<int>(ExportGameVersion::Motorsport4));
        gameVersion_->addItem(QStringLiteral("Forza Horizon 1"),
                              static_cast<int>(ExportGameVersion::Horizon1));
        form->addRow(QStringLiteral("Game version"), gameVersion_);

        containerFormat_ = new QComboBox(this);
        form->addRow(QStringLiteral("Container format"), containerFormat_);
        layout->addLayout(form);

        folderHint_ = new QLabel(QStringLiteral(
            "The export folder is named from the project metadata. "
            "An existing asset folder can also be selected as the destination."), this);
        folderHint_->setWordWrap(true);
        layout->addWidget(folderHint_);

        azimuthOptions_ = new QGroupBox(QStringLiteral("Export to an Azimuth save profile"), this);
        azimuthOptions_->setCheckable(true);
        azimuthOptions_->setChecked(false);
        auto *azimuthForm = new QFormLayout(azimuthOptions_);
        auto *azimuthRow = new QHBoxLayout();
        azimuthProfileEdit_ = new QLineEdit(azimuthOptions_);
        azimuthProfileEdit_->setPlaceholderText(QStringLiteral("player-1 or User_… folder"));
        azimuthProfileEdit_->setClearButtonEnabled(true);
        auto *azimuthBrowse = new QPushButton(QStringLiteral("Browse…"), azimuthOptions_);
        azimuthBrowse->setAutoDefault(false);
        azimuthRow->addWidget(azimuthProfileEdit_, 1);
        azimuthRow->addWidget(azimuthBrowse);
        azimuthForm->addRow(QStringLiteral("Save profile"), azimuthRow);
        layout->addWidget(azimuthOptions_);

        wgsOptions_ = new QGroupBox(QStringLiteral("WGS save profile"), this);
        auto *wgsForm = new QFormLayout(wgsOptions_);
        auto *indexRow = new QHBoxLayout();
        indexEdit_ = new QLineEdit(wgsOptions_);
        indexEdit_->setPlaceholderText(QStringLiteral("Select containers.index"));
        auto *indexBrowse = new QPushButton(QStringLiteral("Browse…"), wgsOptions_);
        indexBrowse->setAutoDefault(false);
        indexRow->addWidget(indexEdit_, 1);
        indexRow->addWidget(indexBrowse);
        wgsForm->addRow(QStringLiteral("Profile index"), indexRow);
        profileEdit_ = new QLineEdit(wgsOptions_);
        profileEdit_->setReadOnly(true);
        wgsForm->addRow(QStringLiteral("Save profile"), profileEdit_);
        gameClosed_ = new QCheckBox(wgsOptions_);
        wgsForm->addRow(gameClosed_);
        layout->addWidget(wgsOptions_);
        layout->addStretch(1);

        hint_ = new QLabel(this);
        hint_->setTextFormat(Qt::PlainText);
        hint_->setWordWrap(true);
        hint_->setTextInteractionFlags(Qt::TextSelectableByMouse);
        layout->addWidget(hint_);
        carWarning_ = addWarningRow(layout, QStringLiteral("exportCarWarning"), true);
        maskWarning_ = addWarningRow(layout, QStringLiteral("exportMaskWarning"));
        logoWarning_ = addWarningRow(layout, QStringLiteral("exportLogoWarning"));
        shapeWarning_ = addWarningRow(layout, QStringLiteral("exportShapeWarning"));
        shapeWarning_.choice->addItem(kRemapChoiceText, static_cast<int>(WarningChoice::Remap));
        buttons_ = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel, this);
        buttons_->button(QDialogButtonBox::Save)->setText(QStringLiteral("Export"));
        remappingsButton_ = new QPushButton(QStringLiteral("Select remappings"), this);
        remappingsButton_->setObjectName(QStringLiteral("selectShapeRemappings"));
        remappingsButton_->setAutoDefault(false);
        auto *footer = new QHBoxLayout();
        footer->addWidget(remappingsButton_);
        footer->addStretch();
        footer->addWidget(buttons_);
        layout->addLayout(footer);

        connect(remappingsButton_, &QPushButton::clicked, this, [this] {
            const auto selected = selectShapeRemappings(this, incompatibleShapes_, warningGame_,
                shapeRemappings_.value(warningGame_));
            if (selected) {
                shapeRemappings_.insert(warningGame_, *selected);
            }
        });
        connect(browse_, &QPushButton::clicked, this, [this]() { browseDirectory(); });
        connect(azimuthBrowse, &QPushButton::clicked, this, [this]() { browseAzimuthProfile(); });
        connect(azimuthOptions_, &QGroupBox::toggled, this, [this]() { updateFormat(); });
        connect(azimuthProfileEdit_, &QLineEdit::textChanged, this, [this]() { updateDestination(); });
        connect(indexBrowse, &QPushButton::clicked, this, [this]() { browseIndex(); });
        connect(indexEdit_, &QLineEdit::textChanged, this, [this]() {
            gameClosed_->setChecked(false);
            updateDestination();
        });
        connect(gameClosed_, &QCheckBox::toggled, this, [this]() { updateDestination(); });
        connect(directoryEdit_, &QLineEdit::textChanged, this, [this]() { updateDestination(); });
        connect(gameVersion_, &QComboBox::currentIndexChanged, this, [this]() {
            updateFormatOptions(containerFormat_->currentData().toInt());
        });
        connect(containerFormat_, &QComboBox::currentIndexChanged, this, [this]() { updateFormat(); });
        connect(buttons_, &QDialogButtonBox::accepted, this, [this]() {
            updateDestination();
            if (buttons_->button(QDialogButtonBox::Save)->isEnabled()) {
                accept();
            }
        });
        connect(buttons_, &QDialogButtonBox::rejected, this, &QDialog::reject);

        const QSettings settings;
        restoreGeometry(settings.value(QLatin1String(kGeometrySettingsKey)).toByteArray());
        const QString lastGame = settings.value(QLatin1String(kLastGameSettingsKey)).toString();
        const QSignalBlocker blocker(gameVersion_);
        for (int index = 0; index < gameVersion_->count(); ++index) {
            const auto game = static_cast<ExportGameVersion>(gameVersion_->itemData(index).toInt());
            if (fls::exportGameCode(game) == lastGame) {
                gameVersion_->setCurrentIndex(index);
                break;
            }
        }
        updateFormatOptions(settings.value(QLatin1String(kLastContainerFormatSettingsKey),
                                            static_cast<int>(ExportContainerFormat::PgsFolder)).toInt());
    }

    ~ExportAssetDialog() override {
        QSettings().setValue(QLatin1String(kGeometrySettingsKey), saveGeometry());
    }

    ExportAssetSelection selection() const {
        ExportAssetSelection selected;
        selected.directory = QFileInfo(destinationDirectory()).absoluteFilePath();
        selected.gameVersion = static_cast<ExportGameVersion>(gameVersion_->currentData().toInt());
        selected.containerFormat = selectedFormat();
        selected.wgsTarget = wgsTarget_;
        selected.azimuthTarget = azimuthTarget_;
        selected.layerChoices = {maskWarning_.keepsWarning(), logoWarning_.keepsWarning(),
                                  shapeWarning_.keepsWarning()};
        selected.layerChoices.remapShapes = shapeWarning_.remapsWarning();
        if (selected.layerChoices.remapShapes) {
            selected.layerChoices.shapeRemappings = shapeRemappings_.value(warningGame_);
        }

        return selected;
    }

private:
    ExportWarningRow addWarningRow(QVBoxLayout *layout, const QString &name, bool keepOnly = false) {
        ExportWarningRow warning;
        warning.row = new QWidget(this);
        auto *rowLayout = new QHBoxLayout(warning.row);
        rowLayout->setContentsMargins(0, 0, 0, 0);
        rowLayout->setSpacing(kLayoutSpacing);
        warning.label = new QLabel(warning.row);
        warning.label->setObjectName(name);
        warning.label->setTextFormat(Qt::PlainText);
        warning.label->setWordWrap(true);
        setUiState(warning.label, QStringLiteral("warning"));
        warning.choice = new QComboBox(warning.row);
        warning.choice->setProperty("uiCompactDropDown", true);
        warning.choice->setObjectName(name + QStringLiteral("Choice"));
        if (!keepOnly) {
            warning.choice->addItem(kDiscardChoiceText, static_cast<int>(WarningChoice::Discard));
        }
        warning.choice->addItem(kKeepChoiceText, static_cast<int>(WarningChoice::Keep));
        sizeWarningChoice(*warning.choice);
        rowLayout->addWidget(warning.label, 1);
        rowLayout->addWidget(warning.choice);
        layout->addWidget(warning.row);
        connect(warning.choice, &QComboBox::currentIndexChanged, this, [this]() { updateExportButtonText(); });

        return warning;
    }

    void updateWarnings(ExportGameVersion game) {
        const auto warnings = layerWarnings_ ? layerWarnings_(game) : fls::ExportLayerWarnings{};
        warningGame_ = game;
        incompatibleShapes_ = warnings.incompatibleShapeIds;
        const bool importProfile = selectedFormat() == ExportContainerFormat::WgsFh5ToMotorsport;
        const QString gameName = gameVersion_->currentText();
        const QString name = importProfile ? QStringLiteral("Forza Horizon 5") : gameName;
        const bool carWarning = livery_ && (carId_ != 0 || game != ExportGameVersion::Motorsport2)
            && !sharedCarRegistry().isSupported(carId_, fls::exportGameCode(game));
        const bool motorsportCarWarning = livery_ && importProfile && !sharedCarRegistry().isSupported(
            carId_, fls::exportGameCode(ExportGameVersion::Motorsport2023));

        carWarning_.update(QStringLiteral("Car model is not supported in %1")
            .arg(carWarning ? name : gameName), carWarning || motorsportCarWarning);
        maskWarning_.update(QStringLiteral("Masks are not supported in %1 (%2 layers)").arg(name).arg(warnings.masks),
                            warnings.masks > 0);
        maskWarning_.choice->setToolTip(fls::isXbox360ExportGame(game)
            ? QStringLiteral("Keep exports these layers as ordinary vinyl.") : QString());
        logoWarning_.update(QStringLiteral("Incompatible logos for %1 (%2 layers)").arg(name).arg(warnings.logos),
                            warnings.logos > 0);
        shapeWarning_.update(QStringLiteral("Incompatible shapes for %1 (%2 layers)").arg(name).arg(warnings.shapes),
                             warnings.shapes > 0);
        updateExportButtonText();
    }

    void updateExportButtonText() {
        remappingsButton_->setEnabled(shapeWarning_.remapsWarning() && !incompatibleShapes_.isEmpty());
        const bool keepsWarning = carWarning_.keepsWarning() || maskWarning_.keepsWarning()
            || logoWarning_.keepsWarning() || shapeWarning_.keepsWarning();
        buttons_->button(QDialogButtonBox::Save)->setText(keepsWarning
            ? QStringLiteral("Export anyway (I know what I am doing)") : QStringLiteral("Export"));
    }

    ExportContainerFormat selectedFormat() const {
        return static_cast<ExportContainerFormat>(containerFormat_->currentData().toInt());
    }

    bool wgsSelected() const {
        return selectedFormat() == ExportContainerFormat::WgsAppend
            || selectedFormat() == ExportContainerFormat::WgsFh5ToMotorsport;
    }

    bool azimuthAvailable(ExportGameVersion game) const {
        return selectedFormat() == ExportContainerFormat::PgsFolder && fls::supportsAzimuthExport(game);
    }

    void updateFormatOptions(int preferredFormat) {
        const QSignalBlocker blocker(containerFormat_);
        const auto game = static_cast<ExportGameVersion>(gameVersion_->currentData().toInt());

        containerFormat_->clear();
        for (const ExportContainerOption &option : kContainerOptions) {
            if (supportsExportContainer(game, option.format, livery_)) {
                containerFormat_->addItem(QString::fromLatin1(option.label), static_cast<int>(option.format));
            }
        }
        const int preferredIndex = containerFormat_->findData(preferredFormat);
        if (preferredIndex >= 0) {
            containerFormat_->setCurrentIndex(preferredIndex);
        }
        updateFormat();
    }

    void updateFormat() {
        const auto game = static_cast<ExportGameVersion>(gameVersion_->currentData().toInt());
        const bool xbox360 = fls::isXbox360ExportGame(game);
        const bool wgs = wgsSelected();
        const bool azimuth = azimuthAvailable(game);
        const bool useAzimuth = azimuth && azimuthOptions_->isChecked();
        const bool importProfile = selectedFormat() == ExportContainerFormat::WgsFh5ToMotorsport;
        const QSignalBlocker gameClosedBlocker(gameClosed_);

        if (wgs && wgsPathGame_ != game) {
            const QSignalBlocker blocker(indexEdit_);
            if (wgsPathGame_) {
                wgsPaths_.insert(*wgsPathGame_, indexEdit_->text());
            }
            wgsPathGame_ = game;
            indexEdit_->setText(wgsPaths_.value(game,
                QSettings().value(wgsPathSettingsKey(game)).toString()));
            gameClosed_->setChecked(false);
        }
        if (wgs != wgsActive_) {
            const QSignalBlocker blocker(directoryEdit_);
            if (wgs) {
                pgsDirectory_ = directoryEdit_->text();
                directoryEdit_->clear();
            } else {
                directoryEdit_->setText(pgsDirectory_);
            }
            gameClosed_->setChecked(false);
            wgsActive_ = wgs;
        }
        if (azimuth && azimuthPathGame_ != game) {
            const QSignalBlocker blocker(azimuthProfileEdit_);
            if (azimuthPathGame_) {
                azimuthPaths_.insert(*azimuthPathGame_, azimuthProfileEdit_->text());
            }
            azimuthPathGame_ = game;
            azimuthProfileEdit_->setText(azimuthPaths_.value(game,
                QSettings().value(azimuthPathSettingsKey(game)).toString()));
        }
        directoryEdit_->setEnabled(!wgs && !useAzimuth);
        browse_->setEnabled(!wgs && !useAzimuth);
        folderHint_->setVisible(!wgs && !xbox360 && !useAzimuth);
        azimuthOptions_->setVisible(azimuth);
        wgsOptions_->setVisible(wgs);
        gameClosed_->setText(QStringLiteral("%1 is closed and cloud synchronization has finished")
            .arg(gameVersion_->currentText()));
        updateWarnings(importProfile ? ExportGameVersion::Horizon5 : game);
        updateDestination();
    }

    void browseIndex() {
        const QString current = QDir::fromNativeSeparators(indexEdit_->text().trimmed());
        const QString start = QFileInfo(current).exists() ? current : pgsDirectory_;
        const QString path = QFileDialog::getOpenFileName(
            this, QStringLiteral("Select WGS Profile"), start,
            QStringLiteral("WGS profile index (containers.index)"),
            nullptr, QFileDialog::DontUseNativeDialog);
        if (!path.isEmpty()) {
            indexEdit_->setText(QDir::toNativeSeparators(path));
        }
    }

    void browseAzimuthProfile() {
        const QString current = QDir::fromNativeSeparators(azimuthProfileEdit_->text().trimmed());
        const QString start = QFileInfo(current).isDir() ? current : destinationDirectory();
        const QString folder = QFileDialog::getExistingDirectory(
            this, QStringLiteral("Select Azimuth Save Profile"), start,
            QFileDialog::ShowDirsOnly | QFileDialog::DontUseNativeDialog);
        if (!folder.isEmpty()) {
            azimuthProfileEdit_->setText(QDir::toNativeSeparators(folder));
        }
    }

    QString destinationDirectory() const {
        const QString path = QDir::fromNativeSeparators(directoryEdit_->text().trimmed());

        return path.isEmpty() ? QString() : QDir::cleanPath(path);
    }

    void browseDirectory() {
        const QString current = destinationDirectory();
        const QString startDirectory = QFileInfo(current).isDir() ? current : QDir::homePath();
        const QString directory = QFileDialog::getExistingDirectory(
            this, QStringLiteral("Export Destination"), startDirectory,
            QFileDialog::ShowDirsOnly | QFileDialog::DontUseNativeDialog);
        if (!directory.isEmpty()) {
            directoryEdit_->setText(QDir::toNativeSeparators(directory));
        }
    }

    void updateDestination() {
        const auto game = static_cast<ExportGameVersion>(gameVersion_->currentData().toInt());
        const bool unsupportedFormat = containerFormat_->currentIndex() < 0
            || !supportsExportContainer(game, selectedFormat(), livery_);

        wgsTarget_.reset();
        azimuthTarget_.reset();
        if (unsupportedFormat) {
            setUiState(hint_, QStringLiteral("error"));
            hint_->setText(QStringLiteral("Choose a container format supported by %1.").arg(gameVersion_->currentText()));
            buttons_->button(QDialogButtonBox::Save)->setEnabled(false);
            return;
        }
        setUiState(hint_, QString());
        if (wgsSelected()) {
            const QString path = QDir::fromNativeSeparators(indexEdit_->text().trimmed());
            profileEdit_->clear();
            buttons_->button(QDialogButtonBox::Save)->setEnabled(false);
            try {
                const auto kind = livery_ ? fls::WgsAssetKind::Livery : fls::WgsAssetKind::Group;
                wgsTarget_ = fls::inspectWgsAppendTarget(path, game, kind, carId_);
                const QString profile = QFileInfo(wgsTarget_->indexPath).absolutePath();
                const QSignalBlocker blocker(directoryEdit_);
                directoryEdit_->setText(QDir::toNativeSeparators(profile));
                profileEdit_->setText(QDir(profile).dirName());
                buttons_->button(QDialogButtonBox::Save)->setEnabled(gameClosed_->isChecked());
                hint_->setText(QStringLiteral("Adds a new container and backs up the profile index."));
            } catch (const std::exception &error) {
                const QSignalBlocker blocker(directoryEdit_);
                directoryEdit_->clear();
                hint_->setText(path.isEmpty()
                    ? QStringLiteral("Select containers.index from the WGS save profile for %1.")
                        .arg(gameVersion_->currentText())
                    : QString::fromUtf8(error.what()));
            }
            return;
        }
        if (azimuthAvailable(game) && azimuthOptions_->isChecked()) {
            const QString path = QDir::fromNativeSeparators(azimuthProfileEdit_->text().trimmed());
            buttons_->button(QDialogButtonBox::Save)->setEnabled(false);
            try {
                azimuthTarget_ = fls::inspectAzimuthProfile(path, game);
                const bool validCar = !livery_ || carId_ > 0;
                buttons_->button(QDialogButtonBox::Save)->setEnabled(validCar);
                hint_->setText(validCar
                    ? QStringLiteral("Close Azimuth before exporting to the save profile.")
                    : QStringLiteral("Choose the livery’s target car before exporting to Azimuth."));
            } catch (const std::exception &error) {
                hint_->setText(QString::fromUtf8(error.what()));
            }
            return;
        }
        const QString directory = destinationDirectory();
        const bool valid = !directory.isEmpty() && QDir::isAbsolutePath(directory)
            && QFileInfo(directory).isDir();

        buttons_->button(QDialogButtonBox::Save)->setEnabled(valid);
        hint_->setText(valid
            ? QStringLiteral("Ready to export to %1.").arg(gameVersion_->currentText())
            : QStringLiteral("Choose an existing destination folder with an absolute path."));
    }

    QLineEdit *directoryEdit_ = nullptr;
    QLineEdit *indexEdit_ = nullptr;
    QLineEdit *profileEdit_ = nullptr;
    QLineEdit *azimuthProfileEdit_ = nullptr;
    QComboBox *gameVersion_ = nullptr;
    QComboBox *containerFormat_ = nullptr;
    QLabel *hint_ = nullptr;
    ExportWarningRow carWarning_;
    ExportWarningRow maskWarning_;
    ExportWarningRow logoWarning_;
    ExportWarningRow shapeWarning_;
    QLabel *folderHint_ = nullptr;
    QPushButton *browse_ = nullptr;
    QGroupBox *wgsOptions_ = nullptr;
    QGroupBox *azimuthOptions_ = nullptr;
    QCheckBox *gameClosed_ = nullptr;
    QDialogButtonBox *buttons_ = nullptr;
    QPushButton *remappingsButton_ = nullptr;
    QString pgsDirectory_;
    QMap<ExportGameVersion, QString> wgsPaths_;
    QMap<ExportGameVersion, QString> azimuthPaths_;
    std::optional<fls::WgsExportTarget> wgsTarget_;
    std::optional<fls::AzimuthExportTarget> azimuthTarget_;
    std::optional<ExportGameVersion> wgsPathGame_;
    std::optional<ExportGameVersion> azimuthPathGame_;
    std::function<fls::ExportLayerWarnings(ExportGameVersion)> layerWarnings_;
    QHash<quint16, quint64> incompatibleShapes_;
    QMap<ExportGameVersion, QHash<quint16, quint16>> shapeRemappings_;
    ExportGameVersion warningGame_ = ExportGameVersion::Horizon6;
    bool livery_ = false;
    bool wgsActive_ = false;
    int carId_ = 0;
};

} // namespace

void rememberExportSelection(const ExportAssetSelection &selection) {
    QSettings settings;
    settings.setValue(QLatin1String(kLastGameSettingsKey), fls::exportGameCode(selection.gameVersion));
    settings.setValue(QLatin1String(kLastContainerFormatSettingsKey), static_cast<int>(selection.containerFormat));
    if (selection.wgsTarget) {
        settings.setValue(wgsPathSettingsKey(selection.gameVersion),
                          QDir::toNativeSeparators(selection.wgsTarget->indexPath));
    }
    if (selection.azimuthTarget) {
        settings.setValue(azimuthPathSettingsKey(selection.gameVersion),
                          QDir::toNativeSeparators(selection.azimuthTarget->profilePath));
    }
}

std::optional<ExportAssetSelection> showExportAssetDialog(
    QWidget *parent, const QString &startDirectory, const QString &projectName, bool livery,
    int carId, const std::function<fls::ExportLayerWarnings(ExportGameVersion)> &layerWarnings) {
    ExportAssetDialog dialog(parent, startDirectory, projectName, livery, carId, layerWarnings);
    if (dialog.exec() != QDialog::Accepted) {
        return std::nullopt;
    }

    return dialog.selection();
}

} // namespace gui
