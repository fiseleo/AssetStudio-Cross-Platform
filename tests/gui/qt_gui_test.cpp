#include <gtest/gtest.h>

#include "core/Error.hpp"
#include "gui/core/AppSettings.hpp"
#include "gui/core/AssetListController.hpp"
#include "gui/core/GuiTaskManager.hpp"
#include "gui/core/InspectorModel.hpp"
#include "gui/core/Localization.hpp"
#include "gui/core/SceneHierarchyBuilder.hpp"
#include "gui/qt/AssetTableModel.hpp"
#include "gui/qt/DumpViewerWidget.hpp"
#include "gui/qt/ExportDialog.hpp"
#include "gui/qt/InspectorWidget.hpp"
#include "gui/qt/LogViewerWidget.hpp"
#include "gui/qt/MainWindow.hpp"
#include "gui/qt/PreviewWidget.hpp"
#include "gui/qt/SceneTreeModel.hpp"
#include "gui/qt/SettingsDialog.hpp"
#include "gui/qt/TaskManagerWidget.hpp"
#include "gui/qt/ThemeManager.hpp"
#include "gui/qt/TypeTreeWidget.hpp"
#include "texture/TextureTypes.hpp"
#include "unity/assets/AssetDatabase.hpp"

#include <nlohmann/json.hpp>

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QDockWidget>
#include <QGraphicsItem>
#include <QGraphicsPixmapItem>
#include <QGraphicsRectItem>
#include <QGraphicsScene>
#include <QGraphicsTextItem>
#include <QLineEdit>
#include <QMenuBar>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSignalSpy>
#include <QSpinBox>
#include <QStatusBar>
#include <QTableView>
#include <QTemporaryDir>
#include <QTreeView>
#include <QTreeWidget>
#include <QVariant>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifndef ASSETSTUDIO_I18N_DIR
#define ASSETSTUDIO_I18N_DIR "resources/i18n"
#endif

namespace {

namespace core = assetstudio::core;
namespace gui = assetstudio::gui;
namespace texture = assetstudio::texture;
namespace unity = assetstudio::unity;
namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

fs::path i18n_directory() { return fs::path{ASSETSTUDIO_I18N_DIR}; }

bool write_text(const fs::path &path, std::string_view text) {
    if (path.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        if (ec)
            return false;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return out.good();
}

bool write_bytes(const fs::path &path, std::span<const uint8_t> bytes) {
    if (path.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        if (ec)
            return false;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    out.write(reinterpret_cast<const char *>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    return out.good();
}

template <class T> void put_le(Bytes &out, T value) {
    std::array<uint8_t, sizeof(T)> buffer{};
    for (size_t i = 0; i < sizeof(T); ++i)
        buffer[i] =
            static_cast<uint8_t>((static_cast<uint64_t>(value) >> (8 * i)) & 0xFFu);
    out.insert(out.end(), buffer.begin(), buffer.end());
}

template <class T> void put_be(Bytes &out, T value) {
    std::array<uint8_t, sizeof(T)> buffer{};
    for (size_t i = 0; i < sizeof(T); ++i)
        buffer[i] = static_cast<uint8_t>(
            (static_cast<uint64_t>(value) >> (8 * (sizeof(T) - 1 - i))) & 0xFFu);
    out.insert(out.end(), buffer.begin(), buffer.end());
}

void append_zeros(Bytes &out, size_t count) { out.resize(out.size() + count, 0); }

void pad_to(Bytes &out, size_t alignment) {
    while (out.size() % alignment)
        out.push_back(0);
}

void append_cstr(Bytes &out, std::string_view text) {
    out.insert(out.end(), text.begin(), text.end());
    out.push_back(0);
}

// Builds a real SerializedFile with many named TextAsset objects without a TypeTree.
Bytes build_large_serialized(size_t count) {
    Bytes data;
    std::vector<uint64_t> offsets;
    std::vector<uint32_t> sizes;
    offsets.reserve(count);
    sizes.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        offsets.push_back(static_cast<uint64_t>(data.size()));
        const std::string name = "Asset_" + std::to_string(i);
        const size_t start = data.size();
        put_le<uint32_t>(data, static_cast<uint32_t>(name.size()));
        data.insert(data.end(), name.begin(), name.end());
        pad_to(data, 4);
        sizes.push_back(static_cast<uint32_t>(data.size() - start));
    }

    Bytes metadata;
    append_cstr(metadata, "2022.3.10f1");
    put_le<int32_t>(metadata, 5);
    metadata.push_back(0); // enable_type_tree
    put_le<uint32_t>(metadata, 1);
    put_le<int32_t>(metadata, 49); // TextAsset
    metadata.push_back(0);         // stripped
    put_le<uint16_t>(metadata, 0xFFFFu);
    append_zeros(metadata, 16); // old type hash
    put_le<uint32_t>(metadata, static_cast<uint32_t>(count));
    for (size_t i = 0; i < count; ++i) {
        pad_to(metadata, 4);
        put_le<int64_t>(metadata, int64_t{100000} + static_cast<int64_t>(i) * 3);
        put_le<uint32_t>(metadata, static_cast<uint32_t>(offsets[i]));
        put_le<uint32_t>(metadata, sizes[i]);
        put_le<int32_t>(metadata, 0);
    }
    put_le<uint32_t>(metadata, 0); // scripts
    put_le<uint32_t>(metadata, 0); // externals
    append_cstr(metadata, "");     // user information

    const size_t data_offset = (20 + metadata.size() + 15) & ~size_t{15};
    const size_t file_size = data_offset + data.size();
    Bytes bytes;
    put_be<uint32_t>(bytes, static_cast<uint32_t>(metadata.size()));
    put_be<uint32_t>(bytes, static_cast<uint32_t>(file_size));
    put_be<uint32_t>(bytes, 17);
    put_be<uint32_t>(bytes, static_cast<uint32_t>(data_offset));
    bytes.push_back(0);
    append_zeros(bytes, 3);
    bytes.insert(bytes.end(), metadata.begin(), metadata.end());
    bytes.resize(data_offset, 0);
    bytes.insert(bytes.end(), data.begin(), data.end());
    return bytes;
}

unity::AssetRecord make_record(uint64_t id, std::string name, std::string type,
                               std::string container, int64_t path_id, uint32_t size,
                               std::string version, int32_t class_id = 0) {
    unity::AssetRecord record;
    record.asset_id = id;
    record.path_id = path_id;
    record.class_id = class_id;
    record.class_name = std::move(type);
    record.name = std::move(name);
    record.container = std::move(container);
    record.source_file = "test.assets";
    record.internal_file = "CAB-test";
    record.file_offset = 0;
    record.serialized_size = size;
    record.unity_version = std::move(version);
    return record;
}

core::VoidResult load_records(unity::AssetDatabase &db, const fs::path &path,
                              const std::vector<unity::AssetRecord> &records) {
    nlohmann::json array = nlohmann::json::array();
    for (const auto &record : records)
        array.push_back(record);
    if (!write_text(path, array.dump()))
        return std::unexpected(
            core::Error{core::ErrorCode::IoError, "Cannot write test index", path.string()});
    return db.load_index(path);
}

void pump_events() { QCoreApplication::processEvents(); }

void load_english(gui::Localization &localization) {
    const auto loaded = localization.load(i18n_directory(), "en_US");
    ASSERT_TRUE(loaded) << loaded.error().message;
}

std::vector<unity::AssetRecord> table_records() {
    return {
        make_record(1, "Beta", "Texture2D", "c/b", 20, 100, "2020.3.0f1"),
        make_record(2, "alpha", "AudioClip", "c/a", 10, 300, "2022.3.10f1"),
        make_record(3, "Gamma", "Texture2D", "c/a", 30, 100, "2019.4.0f1"),
        make_record(4, "alpha", "Material", "", 5, 200, "2022.3.10f1"),
    };
}

} // namespace

// ===========================================================================
// AssetTableModel
// ===========================================================================

TEST(AssetTableModelTest, ExposesRowsColumnsDataHeadersSortingAndFilters) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    unity::AssetDatabase db;
    const fs::path index_path = fs::path(temp.path().toStdString()) / "index.json";
    auto loaded = load_records(db, index_path, table_records());
    ASSERT_TRUE(loaded) << loaded.error().message;

    gui::Localization language;
    load_english(language);
    gui::AssetListController list(db);
    gui::AssetTableModel model(list, language, nullptr);

    EXPECT_EQ(model.rowCount(), 4);
    EXPECT_EQ(model.columnCount(), 6);
    EXPECT_EQ(model.columnCount(model.index(0, 0)), 0);
    EXPECT_EQ(model.rowCount(model.index(0, 0)), 0);

    const std::array<std::string_view, 6> header_keys{
        "column.name", "column.type", "column.container",
        "column.path_id", "column.size", "column.version"};
    for (int column = 0; column < 6; ++column) {
        EXPECT_EQ(model.headerData(column, Qt::Horizontal, Qt::DisplayRole).toString(),
                  QString::fromStdString(language.text(header_keys[size_t(column)])))
            << "column " << column;
    }
    EXPECT_NE(model.headerData(6, Qt::Horizontal, Qt::DisplayRole).toString(),
              QString::fromStdString(language.text("column.name")));
    EXPECT_NE(model.headerData(-1, Qt::Horizontal, Qt::DisplayRole).toString(),
              QString::fromStdString(language.text("column.name")));
    EXPECT_FALSE(model.headerData(0, Qt::Horizontal, Qt::ToolTipRole).isValid());

    const QModelIndex first = model.index(0, 0);
    ASSERT_TRUE(first.isValid());
    EXPECT_EQ(model.data(first, Qt::DisplayRole).toString(), QStringLiteral("Beta"));
    EXPECT_EQ(model.data(model.index(0, 1), Qt::DisplayRole).toString(), QStringLiteral("Texture2D"));
    EXPECT_EQ(model.data(model.index(0, 2), Qt::DisplayRole).toString(), QStringLiteral("c/b"));
    EXPECT_EQ(model.data(model.index(0, 3), Qt::DisplayRole).toLongLong(), qlonglong{20});
    EXPECT_EQ(model.data(model.index(0, 3), Qt::DisplayRole).typeId(), QMetaType::LongLong);
    EXPECT_EQ(model.data(model.index(0, 4), Qt::DisplayRole).toULongLong(), qulonglong{100});
    EXPECT_EQ(model.data(model.index(0, 5), Qt::DisplayRole).toString(),
              QStringLiteral("2020.3.0f1"));
    EXPECT_FALSE(model.data(QModelIndex()).isValid());
    EXPECT_FALSE(model.data(first, Qt::ToolTipRole).isValid());
    EXPECT_FALSE(model.data(QModelIndex(), Qt::DisplayRole).isValid());

    QSignalSpy reset_spy(&model, &QAbstractItemModel::modelReset);
    ASSERT_TRUE(reset_spy.isValid());
    model.sort(static_cast<int>(gui::Column::Name), Qt::AscendingOrder);
    ASSERT_EQ(reset_spy.count(), 1);
    // Case-sensitive ordering: "Beta" < "Gamma" < "alpha"; equal alpha rows keep asset_id order.
    EXPECT_EQ(model.data(model.index(0, 0)).toString(), QStringLiteral("Beta"));
    EXPECT_EQ(model.data(model.index(1, 0)).toString(), QStringLiteral("Gamma"));
    EXPECT_EQ(model.data(model.index(2, 0)).toString(), QStringLiteral("alpha"));
    EXPECT_EQ(model.data(model.index(2, 3)).toLongLong(), qlonglong{10});
    EXPECT_EQ(model.data(model.index(3, 3)).toLongLong(), qlonglong{5});

    model.sort(static_cast<int>(gui::Column::Size), Qt::DescendingOrder);
    ASSERT_EQ(reset_spy.count(), 2);
    EXPECT_EQ(model.data(model.index(0, 4)).toULongLong(), qulonglong{300});
    EXPECT_EQ(model.data(model.index(1, 4)).toULongLong(), qulonglong{200});
    EXPECT_EQ(model.data(model.index(2, 4)).toULongLong(), qulonglong{100});
    EXPECT_EQ(model.data(model.index(2, 3)).toLongLong(), qlonglong{20});
    EXPECT_EQ(model.data(model.index(3, 4)).toULongLong(), qulonglong{100});
    EXPECT_EQ(model.data(model.index(3, 3)).toLongLong(), qlonglong{30});

    model.sort(-1, Qt::AscendingOrder);
    model.sort(6, Qt::AscendingOrder);
    EXPECT_EQ(reset_spy.count(), 2);

    QSignalSpy header_spy(&model, &QAbstractItemModel::headerDataChanged);
    ASSERT_TRUE(header_spy.isValid());
    model.translate();
    EXPECT_EQ(header_spy.count(), 1);

    QSignalSpy filter_spy(&model, &QAbstractItemModel::modelReset);
    gui::AssetFilter filter;
    filter.type = "Texture2D";
    auto filtered = model.filter(filter);
    ASSERT_TRUE(filtered) << filtered.error().message;
    EXPECT_EQ(filter_spy.count(), 1);
    ASSERT_EQ(model.rowCount(), 2);
    for (int row = 0; row < model.rowCount(); ++row)
        EXPECT_EQ(model.data(model.index(row, 1)).toString(), QStringLiteral("Texture2D"));

    // Invalid regex reports an error and leaves visible rows unchanged.
    gui::AssetFilter bad;
    bad.regex = true;
    bad.search = "[";
    auto rejected = model.filter(bad);
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().code, core::ErrorCode::InvalidArgument);
    EXPECT_EQ(model.rowCount(), 2);

    // reset() clears the filter while retaining the last sort column/order.
    model.sort(static_cast<int>(gui::Column::PathID), Qt::AscendingOrder);
    model.reset(db);
    EXPECT_EQ(model.rowCount(), 4);
    EXPECT_EQ(model.data(model.index(0, 3)).toLongLong(), qlonglong{5});
    EXPECT_EQ(model.data(model.index(1, 3)).toLongLong(), qlonglong{10});
    EXPECT_EQ(model.data(model.index(2, 3)).toLongLong(), qlonglong{20});
    EXPECT_EQ(model.data(model.index(3, 3)).toLongLong(), qlonglong{30});

    // Empty database is safe for the model as well.
    unity::AssetDatabase empty_db;
    model.reset(empty_db);
    EXPECT_EQ(model.rowCount(), 0);
    EXPECT_EQ(model.columnCount(), 6);
    EXPECT_FALSE(model.data(model.index(0, 0)).isValid());
    pump_events();
}

TEST(AssetTableModelTest, HandlesLargeVirtualizedTable) {
    constexpr size_t row_count = 50050;
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());

    unity::AssetDatabase db;
    const fs::path asset_path = fs::path(temp.path().toStdString()) / "large.assets";
    const auto asset_bytes = build_large_serialized(row_count);
    ASSERT_TRUE(write_bytes(asset_path, asset_bytes));
    auto loaded = db.load(asset_path);
    ASSERT_TRUE(loaded) << loaded.error().message;

    gui::Localization language;
    load_english(language);
    gui::AssetListController list(db);
    gui::AssetTableModel model(list, language, nullptr);

    ASSERT_EQ(model.rowCount(), static_cast<int>(row_count));
    EXPECT_EQ(model.columnCount(), 6);
    EXPECT_EQ(model.data(model.index(0, 0)).toString(), QStringLiteral("Asset_0"));
    EXPECT_EQ(model.data(model.index(static_cast<int>(row_count) - 1, 0)).toString(),
              QStringLiteral("Asset_50049"));
    constexpr int middle = 25025;
    EXPECT_EQ(model.data(model.index(middle, 0)).toString(),
              QStringLiteral("Asset_25025"));
    EXPECT_EQ(model.data(model.index(middle, 3)).toLongLong(),
              static_cast<qlonglong>(int64_t{100000} + int64_t{middle} * 3));
    EXPECT_EQ(model.data(model.index(middle, 1)).toString(), QStringLiteral("TextAsset"));

    QSignalSpy reset_spy(&model, &QAbstractItemModel::modelReset);
    model.sort(static_cast<int>(gui::Column::PathID), Qt::DescendingOrder);
    ASSERT_EQ(reset_spy.count(), 1);
    ASSERT_EQ(model.rowCount(), static_cast<int>(row_count));
    const auto max_path = static_cast<qlonglong>(int64_t{100000} +
                                                 static_cast<int64_t>(row_count - 1) * 3);
    EXPECT_EQ(model.data(model.index(0, 3)).toLongLong(), max_path);
    constexpr int spot_row = 123;
    const qlonglong spot_path = static_cast<qlonglong>(
        int64_t{100000} + static_cast<int64_t>(row_count - 1 - spot_row) * 3);
    EXPECT_EQ(model.data(model.index(spot_row, 3)).toLongLong(), spot_path);
    EXPECT_EQ(model.data(model.index(static_cast<int>(row_count) - 1, 3)).toLongLong(),
              qlonglong{100000});
    pump_events();
}

// ===========================================================================
// SceneTreeModel
// ===========================================================================

TEST(SceneTreeModelTest, NavigatesIndexParentRowsAndData) {
    gui::SceneHierarchy scene;
    scene.nodes.resize(5);
    scene.nodes[0].asset_id = 10;
    scene.nodes[0].name = "Root";
    scene.nodes[0].parent = SIZE_MAX;
    scene.nodes[0].row = 0;
    scene.nodes[0].children = {1, 2};

    scene.nodes[1].asset_id = 11;
    scene.nodes[1].name = "ChildA";
    scene.nodes[1].parent = 0;
    scene.nodes[1].row = 0;
    scene.nodes[1].children = {3};

    scene.nodes[2].asset_id = 12;
    scene.nodes[2].name = "ChildB";
    scene.nodes[2].parent = 0;
    scene.nodes[2].row = 1;

    scene.nodes[3].asset_id = 13;
    scene.nodes[3].name = "Grandchild";
    scene.nodes[3].parent = 1;
    scene.nodes[3].row = 0;

    scene.nodes[4].asset_id = 14;
    scene.nodes[4].name = "SecondRoot";
    scene.nodes[4].parent = SIZE_MAX;
    scene.nodes[4].row = 1;
    scene.roots = {0, 4};

    gui::SceneTreeModel model;
    QSignalSpy reset_spy(&model, &QAbstractItemModel::modelReset);
    ASSERT_TRUE(reset_spy.isValid());
    model.reset(scene);
    ASSERT_EQ(reset_spy.count(), 1);

    EXPECT_EQ(model.columnCount(), 1);
    EXPECT_EQ(model.rowCount(), 2);

    const QModelIndex root = model.index(0, 0);
    ASSERT_TRUE(root.isValid());
    EXPECT_EQ(root.row(), 0);
    EXPECT_EQ(root.column(), 0);
    EXPECT_EQ(model.data(root, Qt::DisplayRole).toString(), QStringLiteral("Root"));
    EXPECT_EQ(model.data(root, Qt::UserRole).toULongLong(), qulonglong{10});
    EXPECT_FALSE(model.data(QModelIndex()).isValid());
    EXPECT_FALSE(model.data(root, Qt::ToolTipRole).isValid());
    EXPECT_FALSE(model.parent(root).isValid());
    EXPECT_EQ(model.rowCount(root), 2);

    const QModelIndex second_root = model.index(1, 0);
    ASSERT_TRUE(second_root.isValid());
    EXPECT_EQ(model.data(second_root, Qt::DisplayRole).toString(), QStringLiteral("SecondRoot"));
    EXPECT_EQ(model.data(second_root, Qt::UserRole).toULongLong(), qulonglong{14});
    EXPECT_FALSE(model.parent(second_root).isValid());
    EXPECT_EQ(model.rowCount(second_root), 0);

    EXPECT_FALSE(model.index(2, 0).isValid());
    EXPECT_FALSE(model.index(-1, 0).isValid());
    EXPECT_FALSE(model.index(0, 1).isValid());
    EXPECT_FALSE(model.index(0, 0, second_root).isValid());

    const QModelIndex child_a = model.index(0, 0, root);
    ASSERT_TRUE(child_a.isValid());
    EXPECT_EQ(model.data(child_a, Qt::DisplayRole).toString(), QStringLiteral("ChildA"));
    EXPECT_EQ(model.data(child_a, Qt::UserRole).toULongLong(), qulonglong{11});
    EXPECT_EQ(model.parent(child_a), root);
    EXPECT_EQ(model.rowCount(child_a), 1);
    EXPECT_FALSE(model.parent(QModelIndex()).isValid());

    const QModelIndex child_b = model.index(1, 0, root);
    ASSERT_TRUE(child_b.isValid());
    EXPECT_EQ(model.data(child_b, Qt::DisplayRole).toString(), QStringLiteral("ChildB"));
    EXPECT_EQ(model.parent(child_b), root);
    EXPECT_EQ(model.rowCount(child_b), 0);
    EXPECT_FALSE(model.index(0, 0, child_b).isValid());
    EXPECT_FALSE(model.index(2, 0, root).isValid());

    const QModelIndex grandchild = model.index(0, 0, child_a);
    ASSERT_TRUE(grandchild.isValid());
    EXPECT_EQ(model.data(grandchild, Qt::DisplayRole).toString(), QStringLiteral("Grandchild"));
    EXPECT_EQ(model.data(grandchild, Qt::UserRole).toULongLong(), qulonglong{13});
    EXPECT_EQ(model.parent(grandchild), child_a);
    EXPECT_EQ(model.rowCount(grandchild), 0);
    EXPECT_FALSE(model.index(0, 0, grandchild).isValid());

    gui::SceneTreeModel other;
    EXPECT_FALSE(other.parent(root).isValid());
    EXPECT_EQ(other.rowCount(child_a), 0);

    model.reset(gui::SceneHierarchy{});
    EXPECT_EQ(reset_spy.count(), 2);
    EXPECT_EQ(model.rowCount(), 0);
    EXPECT_FALSE(model.index(0, 0).isValid());
    pump_events();
}

// ===========================================================================
// ThemeManager
// ===========================================================================

TEST(ThemeManagerTest, AppliesLightDarkAndSystemStylesAndPalettes) {
    ASSERT_NE(qApp, nullptr);
    const QPalette initial = QApplication::palette();

    gui::ThemeManager::apply(gui::Theme::System);
    EXPECT_EQ(QApplication::palette(), initial);
    const QString system_qss = qApp->styleSheet();
    EXPECT_FALSE(system_qss.isEmpty());
    EXPECT_TRUE(system_qss.contains(QStringLiteral("QToolBar")));
    EXPECT_TRUE(system_qss.contains(QStringLiteral("QDockWidget::title")));
    EXPECT_TRUE(system_qss.contains(QStringLiteral("QLineEdit, QComboBox, QSpinBox")));
    EXPECT_TRUE(system_qss.contains(QStringLiteral("QToolButton:checked")));

    gui::ThemeManager::apply(gui::Theme::Light);
    const QPalette light = QApplication::palette();
    EXPECT_EQ(light.color(QPalette::Text), QColor(QStringLiteral("#182334")));
    EXPECT_EQ(light.color(QPalette::WindowText), QColor(QStringLiteral("#182334")));
    EXPECT_EQ(light.color(QPalette::ButtonText), QColor(QStringLiteral("#182334")));
    EXPECT_EQ(light.color(QPalette::Base), QColor(QStringLiteral("#ffffff")));
    EXPECT_EQ(light.color(QPalette::Window), QColor(QStringLiteral("#f0f3f7")));
    EXPECT_EQ(light.color(QPalette::Button), QColor(QStringLiteral("#f0f3f7")));
    EXPECT_EQ(light.color(QPalette::AlternateBase), QColor(QStringLiteral("#f0f3f7")));
    EXPECT_EQ(light.color(QPalette::Highlight), QColor(QStringLiteral("#2766b3")));
    EXPECT_EQ(light.color(QPalette::HighlightedText), QColor(Qt::white));
    EXPECT_EQ(light.color(QPalette::Disabled, QPalette::Text), QColor(QStringLiteral("#838a94")));
    EXPECT_EQ(qApp->styleSheet(), system_qss);

    gui::ThemeManager::apply(gui::Theme::Dark);
    const QPalette dark = QApplication::palette();
    EXPECT_EQ(dark.color(QPalette::Text), QColor(QStringLiteral("#e6edf5")));
    EXPECT_EQ(dark.color(QPalette::WindowText), QColor(QStringLiteral("#e6edf5")));
    EXPECT_EQ(dark.color(QPalette::ButtonText), QColor(QStringLiteral("#e6edf5")));
    EXPECT_EQ(dark.color(QPalette::Base), QColor(QStringLiteral("#1a2029")));
    EXPECT_EQ(dark.color(QPalette::Window), QColor(QStringLiteral("#242c38")));
    EXPECT_EQ(dark.color(QPalette::Button), QColor(QStringLiteral("#242c38")));
    EXPECT_EQ(dark.color(QPalette::AlternateBase), QColor(QStringLiteral("#242c38")));
    EXPECT_EQ(dark.color(QPalette::Highlight), QColor(QStringLiteral("#2766b3")));
    EXPECT_EQ(dark.color(QPalette::HighlightedText), QColor(Qt::white));
    EXPECT_EQ(dark.color(QPalette::Disabled, QPalette::Text), QColor(QStringLiteral("#838a94")));
    EXPECT_NE(light, dark);
    EXPECT_EQ(qApp->styleSheet(), system_qss);

    gui::ThemeManager::apply(gui::Theme::System);
    EXPECT_EQ(QApplication::palette(), initial);
    EXPECT_EQ(qApp->styleSheet(), system_qss);
    pump_events();
}

// ===========================================================================
// Dialogs and Widgets
// ===========================================================================

TEST(ExportDialogTest, ConfiguresOptionsAndSelectionMode) {
    gui::Localization language;
    load_english(language);
    gui::AppSettings initial;
    initial.preset = assetstudio::exporter::ExportPreset::Fast;
    initial.threads = 3;
    initial.io_threads = 4;
    initial.memory_limit_bytes = size_t{128} << 20;
    initial.skip_existing = true;
    initial.low_priority = true;

    gui::ExportDialog dialog(language, initial, 2, nullptr);
    dialog.show();
    pump_events();
    EXPECT_EQ(dialog.windowTitle(), QString::fromStdString(language.text("menu.export")));

    auto *directory = dialog.findChild<QLineEdit *>();
    ASSERT_NE(directory, nullptr);
    EXPECT_TRUE(directory->text().isEmpty());

    const auto buttons = dialog.findChildren<QPushButton *>();
    auto find_button = [&](const QString &prefix) -> QPushButton * {
        for (auto *button : buttons)
            if (button->text().startsWith(prefix))
                return button;
        return nullptr;
    };
    const QString selected_prefix =
        QString::fromStdString(language.text("export.export_selected"));
    auto *export_all = find_button(QString::fromStdString(language.text("export.export_all")));
    auto *export_selected = find_button(selected_prefix);
    auto *cancel = find_button(QString::fromStdString(language.text("export.cancel")));
    ASSERT_NE(export_all, nullptr);
    ASSERT_NE(export_selected, nullptr);
    ASSERT_NE(cancel, nullptr);
    EXPECT_FALSE(export_all->isEnabled());
    EXPECT_FALSE(export_selected->isEnabled());

    directory->setText(QStringLiteral("/tmp/assetstudio-export-out"));
    pump_events();
    EXPECT_TRUE(export_all->isEnabled());
    EXPECT_TRUE(export_selected->isEnabled());

    const auto check_boxes = dialog.findChildren<QCheckBox *>();
    ASSERT_EQ(check_boxes.size(), 2);
    EXPECT_TRUE(check_boxes[0]->isChecked());
    EXPECT_TRUE(check_boxes[1]->isChecked());

    export_all->click();
    pump_events();
    EXPECT_EQ(dialog.result(), static_cast<int>(QDialog::Accepted));
    EXPECT_FALSE(dialog.selectedOnly());
    const auto options = dialog.options();
    EXPECT_EQ(options.output_dir, fs::path("/tmp/assetstudio-export-out"));
    EXPECT_EQ(options.preset, assetstudio::exporter::ExportPreset::Fast);
    EXPECT_EQ(options.threads, size_t{3});
    EXPECT_EQ(options.io_threads, size_t{4});
    EXPECT_EQ(options.memory_limit_bytes, size_t{128} << 20);
    EXPECT_TRUE(options.skip_existing);
    EXPECT_TRUE(options.low_priority);
    EXPECT_EQ(dialog.settings(), initial);

    gui::ExportDialog no_selection(language, initial, 0, nullptr);
    auto *no_selection_dir = no_selection.findChild<QLineEdit *>();
    ASSERT_NE(no_selection_dir, nullptr);
    no_selection_dir->setText(QStringLiteral("/tmp/assetstudio-export-out"));
    pump_events();
    const auto no_selection_buttons = no_selection.findChildren<QPushButton *>();
    QPushButton *no_selection_selected = nullptr;
    QPushButton *no_selection_all = nullptr;
    QPushButton *no_selection_cancel = nullptr;
    for (auto *button : no_selection_buttons) {
        if (button->text().startsWith(selected_prefix))
            no_selection_selected = button;
        if (button->text() == QString::fromStdString(language.text("export.export_all")))
            no_selection_all = button;
        if (button->text() == QString::fromStdString(language.text("export.cancel")))
            no_selection_cancel = button;
    }
    ASSERT_NE(no_selection_selected, nullptr);
    ASSERT_NE(no_selection_all, nullptr);
    ASSERT_NE(no_selection_cancel, nullptr);
    EXPECT_FALSE(no_selection_selected->isEnabled());
    EXPECT_TRUE(no_selection_all->isEnabled());
    no_selection_cancel->click();
    pump_events();
    EXPECT_EQ(no_selection.result(), static_cast<int>(QDialog::Rejected));

    gui::ExportDialog selected_mode(language, gui::AppSettings{}, 3, nullptr);
    auto *selected_dir = selected_mode.findChild<QLineEdit *>();
    ASSERT_NE(selected_dir, nullptr);
    selected_dir->setText(QStringLiteral("/tmp/assetstudio-export-selected"));
    pump_events();
    QPushButton *selected_button = nullptr;
    for (auto *button : selected_mode.findChildren<QPushButton *>())
        if (button->text().startsWith(selected_prefix))
            selected_button = button;
    ASSERT_NE(selected_button, nullptr);
    EXPECT_TRUE(selected_button->isEnabled());
    selected_button->click();
    pump_events();
    EXPECT_EQ(selected_mode.result(), static_cast<int>(QDialog::Accepted));
    EXPECT_TRUE(selected_mode.selectedOnly());
}

TEST(SettingsDialogTest, EditsAndCancelsSettings) {
    gui::Localization language;
    load_english(language);
    gui::AppSettings initial;
    initial.theme = gui::Theme::Light;
    initial.language = "en_US";
    initial.memory_limit_bytes = size_t{256} << 20;

    gui::SettingsDialog dialog(language, initial, nullptr);
    dialog.show();
    pump_events();
    EXPECT_EQ(dialog.windowTitle(), QString::fromStdString(language.text("menu.settings")));

    const auto combos = dialog.findChildren<QComboBox *>();
    ASSERT_EQ(combos.size(), 2);
    QComboBox *theme = nullptr;
    QComboBox *language_box = nullptr;
    for (auto *combo : combos) {
        if (combo->findData(QStringLiteral("zh_TW")) >= 0)
            language_box = combo;
        else
            theme = combo;
    }
    ASSERT_NE(theme, nullptr);
    ASSERT_NE(language_box, nullptr);
    EXPECT_EQ(theme->currentIndex(), static_cast<int>(gui::Theme::Light));
    EXPECT_EQ(theme->itemText(0),
              QString::fromStdString(language.text("settings.theme.light")));
    EXPECT_EQ(language_box->currentData().toString(), QStringLiteral("en_US"));
    EXPECT_GE(language_box->findData(QStringLiteral("ja_JP")), 0);

    auto *memory = dialog.findChild<QSpinBox *>();
    ASSERT_NE(memory, nullptr);
    EXPECT_EQ(memory->minimum(), 1);
    EXPECT_EQ(memory->maximum(), std::numeric_limits<int>::max());
    EXPECT_EQ(memory->value(), 256);
    EXPECT_EQ(memory->suffix(), QStringLiteral(" MiB"));

    theme->setCurrentIndex(static_cast<int>(gui::Theme::Dark));
    language_box->setCurrentIndex(language_box->findData(QStringLiteral("ja_JP")));
    memory->setValue(128);
    auto *button_box = dialog.findChild<QDialogButtonBox *>();
    ASSERT_NE(button_box, nullptr);
    QPushButton *ok = button_box->button(QDialogButtonBox::Ok);
    ASSERT_NE(ok, nullptr);
    ok->click();
    pump_events();
    EXPECT_EQ(dialog.result(), static_cast<int>(QDialog::Accepted));
    gui::AppSettings expected = initial;
    expected.theme = gui::Theme::Dark;
    expected.language = "ja_JP";
    expected.memory_limit_bytes = size_t{128} << 20;
    EXPECT_EQ(dialog.settings(), expected);

    gui::SettingsDialog cancelled(language, initial, nullptr);
    auto *cancel_box = cancelled.findChild<QDialogButtonBox *>();
    ASSERT_NE(cancel_box, nullptr);
    QPushButton *cancel = cancel_box->button(QDialogButtonBox::Cancel);
    ASSERT_NE(cancel, nullptr);
    cancel->click();
    pump_events();
    EXPECT_EQ(cancelled.result(), static_cast<int>(QDialog::Rejected));
    EXPECT_EQ(cancelled.settings(), initial);
}

TEST(MainWindowTest, InstantiatesAndProcessesEventsOffscreen) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    gui::Localization language;
    load_english(language);
    const gui::AppSettings settings;
    const fs::path config = fs::path(temp.path().toStdString()) / "settings.json";

    gui::MainWindow window(settings, language, i18n_directory(), config);
    window.show();
    pump_events();

    EXPECT_EQ(window.windowTitle(), QString::fromStdString(language.text("app.title")));
    EXPECT_EQ(window.statusBar()->currentMessage(),
              QString::fromStdString(language.text("status.ready")));
    EXPECT_NE(window.findChild<QTableView *>(), nullptr);
    EXPECT_NE(window.findChild<QTreeView *>(), nullptr);
    EXPECT_GE(window.findChildren<QLineEdit *>().size(), qsizetype{3});
    EXPECT_NE(window.findChild<QComboBox *>(), nullptr);
    EXPECT_NE(window.findChild<QCheckBox *>(), nullptr);
    EXPECT_GE(window.findChildren<QDockWidget *>().size(), qsizetype{6});
    EXPECT_GE(window.menuBar()->actions().size(), 3);

    window.open(QStringList{});
    pump_events();
    window.close();
    pump_events();
}

TEST(PreviewWidgetTest, DisplaysPlaceholderImageAndMeshRenderer) {
    gui::PreviewWidget preview;
    preview.resize(320, 240);
    preview.show();
    pump_events();

    preview.display(texture::DecodedImage{}, QStringLiteral("No preview"));
    pump_events();
    ASSERT_EQ(preview.scene()->items().size(), qsizetype{1});
    auto *text_item = qgraphicsitem_cast<QGraphicsTextItem *>(preview.scene()->items().first());
    ASSERT_NE(text_item, nullptr);
    EXPECT_EQ(text_item->toPlainText(), QStringLiteral("No preview"));

    texture::DecodedImage image;
    image.width = 2;
    image.height = 2;
    image.rgba = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255};
    preview.display(image, QStringLiteral("ignored"));
    pump_events();
    ASSERT_EQ(preview.scene()->items().size(), qsizetype{1});
    auto *pixmap_item = qgraphicsitem_cast<QGraphicsPixmapItem *>(preview.scene()->items().first());
    ASSERT_NE(pixmap_item, nullptr);
    EXPECT_EQ(pixmap_item->pixmap().size(), QSize(2, 2));

    bool renderer_called = false;
    uint64_t rendered_id = 0;
    preview.setRenderer([&](uint64_t id, QGraphicsScene &scene) {
        renderer_called = true;
        rendered_id = id;
        scene.addRect(0, 0, 10, 10);
    });
    preview.display(image, QStringLiteral("mesh"), 77);
    pump_events();
    EXPECT_TRUE(renderer_called);
    EXPECT_EQ(rendered_id, uint64_t{77});
    ASSERT_EQ(preview.scene()->items().size(), qsizetype{1});
    EXPECT_NE(qgraphicsitem_cast<QGraphicsRectItem *>(preview.scene()->items().first()), nullptr);

    renderer_called = false;
    preview.display(image, QStringLiteral("texture"), 0);
    pump_events();
    EXPECT_FALSE(renderer_called);
    ASSERT_EQ(preview.scene()->items().size(), qsizetype{1});
    EXPECT_NE(qgraphicsitem_cast<QGraphicsPixmapItem *>(preview.scene()->items().first()), nullptr);
    preview.close();
    pump_events();
}

TEST(DumpViewerWidgetTest, ShowsJsonHexPagesAndRequestsPages) {
    gui::DumpViewerWidget dump;
    size_t requested = std::numeric_limits<size_t>::max();
    dump.requestPage = [&](size_t offset) { requested = offset; };
    dump.show();
    pump_events();

    gui::InspectorModel model;
    model.json = R"({"a":1})";
    model.hex = "00000000  01 02";
    dump.display(model, uint32_t{65536} * 2u + 10u);
    pump_events();
    EXPECT_EQ(requested, std::numeric_limits<size_t>::max());

    auto *page = dump.findChild<QSpinBox *>();
    ASSERT_NE(page, nullptr);
    EXPECT_EQ(page->minimum(), 1);
    EXPECT_EQ(page->maximum(), 3);
    EXPECT_EQ(page->value(), 1);
    EXPECT_EQ(page->suffix(), QStringLiteral(" / 3"));

    const auto editors = dump.findChildren<QPlainTextEdit *>();
    ASSERT_EQ(editors.size(), 2);
    QStringList texts;
    for (auto *editor : editors) {
        EXPECT_TRUE(editor->isReadOnly());
        texts << editor->toPlainText();
    }
    EXPECT_TRUE(texts.contains(QString::fromStdString(model.json)));
    EXPECT_TRUE(texts.contains(QString::fromStdString(model.hex)));

    page->setValue(2);
    pump_events();
    EXPECT_EQ(requested, size_t{65536});
    page->setValue(3);
    pump_events();
    EXPECT_EQ(requested, size_t{131072});

    dump.setHex("deadbeef");
    texts.clear();
    for (auto *editor : editors)
        texts << editor->toPlainText();
    EXPECT_TRUE(texts.contains(QStringLiteral("deadbeef")));

    dump.display(gui::InspectorModel{}, 0);
    pump_events();
    EXPECT_EQ(page->maximum(), 1);
    EXPECT_EQ(page->value(), 1);
    EXPECT_EQ(page->suffix(), QStringLiteral(" / 1"));
    EXPECT_EQ(requested, size_t{131072});
    dump.close();
    pump_events();
}

TEST(InspectorWidgetTest, DisplaysPropertiesDiagnosticsAndClears) {
    gui::InspectorWidget widget;
    widget.show();
    pump_events();
    EXPECT_EQ(widget.columnCount(), 2);

    gui::InspectorModel model;
    model.properties = {{"name", "Hero"}, {"size", "42"}};
    model.diagnostic = "warning: partial data";
    widget.display(model);
    pump_events();
    ASSERT_EQ(widget.topLevelItemCount(), 3);
    EXPECT_EQ(widget.topLevelItem(0)->text(0), QStringLiteral("name"));
    EXPECT_EQ(widget.topLevelItem(0)->text(1), QStringLiteral("Hero"));
    EXPECT_EQ(widget.topLevelItem(0)->toolTip(1), QStringLiteral("Hero"));
    EXPECT_EQ(widget.topLevelItem(1)->text(0), QStringLiteral("size"));
    EXPECT_EQ(widget.topLevelItem(1)->text(1), QStringLiteral("42"));
    EXPECT_EQ(widget.topLevelItem(2)->text(0), QStringLiteral("!"));
    EXPECT_EQ(widget.topLevelItem(2)->text(1), QStringLiteral("warning: partial data"));

    widget.display(gui::InspectorModel{});
    pump_events();
    EXPECT_EQ(widget.topLevelItemCount(), 0);
    widget.close();
    pump_events();
}

TEST(TypeTreeWidgetTest, DisplaysNestedTypeTreeNodes) {
    gui::TypeTreeWidget widget;
    widget.show();
    pump_events();
    EXPECT_EQ(widget.columnCount(), 2);

    unity::TypeTreeNode root;
    root.type = "GameObject";
    root.name = "Base";
    root.byte_size = -1;
    root.level = 0;
    unity::TypeTreeNode child;
    child.type = "string";
    child.name = "m_Name";
    child.byte_size = 12;
    child.level = 1;
    unity::TypeTreeNode grandchild;
    grandchild.type = "int";
    grandchild.name = "m_Size";
    grandchild.byte_size = 4;
    grandchild.level = 2;

    gui::InspectorModel model;
    model.tree = {{root, SIZE_MAX}, {child, 0}, {grandchild, 1}};
    widget.display(model);
    pump_events();
    ASSERT_EQ(widget.topLevelItemCount(), 1);
    auto *root_item = widget.topLevelItem(0);
    ASSERT_NE(root_item, nullptr);
    EXPECT_EQ(root_item->text(0), QStringLiteral("GameObject Base"));
    EXPECT_EQ(root_item->text(1), QStringLiteral("-1"));
    ASSERT_EQ(root_item->childCount(), 1);
    auto *child_item = root_item->child(0);
    ASSERT_NE(child_item, nullptr);
    EXPECT_EQ(child_item->text(0), QStringLiteral("string m_Name"));
    EXPECT_EQ(child_item->text(1), QStringLiteral("12"));
    ASSERT_EQ(child_item->childCount(), 1);
    auto *grandchild_item = child_item->child(0);
    ASSERT_NE(grandchild_item, nullptr);
    EXPECT_EQ(grandchild_item->text(0), QStringLiteral("int m_Size"));
    EXPECT_EQ(grandchild_item->text(1), QStringLiteral("4"));

    widget.display(gui::InspectorModel{});
    pump_events();
    EXPECT_EQ(widget.topLevelItemCount(), 0);
    widget.close();
    pump_events();
}

TEST(LogViewerWidgetTest, DisplaysLinesReadOnlyAndBounded) {
    gui::LogViewerWidget viewer;
    viewer.show();
    pump_events();
    EXPECT_TRUE(viewer.isReadOnly());
    EXPECT_EQ(viewer.maximumBlockCount(), 1000);

    viewer.display({"first line", "second line"});
    pump_events();
    EXPECT_EQ(viewer.toPlainText(), QStringLiteral("first line\nsecond line"));

    viewer.display({});
    pump_events();
    EXPECT_TRUE(viewer.toPlainText().isEmpty());
    viewer.close();
    pump_events();
}

TEST(TaskManagerWidgetTest, DisplaysJobHistoryAndCancelButton) {
    gui::Localization language;
    load_english(language);
    gui::GuiTaskManager manager(1, 16);
    gui::TaskManagerWidget widget(manager);
    widget.show();
    pump_events();

    auto first = manager.submit(
        "SuccessJob", [](const core::CancellationToken &, const gui::GuiTaskManager::Report &report) {
            report(0.42, "");
        });
    auto second = manager.submit(
        "FailJob", [](const core::CancellationToken &, const gui::GuiTaskManager::Report &) {
            throw std::runtime_error("kaput");
        });
    ASSERT_EQ(first, uint64_t{1});
    ASSERT_EQ(second, uint64_t{2});
    manager.wait();

    const auto history = manager.history();
    widget.display(history, language);
    pump_events();
    auto *tree = widget.findChild<QTreeWidget *>();
    ASSERT_NE(tree, nullptr);
    ASSERT_EQ(tree->topLevelItemCount(), 2);
    auto *success_item = tree->topLevelItem(0);
    auto *failed_item = tree->topLevelItem(1);
    ASSERT_NE(success_item, nullptr);
    ASSERT_NE(failed_item, nullptr);
    EXPECT_EQ(success_item->text(0), QStringLiteral("SuccessJob"));
    EXPECT_EQ(success_item->text(1), QStringLiteral("100%"));
    EXPECT_TRUE(success_item->text(2).contains(QString::fromUtf8("\xE2\x9C\x93")));
    EXPECT_EQ(failed_item->text(0), QStringLiteral("FailJob"));
    EXPECT_EQ(failed_item->text(1), QStringLiteral("0%"));
    EXPECT_TRUE(failed_item->text(2).contains(QStringLiteral("!")));
    EXPECT_TRUE(failed_item->text(2).contains(QStringLiteral("kaput")));
    EXPECT_EQ(failed_item->toolTip(2), failed_item->text(2));

    // Updating existing jobs does not duplicate rows.
    widget.display(manager.history(), language);
    pump_events();
    EXPECT_EQ(tree->topLevelItemCount(), 2);

    auto *cancel = widget.findChild<QPushButton *>();
    ASSERT_NE(cancel, nullptr);
    EXPECT_EQ(cancel->text(), QString::fromStdString(language.text("export.cancel")));
    cancel->click();
    pump_events();
    widget.close();
    pump_events();
}

int main(int argc, char **argv) {
    ::testing::InitGoogleTest(&argc, argv);
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
        qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("AssetStudioGuiTests"));
    return RUN_ALL_TESTS();
}
