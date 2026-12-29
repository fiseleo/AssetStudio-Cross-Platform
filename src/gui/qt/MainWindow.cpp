#include "MainWindow.hpp"
#include "AssetTableModel.hpp"
#include "DumpViewerWidget.hpp"
#include "ExportDialog.hpp"
#include "InspectorWidget.hpp"
#include "LogViewerWidget.hpp"
#include "PreviewWidget.hpp"
#include "SceneTreeModel.hpp"
#include "SettingsDialog.hpp"
#include "TaskManagerWidget.hpp"
#include "ThemeManager.hpp"
#include "TypeTreeWidget.hpp"
#include "exporter/PipelineExporter.hpp"
#include <QCheckBox>
#include <QComboBox>
#include <QDockWidget>
#include <QDragEnterEvent>
#include <QFileDialog>
#include <QHeaderView>
#include <QLineEdit>
#include <QMenuBar>
#include <QMessageBox>
#include <QMimeData>
#include <QSplitter>
#include <QStatusBar>
#include <QTableView>
#include <QTimer>
#include <QToolBar>
#include <set>

namespace assetstudio::gui {
namespace {
QStringList pathsFrom(const QMimeData *mime) {
    QStringList paths;
    for (auto &url : mime->urls())
        if (url.isLocalFile())
            paths.append(url.toLocalFile());
    return paths;
}
struct Loaded {
    std::shared_ptr<unity::AssetDatabase> db = std::make_shared<unity::AssetDatabase>();
    SceneHierarchy scene;
    std::set<std::string> types;
};
struct Inspection {
    InspectorModel model;
    texture::DecodedImage image;
    std::string error;
};
}

MainWindow::MainWindow(AppSettings s, Localization l, std::filesystem::path catalogs, std::filesystem::path config)
    : settings_(std::move(s)), l_(std::move(l)), catalogs_(std::move(catalogs)), config_(std::move(config)) {
    resize(1350, 850);
    setAcceptDrops(true);
    auto bar = addToolBar(QString{});
    auto menu = [&](const char *key) {
        auto m = menuBar()->addMenu(QString{});
        translations_.push_back([this, m, key] { m->setTitle(qtext(l_, key)); });
        return m;
    };
    auto file = menu("menu.file");
    auto view = menu("menu.view");
    auto help = menu("menu.help");
    auto action = [&](const char *key, QKeySequence shortcut, auto slot) {
        auto a = file->addAction(QString{});
        a->setShortcut(shortcut);
        connect(a, &QAction::triggered, this, slot);
        bar->addAction(a);
        translations_.push_back([this, a, key] { a->setText(qtext(l_, key)); });
        return a;
    };
    action("menu.open_file", QKeySequence::Open, [this] {
        open(QFileDialog::getOpenFileNames(this, qtext(l_, "menu.open_file")));
    });
    action("menu.open_folder", QKeySequence("Ctrl+Shift+O"), [this] {
        auto path = QFileDialog::getExistingDirectory(this, qtext(l_, "menu.open_folder"));
        if (!path.isEmpty())
            open({path});
    });
    export_ = action("menu.export", QKeySequence("Ctrl+E"), [this] { exportAssets(); });
    export_->setEnabled(false);
    action("menu.settings", QKeySequence("Ctrl+,"), [this] { settings(); });
    help->addAction(qtext(l_, "app.title"), this, [this] {
        QMessageBox::about(this, windowTitle(), windowTitle() + "\nQt " + qVersion());
    });

    auto splitter = new QSplitter;
    table_ = new QTableView;
    tableModel_ = new AssetTableModel(list_, l_, this);
    table_->setModel(tableModel_);
    table_->verticalHeader()->hide();
    table_->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    table_->setAlternatingRowColors(true);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setSelectionMode(QAbstractItemView::ExtendedSelection);
    table_->setColumnWidth(0, 210);
    table_->sortByColumn(0, Qt::AscendingOrder);
    table_->setSortingEnabled(true);
    preview_ = new PreviewWidget;
    splitter->addWidget(table_);
    splitter->addWidget(preview_);
    splitter->setSizes({650, 350});
    setCentralWidget(splitter);

    auto dock = [&](const char *key, QWidget *widget, Qt::DockWidgetArea area) {
        auto d = new QDockWidget(this);
        d->setWidget(widget);
        addDockWidget(area, d);
        view->addAction(d->toggleViewAction());
        translations_.push_back([this, d, key] { d->setWindowTitle(qtext(l_, key)); });
        return d;
    };
    auto scene = new QTreeView;
    scene->setHeaderHidden(true);
    scene->setUniformRowHeights(true);
    treeModel_ = new SceneTreeModel(this);
    scene->setModel(treeModel_);
    dock("panel.scene_hierarchy", scene, Qt::LeftDockWidgetArea);
    inspector_ = new InspectorWidget;
    tree_ = new TypeTreeWidget;
    dump_ = new DumpViewerWidget;
    tasks_ = new TaskManagerWidget(jobs_);
    logs_ = new LogViewerWidget;
    auto properties = dock("panel.inspector", inspector_, Qt::RightDockWidgetArea);
    tabifyDockWidget(properties, dock("panel.typetree", tree_, Qt::RightDockWidgetArea));
    tabifyDockWidget(properties, dock("panel.dump_viewer", dump_, Qt::RightDockWidgetArea));
    properties->raise();
    auto activity = dock("panel.task_manager", tasks_, Qt::BottomDockWidgetArea);
    tabifyDockWidget(activity, dock("panel.log_viewer", logs_, Qt::BottomDockWidgetArea));
    activity->raise();

    addToolBarBreak();
    auto filters = addToolBar(QString{});
    search_ = new QLineEdit;
    container_ = new QLineEdit;
    pathId_ = new QLineEdit;
    regex_ = new QCheckBox;
    type_ = new QComboBox;
    type_->addItem(QString{});
    filters->addWidget(search_);
    filters->addWidget(regex_);
    filters->addWidget(type_);
    filters->addWidget(container_);
    filters->addWidget(pathId_);
    auto clear = filters->addAction(QString{});
    translations_.push_back([this, clear, filters, bar] {
        bar->setWindowTitle(qtext(l_, "menu.file"));
        filters->setWindowTitle(qtext(l_, "panel.asset_list"));
        clear->setText(qtext(l_, "filter.clear"));
        preview_->setAccessibleName(qtext(l_, "panel.preview"));
    });
    auto debounce = new QTimer(this);
    debounce->setSingleShot(true);
    debounce->setInterval(180);
    connect(debounce, &QTimer::timeout, this, &MainWindow::filter);
    for (auto edit : {search_, container_, pathId_})
        connect(edit, &QLineEdit::textChanged, this, [debounce] { debounce->start(); });
    connect(type_, &QComboBox::currentIndexChanged, this, &MainWindow::filter);
    connect(regex_, &QCheckBox::toggled, this, &MainWindow::filter);
    connect(clear, &QAction::triggered, this, [this] {
        search_->clear();
        pathId_->clear();
        container_->clear();
        type_->setCurrentIndex(0);
        regex_->setChecked(false);
        filter();
    });

    connect(tableModel_, &QAbstractItemModel::modelReset, this, &MainWindow::restoreSelection);
    auto selection = table_->selectionModel();
    connect(selection, &QItemSelectionModel::selectionChanged, this,
            [this](const QItemSelection &added, const QItemSelection &removed) {
        auto updateRows = [&](const QItemSelection &ranges, bool selected) {
            for (auto &range : ranges)
                for (int row = range.top(); row <= range.bottom(); ++row)
                    list_.select(list_.at(size_t(row)).asset_id, selected);
        };
        updateRows(removed, false);
        updateRows(added, true);
    });
    connect(selection, &QItemSelectionModel::currentRowChanged, this, [this](const QModelIndex &idx) {
        if (idx.isValid())
            inspect(list_.at(size_t(idx.row())).asset_id);
    });
    connect(scene, &QTreeView::clicked, this, [this](const QModelIndex &idx) {
        auto id = idx.data(Qt::UserRole).toULongLong();
        for (size_t i = 0; i < list_.size(); ++i)
            if (list_.at(i).asset_id == id) {
                table_->selectRow(int(i));
                table_->scrollTo(tableModel_->index(int(i), 0));
                return;
            }
        inspect(id);
    });
    dump_->requestPage = [this](size_t offset) {
        if (!current_)
            return;
        jobs_.cancel(hexJob_);
        auto result = std::make_shared<std::string>();
        hexJob_ = run("Hex", [db = db_, id = current_, offset, result](auto &, auto &) {
            auto page = InspectorModel::hex_page(*db, db->records().at(id - 1), offset);
            if (!page)
                throw page.error();
            *result = std::move(*page);
        }, [this, result](const JobInfo &job) {
            if (job.id == hexJob_ && job.status == JobStatus::Completed)
                dump_->setHex(*result);
        });
    };
    timer_ = new QTimer(this);
    connect(timer_, &QTimer::timeout, this, &MainWindow::poll);
    translate();
}

void MainWindow::translate() {
    setWindowTitle(qtext(l_, "app.title"));
    for (auto &apply : translations_)
        apply();
    search_->setPlaceholderText(qtext(l_, "filter.search"));
    container_->setPlaceholderText(qtext(l_, "column.container"));
    pathId_->setPlaceholderText(qtext(l_, "column.path_id"));
    regex_->setText(qtext(l_, "filter.regex"));
    type_->setItemText(0, qtext(l_, "filter.all_types"));
    tableModel_->translate();
    tasks_->display(jobs_.history(), l_);
    statusBar()->showMessage(qtext(l_, "status.ready"));
}

void MainWindow::saveSettings() {
    if (auto result = settings_.save(config_); !result)
        message(QString::fromStdString(result.error().message));
}

void MainWindow::settings() {
    SettingsDialog dialog(l_, settings_, this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    settings_ = dialog.settings();
    ThemeManager::apply(settings_.theme);
    if (auto loaded = l_.load(catalogs_, settings_.language); !loaded)
        message(QString::fromStdString(loaded.error().message));
    translate();
    saveSettings();
}

void MainWindow::filter() {
    AssetFilter f;
    f.search = search_->text().toStdString();
    f.container = container_->text().toStdString();
    if (type_->currentIndex() > 0)
        f.type = type_->currentText().toStdString();
    f.regex = regex_->isChecked();
    if (!pathId_->text().isEmpty()) {
        bool valid = false;
        f.path_id = pathId_->text().toLongLong(&valid);
        if (!valid) {
            statusBar()->showMessage(qtext(l_, "column.path_id") + " ?");
            return;
        }
    }
    auto result = tableModel_->filter(std::move(f));
    statusBar()->showMessage(result ? qtext(l_, "status.assets_loaded", {{"count", std::to_string(list_.size())}})
                                    : QString::fromStdString(result.error().message));
}

void MainWindow::restoreSelection() {
    if (list_.selection().empty())
        return;
    QItemSelection selected;
    for (int row = 0; row < tableModel_->rowCount(); ++row) {
        if (!list_.selection().contains(list_.at(size_t(row)).asset_id))
            continue;
        int start = row;
        while (row + 1 < tableModel_->rowCount() && list_.selection().contains(list_.at(size_t(row + 1)).asset_id))
            ++row;
        selected.select(tableModel_->index(start, 0), tableModel_->index(row, 5));
    }
    QSignalBlocker guard(table_->selectionModel());
    table_->selectionModel()->select(selected, QItemSelectionModel::ClearAndSelect);
}

void MainWindow::dragEnterEvent(QDragEnterEvent *event) {
    if (!pathsFrom(event->mimeData()).isEmpty())
        event->acceptProposedAction();
}
void MainWindow::dropEvent(QDropEvent *event) {
    open(pathsFrom(event->mimeData()));
    event->acceptProposedAction();
}

void MainWindow::message(const QString &text) {
    statusBar()->showMessage(text);
    jobs_.log(text.toStdString());
    logs_->display(jobs_.logs());
}

uint64_t MainWindow::run(std::string label, GuiTaskManager::Job work, std::function<void(const JobInfo &)> done) {
    auto id = jobs_.submit(std::move(label), std::move(work));
    pending_.emplace(id, std::move(done));
    timer_->start(100);
    return id;
}

void MainWindow::poll() {
    // A terminal snapshot synchronizes access to each worker's result.
    auto history = jobs_.history();
    tasks_->display(history, l_);
    for (auto &job : history) {
        if (job.status == JobStatus::Queued || job.status == JobStatus::Running)
            continue;
        auto entry = pending_.extract(job.id);
        if (entry.empty())
            continue;
        if (job.status == JobStatus::Failed)
            message(QString::fromStdString(job.error));
        else if (job.status == JobStatus::Cancelled && job.id != inspecting_ && job.id != hexJob_)
            message(qtext(l_, "status.cancelled"));
        entry.mapped()(job);
    }
    if (pending_.empty())
        timer_->stop();
}

void MainWindow::open(const QStringList &paths) {
    if (paths.isEmpty())
        return;
    jobs_.cancel(loading_);
    auto loaded = std::make_shared<Loaded>();
    message(qtext(l_, "status.loading_file", {{"path", paths.first().toStdString()}}));
    loading_ = run(l_.text("status.loading"), [paths, loaded, l = l_](auto &token, auto &report) {
        for (qsizetype i = 0; i < paths.size(); ++i) {
            auto path = paths[i].toStdString();
            report(double(i) / double(paths.size() + 1), l.text("status.loading_file", {{"path", path}}));
            auto result = loaded->db->load(native_path(paths[i]), &token);
            if (!result)
                throw std::runtime_error(l.text("error.load_failed", {{"path", path}, {"error", result.error().message}}));
        }
        report(double(paths.size()) / double(paths.size() + 1), l.text("panel.scene_hierarchy"));
        loaded->scene = SceneHierarchyBuilder::build(*loaded->db, &token);
        for (auto &r : loaded->db->records())
            loaded->types.insert(r.class_name);
    }, [this, loaded](const JobInfo &job) {
        if (loading_ != job.id || job.status != JobStatus::Completed)
            return;
        inspect(0);
        tableModel_->reset(*loaded->db);
        db_ = loaded->db;
        treeModel_->reset(std::move(loaded->scene));
        QSignalBlocker guard(type_);
        type_->clear();
        type_->addItem(qtext(l_, "filter.all_types"));
        for (auto &name : loaded->types)
            type_->addItem(QString::fromStdString(name));
        export_->setEnabled(!db_->records().empty());
        filter();
        message(qtext(l_, "status.assets_loaded", {{"count", std::to_string(db_->records().size())}}));
    });
}

void MainWindow::inspect(uint64_t id) {
    jobs_.cancel(inspecting_);
    jobs_.cancel(hexJob_);
    inspecting_ = hexJob_ = 0;
    current_ = id;
    inspector_->display({});
    tree_->display({});
    dump_->display({}, 0);
    preview_->display({}, {});
    if (!id)
        return;
    auto result = std::make_shared<Inspection>();
    inspecting_ = run(l_.text("panel.inspector"), [db = db_, id, result](auto &token, auto &) {
        auto &a = db->records().at(id - 1);
        result->model = InspectorModel::build(a, db.get());
        if (!token.is_cancelled() && (a.class_id == 28 || a.class_id == 213)) {
            auto image = exporter::PipelineExporter::preview(*db, a);
            if (image)
                result->image = std::move(*image);
            else
                result->error = image.error().message;
        }
    }, [this, result, id](const JobInfo &job) {
        if (job.id != inspecting_ || job.status != JobStatus::Completed)
            return;
        auto &a = db_->records().at(id - 1);
        inspector_->display(result->model);
        tree_->display(result->model);
        dump_->display(result->model, a.serialized_size);
        auto label = result->error.empty() ? a.class_name : result->error;
        preview_->display(result->image, QString::fromStdString(label), a.class_id == 43 ? id : 0);
    });
}

void MainWindow::exportAssets() {
    auto db = db_;
    auto ids = list_.selection();
    ExportDialog dialog(l_, settings_, ids.size(), this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    settings_ = dialog.settings();
    saveSettings();
    auto selected = dialog.selectedOnly();
    auto count = selected ? ids.size() : db->records().size();
    auto label = l_.text("status.exporting", {{"count", std::to_string(count)}});
    message(QString::fromStdString(label));
    auto summary = std::make_shared<exporter::ExportReport>();
    run(label, [db, ids = std::move(ids), selected, options = dialog.options(), summary, l = l_]
        (const core::CancellationToken &token, const GuiTaskManager::Report &report) {
        exporter::ExportControl control{selected ? &ids : nullptr, &token, [&](const core::Progress &p) {
            if (p.total)
                report(double(p.completed) / double(p.total), l.text("menu.export") + " " + p.stage);
        }};
        auto result = exporter::PipelineExporter::run(*db, options, control);
        if (!result)
            throw std::runtime_error(l.text("error.export_failed", {{"error", result.error().message}}));
        *summary = std::move(*result);
        if (summary->failed)
            throw std::runtime_error(l.text("error.export_failed", {{"error", summary->errors.front()}}));
    }, [this, summary](const JobInfo &job) {
        if (job.status == JobStatus::Completed)
            message(qtext(l_, "status.export_complete") + QString(" (%1)").arg(summary->exported));
        if (summary->failed) {
            for (auto &error : summary->errors)
                jobs_.log(error);
            logs_->display(jobs_.logs());
        }
    });
}
}
