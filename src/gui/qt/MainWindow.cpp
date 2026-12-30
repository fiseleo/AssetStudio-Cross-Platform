#include "MainWindow.hpp"
#include "AssetTableModel.hpp"
#include "ComboBoxSizing.hpp"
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
#include "mesh/MeshDecoder.hpp"
#include "unity/Parse.hpp"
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
#include <chrono>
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
    std::optional<renderer::RenderMesh> mesh;
    renderer::MaterialParams material;
    std::string error;
};

using namespace unity::detail;

const unity::AssetRecord *resolve(unity::AssetDatabase &db, const unity::AssetRecord &source,
                                  const unity::SerializedFile &file, unity::PPtr<> ref) {
    if (ref.is_null())
        return nullptr;
    std::filesystem::path external;
    if (ref.file_id) {
        if (ref.file_id < 0 || size_t(ref.file_id) > file.externals.size())
            return nullptr;
        external = std::filesystem::path(file.externals[size_t(ref.file_id - 1)].path).filename();
    }
    for (const auto &record : db.records()) {
        if (record.path_id != ref.path_id)
            continue;
        if (ref.file_id ? (std::filesystem::path(record.internal_file).filename() == external ||
                           std::filesystem::path(record.source_file).filename() == external)
                        : (record.internal_file == source.internal_file && record.source_file == source.source_file))
            return &record;
    }
    return nullptr;
}

// A stripped MeshFilter has two consecutive pointers. Skinned renderers need
// the TypeTree because the renderer fields preceding m_Mesh vary by version.
Bytes previewField(const unity::ObjectReader &reader, std::string_view name) {
    const auto &file = reader.file();
    if (auto tree = file.tree(reader.info()); tree && !tree->nodes.empty()) {
        for (auto field : take(unity::TypeTreeSerializer::fields(*tree, reader.reader())))
            if (field.name == name)
                return field.data;
        return {};
    }
    if (reader.info().class_id == 137)
        return {};
    size_t stride = file.header.version >= 14 ? 12 : 8;
    size_t offset = file.target_platform == -2 ? 4 + 2 * stride : 0;
    if (reader.info().class_id == 33)
        offset += stride;
    return reader.raw().subspan(std::min(offset, reader.raw().size()));
}

unity::PPtr<> readPointer(Cursor &r, const unity::SerializedFile &file) {
    return {r.i32(), file.header.version >= 14 ? r.get<int64_t>() : r.i32()};
}

const unity::AssetRecord *linkedMesh(unity::AssetDatabase &db, const unity::AssetRecord &object) {
    auto owner = take(db.object(object.asset_id));
    auto &file = owner->reader.file();
    Cursor components(previewField(owner->reader, "m_Component"), file.header.endian);
    bool legacy = !file.version.at_least(5, 5);
    for (auto n = components.count(file.header.version >= 14 ? 12 : 8); n; --n) {
        if (legacy)
            components.skip(4);
        auto component = resolve(db, object, file, readPointer(components, file));
        if (!component || (component->class_id != 33 && component->class_id != 137))
            continue;
        auto filter = take(db.object(component->asset_id));
        auto &source = filter->reader.file();
        auto field = previewField(filter->reader, "m_Mesh");
        if (field.empty())
            continue;
        Cursor pointer(field, source.header.endian);
        auto mesh = resolve(db, *component, source, readPointer(pointer, source));
        if (mesh && mesh->class_id == 43)
            return mesh;
    }
    return nullptr;
}

renderer::RenderMesh previewMesh(unity::AssetDatabase &db, const unity::AssetRecord &asset) {
    auto record = asset.class_id == 1 ? linkedMesh(db, asset) : &asset;
    require(record, "GameObject has no resolvable mesh");
    auto object = take(db.object(record->asset_id));
    auto &source = std::get<unity::Mesh>(object->value);
    io::ByteBuffer streamed;
    if (source.vertex_buffer.empty() && source.stream.size) {
        require(source.stream.size <= (256u << 20), "Mesh stream too large for preview");
        auto stream = take(db.stream(record->asset_id, source.stream));
        streamed = take(stream.read_range(0, size_t(source.stream.size)));
    }
    auto decoded = take(mesh::MeshDecoder::decode(*object, streamed));
    renderer::RenderMesh result;
    result.vertices.resize(decoded.positions.size());
    for (size_t i = 0; i < result.vertices.size(); ++i) {
        auto &vertex = result.vertices[i];
        auto p = decoded.positions[i];
        vertex.pos = {p[0], p[1], p[2]};
        if (i < decoded.normals.size()) {
            auto n = decoded.normals[i];
            vertex.normal = {n[0], n[1], n[2]};
        }
        if (i < decoded.uv[0].size())
            vertex.uv = {decoded.uv[0][i][0], decoded.uv[0][i][1]};
        if (i < decoded.joints.size() && i < decoded.weights.size()) {
            auto j = decoded.joints[i];
            auto w = decoded.weights[i];
            vertex.bone_indices = {j[0], j[1], j[2], j[3]};
            vertex.bone_weights = {w[0], w[1], w[2], w[3]};
        }
    }
    for (auto &part : decoded.primitives)
        if (part.mode == 4)
            result.indices.insert(result.indices.end(), part.indices.begin(), part.indices.end());
    require(!result.indices.empty(), "Mesh has no triangles to preview");
    return result;
}

renderer::MaterialParams previewMaterial(unity::AssetDatabase &db, uint64_t id) {
    renderer::MaterialParams params;
    auto object = db.object(id);
    if (!object)
        return params;
    if (auto material = std::get_if<unity::Material>(&(*object)->value))
        for (auto &keyword : material->keywords)
            if (keyword == "_DOUBLESIDED_ON")
                params.double_sided = true;
    auto dump = (*object)->dump();
    if (!dump || !dump->contains("m_SavedProperties"))
        return params;
    auto &saved = dump->at("m_SavedProperties");
    for (const auto &entry : saved.value("m_Colors", nlohmann::json::array())) {
        const auto &color = entry.at("second");
        if (entry.at("first") == "_Color" || entry.at("first") == "_BaseColor")
            params.base_color = {color.value("r", 1.f), color.value("g", 1.f),
                                 color.value("b", 1.f), color.value("a", 1.f)};
    }
    for (const auto &entry : saved.value("m_Floats", nlohmann::json::array())) {
        auto &key = entry.at("first");
        float value = entry.at("second").get<float>();
        if (key == "_Metallic")
            params.metallic = value;
        else if (key == "_Glossiness" || key == "_Smoothness")
            params.roughness = 1 - value;
        else if (key == "_Cull")
            params.double_sided = value == 0;
    }
    return params;
}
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
    fitComboBoxWidth(type_, 180, 320);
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
    fitComboBoxWidth(type_, 180, 320);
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
        std::vector<std::filesystem::path> all_files;
        for (qsizetype i = 0; i < paths.size(); ++i) {
            auto path_str = paths[i].toStdString();
            report(0.0, l.text("status.loading_file", {{"path", path_str}}));
            auto native = native_path(paths[i]);
            std::error_code ec;
            if (std::filesystem::is_directory(native, ec)) {
                auto collected = unity::AssetDatabase::collect_files(native, &token);
                if (!collected)
                    throw std::runtime_error(l.text("error.load_failed", {{"path", path_str}, {"error", collected.error().message}}));
                all_files.reserve(all_files.size() + collected->size());
                for (const auto &entry : *collected)
                    all_files.push_back(entry);
            } else {
                all_files.push_back(std::move(native));
            }
        }
        if (!all_files.empty()) {
            std::size_t last_reported = 0;
            auto last_time = std::chrono::steady_clock::now();
            auto progress_cb = [&](std::size_t done, std::size_t total, std::string_view current) {
                if (total == 0)
                    return;
                const auto now = std::chrono::steady_clock::now();
                if (done != 1 && done != total && (done - last_reported) < 16 &&
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - last_time).count() < 50)
                    return;
                last_reported = done;
                last_time = now;
                report(0.95 * double(done) / double(total),
                       "(" + std::to_string(done) + "/" + std::to_string(total) + ") " + std::string(current));
            };
            auto result = loaded->db->load_files(all_files, &token, nullptr, progress_cb);
            if (!result)
                throw std::runtime_error(l.text("error.load_failed", {{"path", paths.first().toStdString()}, {"error", result.error().message}}));
        }
        report(0.97, l.text("panel.scene_hierarchy"));
        loaded->scene = SceneHierarchyBuilder::build(*loaded->db, &token);
        for (const auto &r : loaded->db->records())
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
        fitComboBoxWidth(type_, 180, 320);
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
        if (token.is_cancelled())
            return;
        if (a.class_id == 28 || a.class_id == 213 || a.class_id == 89) {
            auto image = exporter::PipelineExporter::preview(*db, a);
            if (image)
                result->image = std::move(*image);
            else
                result->error = image.error().message;
        } else if (a.class_id == 43 || a.class_id == 1) {
            auto mesh = checked([&] { return previewMesh(*db, a); });
            if (mesh)
                result->mesh = std::move(*mesh);
            else
                result->error = mesh.error().message;
        } else if (a.class_id == 21) {
            result->material = checked([&] { return previewMaterial(*db, id); }).value_or(renderer::MaterialParams{});
        }
    }, [this, result, id](const JobInfo &job) {
        if (job.id != inspecting_ || job.status != JobStatus::Completed)
            return;
        auto &a = db_->records().at(id - 1);
        inspector_->display(result->model);
        tree_->display(result->model);
        dump_->display(result->model, a.serialized_size);
        if (!result->image.rgba.empty())
            preview_->displayTextureVulkan(result->image);
        else if (result->mesh)
            preview_->displayMesh(std::move(*result->mesh));
        else if (a.class_id == 21)
            preview_->displayMaterial(result->material);
        else if (a.class_id == 74)
            preview_->display({}, tr("AnimationClip %1\nPreview requires a matching rig and mesh.")
                                      .arg(QString::fromStdString(a.name)));
        else
            preview_->display({}, QString::fromStdString(result->error.empty() ? a.class_name : result->error));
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
        if (summary->failed && summary->exported == 0 && summary->skipped == 0)
            throw std::runtime_error(l.text("error.export_failed", {{"error", summary->errors.front()}}));
        report(1.0, l.text("status.export_summary", {
                            {"exported", std::to_string(summary->exported)},
                            {"skipped", std::to_string(summary->skipped)},
                            {"failed", std::to_string(summary->failed)}}));
    }, [this, summary](const JobInfo &job) {
        if (job.status == JobStatus::Completed)
            message(qtext(l_, "status.export_summary", {
                                {"exported", std::to_string(summary->exported)},
                                {"skipped", std::to_string(summary->skipped)},
                                {"failed", std::to_string(summary->failed)}}));
        if (summary->failed) {
            for (auto &error : summary->errors)
                jobs_.log(error);
            logs_->display(jobs_.logs());
        }
    });
}
}
