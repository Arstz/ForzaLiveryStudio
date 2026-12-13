#pragma once

#include "azimuth_save_writer.h"
#include "core_types.h"
#include "game_export.h"
#include "wgs_save_writer.h"
#include "editor_state.h"
#include "layer_tree_model.h"
#include "layer_tree_view.h"
#include "gui/key_bindings.h"
#include "project_canvas.h"
#include "settings_dialog.h"
#include "theme_manager.h"

#include <QtCore>
#include <QtWidgets>

#include <array>
#include <atomic>
#include <functional>
#include <memory>

class QDockWidget;
class QAction;
class QLabel;
class QLockFile;
class QMenu;
class QProgressBar;
class QObject;
class QModelIndex;
class QTreeView;
class QDragEnterEvent;
class QDragMoveEvent;
class QDropEvent;
class QUrl;
class QWidget;
class QToolButton;
class QSplitter;
class QToolBar;

namespace gui {

class CarPreviewWidget;
class ClipboardBufferWidget;
class ColorPaletteWidget;
class EditorState;
class HeaderMetadataWidget;
class LiverySectionBar;
class PropertyPanel;
class ShapesBrowserWidget;
class ToolSettingsWidget;
struct MeshFillResult;

class MainWindow final : public QMainWindow {
public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;

    bool loadProject(const QString &path, QString *error = nullptr);
    bool loadLivery(const QString &path, QString *error = nullptr);
    bool importAny(const QString &path, QString *error = nullptr);
    bool newProject(QString *error = nullptr);
    bool newProject(bool livery, QString *error, int carId = 0);
    bool saveProjectJson(const QString &path, QString *error = nullptr);
    bool loadProjectJson(const QString &path, QString *error = nullptr);
    bool recoverUnexpectedScratchProject();
    void deleteSelectedLayers();
    void copySelection();
    void cutSelection();
    void pasteClipboard();
    void stampSelection();
    void sampleGuideColorToSelection();
    void insertShape(int shapeId);
    void replaceSelectedShape(int shapeId);
    void insertLogo(const QString &game, quint32 rasterId, int width, int height);
    void placeTextDialog();
    void saveCurrentSelectionAsCustomGroup();
    void insertCustomGroup(const QString &name, const ProjectClipboard &clipboard);
    bool importGuideLayer(const QString &path, QString *error = nullptr);
    void groupOrUngroupSelection();
    void ungroupSelectionFlat();
    void collapseAllGroups();
    void undo();
    void redo();
    void noteProjectGeometryChanged(bool refreshPreviews = false);
    void noteProjectStructureChanged();
    void centerViewOnSelection();
    void fitViewToVisibleArea();
    void alignSelection(ProjectCanvas::AlignEdge edge);
    void distributeSelection(ProjectCanvas::DistributeAxis axis);
    void setToolName(const QString &name);

private:
    bool event(QEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void paintEvent(QPaintEvent *event) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dragMoveEvent(QDragMoveEvent *event) override;
    void dropEvent(QDropEvent *event) override;
    void closeEvent(QCloseEvent *event) override;
    bool confirmDiscardUnsavedChanges();
    void updateWindowTitle();

    void importFileDialog();
    void importGuideLayerDialog();
    void preprocessSelectedGuide();
    void createRegions();
    void fillRegions();
    void rebuildSectionBar();
    void setActiveSection(const QString &sectionGroupId);
    void prebakeLiverySectionCaches();
    QString activeLiverySectionId() const;
    int activeLiverySectionSlot() const;
    void updateCarUnwrapOverlay();
    void exportDialog();
    void exportProjectSvgDialog();
    bool exportFolderImpl(const QString &folder, fls::ExportGameVersion game,
                          const fls::ExportLayerChoices &choices, QString *error,
                          const fls::WgsExportTarget *wgsTarget = nullptr,
                          const fls::AzimuthExportTarget *azimuthTarget = nullptr);
    void setTargetCarDialog();
    void newProjectDialog();
    void saveProjectJsonDialog();
    void saveProjectJsonAsDialog();
    void autosaveProject();
    void initializeScratchSession();
    void saveScratchProject();
    bool writeScratchCopy(QString *error = nullptr);
    void clearScratchCopy();
    void loadProjectJsonDialog();
    void openRecentProjectJson(const QString &path);
    void rememberRecentProjectJson(const QString &path);
    void refreshRecentProjectJsonMenu();
    void showHeaderMetadataDock();
    void applyHeaderMetadata();
    void refreshHeaderMetadataWidget();
    QString targetCarLabel() const;
    void scheduleLayoutSave();
    void saveLayout();
    bool restoreLayout();
    void resetLayout();
    void applyDefaultLayoutSizes();
    void showSettingsDialog();
    void restartApplication();
    void applyTheme(UiTheme theme, bool save = true);
    void refreshThemedIcons();
    void applyBehaviorSettings(const BehaviorSettings &settings, bool save = true);
    void configureAutosaveTimer(const BehaviorSettings &settings);
    QAction *registerShortcutAction(QAction *action,
                                    const QString &id,
                                    const QString &label,
                                    const QString &iconName = QString(),
                                    bool mirroredIcon = false,
                                    QWidget *focusOwner = nullptr);
    QAction *trackIconAction(QAction *action, const QString &iconName, bool mirroredIcon = false);
    QVector<ShortcutSettingsItem> shortcutSettingsItems() const;
    void applyShortcutSettings(const QVector<ShortcutSettingsItem> &items);
    void refreshShortcutActionText(QAction *action,
                                   const QString &id,
                                   const QString &label,
                                   const QKeySequence &shortcut) const;
    enum class ProjectPreviewMode { Automatic, Keep, Clear };
    void setProject(fls::Project project, ProjectPreviewMode previewMode = ProjectPreviewMode::Automatic);
    void updateStatus();
    void updateClipboardWidget();
    void updateColorPaletteWidget();
    void updateLastSelectedShapeDefaults();
    void toggleContourLeewayEntry(const QString &entryId);
    void clearContourLeewayEntry();
    void updateSelectionFromTree();
    void syncTreeSelectionFromIds();
    void revealTreeIndex(const QModelIndex &index);
    QVector<QString> selectedEntryIds() const;
    fls::Project *project();
    QVector<fls::scene::Group *> selectedGroups();
    void refreshSelectionProperties();
    bool refreshPropertyBoxFieldsFromCanvas();
    void startPenFill(const QVector<PenLoop> &loops,
                      const std::optional<QColor> &fillColor = std::nullopt,
                      bool fillMask = false);
    void startLiningFill(const QVector<PenPoint> &points,
                         double width,
                         const std::optional<QColor> &fillColor = std::nullopt);
    void startMeshFill(const QString &meshId);
    void stopMeshFill();
    void finishMeshFill(quint64 generation, const QString &meshId, MeshFillResult result);
    using GeneratedFillProgress =
        std::function<void(int, int, int)>;
    using GeneratedFillFunction = std::function<PenFillResult(
        const std::function<bool()> &, const GeneratedFillProgress &)>;
    void prepareGeneratedFill(const std::optional<QColor> &fillColor,
                              const QString &label,
                              const QString &tool,
                              bool fillMask = false);
    void startGeneratedFillTask(GeneratedFillFunction fill);
    void clearGeneratedFillState();
    void cancelActiveFills();
    void cancelGeneratedFill();
    void refreshGeneratedFillElapsedTime();
    void updateGeneratedFillProgress(quint64 generation, int placementCount,
                                     int workCompleted, int workTotal);
    void finishGeneratedFill(quint64 generation, PenFillResult result);
    void cancelRegionFill();
    void updateRegionFillProgress(quint64 generation, const QString &phase,
                                  int completed, int total);
    void finishRegionFill(quint64 generation, RegionFillBatchResult result);
    void insertGeneratedFill(const QString &groupName,
                             const QString &displayName,
                             const QVector<QPair<int, QTransform>> &placements);
    void insertGeneratedRegionVariants(
        const QString &groupName,
        const QString &displayName,
        const QVector<GeneratedRegionVariant> &variants,
        const QVector<QString> &insertionEntries,
        const QImage &differenceHeatmap,
        const QString &sourceGuideId);
    bool copySelectionToClipboard();
    void executeSelectionCommand(EditorCommandType type, bool flatten = false);
    bool ensureProjectForInsertion();
    static QString defaultShapeLayerName(quint16 shapeId);
    void insertShapeLayer(std::unique_ptr<fls::scene::Shape> layer);
    bool loadImportedProject(const std::function<fls::Project()> &load,
                             const QString &statusMessage,
                             QString *error);
    enum class ExternalDropKind {
        Unsupported,
        ProjectJson,
        CGroup,
        Image,
    };
    ExternalDropKind classifyExternalDropPath(const QString &path) const;
    bool handleExternalDropUrls(const QList<QUrl> &urls);
    QStringList idsForIndex(const QModelIndex &index) const;
    bool isVisibleSideDock(QDockWidget &dock) const;
    void preserveSideDockWidths();
    void restoreSideDockWidths();
    void scheduleLayoutRepaint();
    void repaintLayout();
    void normalizeDockResizeCursor();
    void clearDockResizeCursorOverride();
    void installDockAreaCollapseButton(QDockWidget *dock, Qt::DockWidgetArea fallbackArea);
    void toggleDockAreaCollapsed(Qt::DockWidgetArea area, QDockWidget *anchorDock = nullptr, QToolButton *anchorButton = nullptr);
    void updateDockCollapseButton(QDockWidget *dock, Qt::DockWidgetArea area);
    void syncDockCollapseButtons();
    void updateDockCollapseButtonVisibility();
    QVector<QDockWidget *> dockWidgetsInArea(Qt::DockWidgetArea area) const;

    void setupCanvas();
    void setupTreeView();
    void setupDocks();
    QDockWidget *addPanelDock(const QString &title, const QString &objectName,
                              const QString &iconName, Qt::DockWidgetArea area, QWidget *content,
                              bool scrollable = false);
    void connectEditorStateSignals();
    void setupFileMenu();
    void setupEditMenu();
    void bindEditorAction(QAction *action, const QString &id, std::function<void()> handler);
    void setupImgGenMenu();
    void setupOptionsMenu();
    void setupToolbar();
    void setupToolSettings();
    void setupToolOptionShortcuts();
    void positionToolSettings();
    void refreshToolSettings();
    void setToolOption(const QString &key, const QVariant &value);
    void applyToolbarStyle(bool vertical);
    void setupWindowMenu();
    void importCarModel();
    void loadCarModel(const QString &path, bool automatic, const QString &game = {});
    void maybeAutoLoadCarForProject(bool replaceLoadedModel = false, bool offerGameFolderSetup = true);

    EditorState *state_ = nullptr;
    KeyBindingRouter *keyBindings_ = nullptr;
    ProjectCanvas *canvas_ = nullptr;
    QStatusBar *canvasStatusBar_ = nullptr;
    ClipboardBufferWidget *clipboardWidget_ = nullptr;
    ColorPaletteWidget *colorPalette_ = nullptr;
    ShapesBrowserWidget *shapesBrowser_ = nullptr;
    CarPreviewWidget *carPreview_ = nullptr;
    QDockWidget *carPreviewDock_ = nullptr;
    QAction *carUnwrapAction_ = nullptr;
    QAction *sectionWireframeAction_ = nullptr;
    LayerTreeView *tree_ = nullptr;
    LiverySectionBar *sectionBar_ = nullptr;
    QSplitter *layersSplitter_ = nullptr;
    QLabel *details_ = nullptr;
    QToolBar *toolBar_ = nullptr;
    QToolBar *toolSettingsBar_ = nullptr;
    ToolSettingsWidget *toolSettings_ = nullptr;
    QAction *marqueeToolAction_ = nullptr;
    QAction *skewToolAction_ = nullptr;
    QAction *opacityToolAction_ = nullptr;
    QTimer *autosaveTimer_ = nullptr;
    QTimer *scratchTimer_ = nullptr;
    QTimer *layoutSaveTimer_ = nullptr;
    HeaderMetadataWidget *headerMetadata_ = nullptr;
    QDockWidget *headerMetadataDock_ = nullptr;
    PropertyPanel *properties_ = nullptr;
    LayerTreeModel *treeModel_ = nullptr;
    QMenu *recentProjectMenu_ = nullptr;
    QString creatorName_;
    QString projectJsonPath_;
    QString scratchSessionId_;
    QByteArray defaultLayoutState_;
    std::unique_ptr<QLockFile> scratchLock_;
    bool defaultLayoutPending_ = false;
    bool layoutInitialized_ = false;
    bool layoutRepaintPending_ = false;
    bool layoutRepainted_ = false;
    bool sideDockWidthRestorePending_ = false;
    bool syncingSelection_ = false;
    bool updatingSelectionFromTree_ = false;
    bool loadingProperties_ = false;
    QVector<QPersistentModelIndex> autoExpandedTreeIndexes_;
    QStringList autoExpandedGroupIds_;
    bool dockResizeCursorOverrideActive_ = false;
    QSet<QString> promptedGameFolders_;
    bool restartRequested_ = false;
    struct DockAreaCollapseState {
        Qt::DockWidgetArea area = Qt::NoDockWidgetArea;
        bool collapsed = false;
        QDockWidget *anchorDock = nullptr;
        QToolButton *anchorButton = nullptr;
        bool anchorWidgetWasVisible = false;
        QSize anchorMaximumSize;
        QVector<QWidget *> hiddenTitleWidgets;
        QVector<QDockWidget *> hiddenDocks;
        int expandedExtent = 0;
    };
    QVector<DockAreaCollapseState> dockAreaCollapseStates_;
    struct DockCollapseButton {
        QDockWidget *dock = nullptr;
        QToolButton *button = nullptr;
        Qt::DockWidgetArea fallbackArea = Qt::NoDockWidgetArea;
    };
    QVector<DockCollapseButton> dockCollapseButtons_;
    QVector<QDockWidget *> dockWidgets_;
    struct SideDockWidth {
        QDockWidget *dock;
        int width;
    };
    QVector<SideDockWidth> sideDockWidthsBeforeResize_;

    struct ShortcutAction {
        QString id;
        QString label;
        QString actionLabel;
        QKeySequence defaultShortcut;
        QKeySequence currentShortcut;
        QAction *action = nullptr;
    };
    struct IconAction {
        QAction *action = nullptr;
        QString iconName;
        bool mirrored = false;
    };
    QVector<ShortcutAction> shortcutActions_;
    QVector<IconAction> iconActions_;
    UiTheme theme_ = kDefaultUiTheme;
    bool haveLastSelectedShapeDefaults_ = false;
    std::array<quint8, 4> lastSelectedShapeColor_ = {255, 255, 255, 255};
    double lastSelectedShapeScaleX_ = 1.0;
    double lastSelectedShapeScaleY_ = 1.0;
    std::shared_ptr<std::atomic_bool> generatedFillCancel_;
    QVector<QString> generatedFillInsertionEntries_;
    std::optional<QString> generatedFillTopSectionId_;
    QSet<QString> generatedFillGuideSelection_;
    std::array<quint8, 4> generatedFillColor_ = {255, 255, 255, 255};
    QString generatedFillLabel_;
    QString generatedFillTool_;
    QString contourLeewayEntryId_;
    QString generatedFillLeewayEntryId_;
    QElapsedTimer generatedFillElapsed_;
    QTimer *generatedFillElapsedTimer_ = nullptr;
    QProgressBar *generatedFillProgress_ = nullptr;
    quint64 generatedFillGeneration_ = 0;
    int generatedFillPlacementCount_ = 0;
    int generatedFillWorkCompleted_ = 0;
    int generatedFillWorkTotal_ = 0;
    bool generatedFillMask_ = false;
    int regionMergeAreaThreshold_ = 12;
    std::shared_ptr<std::atomic_bool> regionFillCancel_;
    quint64 regionFillGeneration_ = 0;
    QVector<QString> regionFillInsertionEntries_;
    QProgressBar *regionFillProgress_ = nullptr;
};

} // namespace gui
