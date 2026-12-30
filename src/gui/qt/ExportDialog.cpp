#include "ExportDialog.hpp"
#include "ComboBoxSizing.hpp"
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>

namespace assetstudio::gui {
ExportDialog::ExportDialog(const Localization &l, AppSettings s, size_t selectionCount, QWidget *parent)
    : QDialog(parent), settings_(s) {
    setWindowTitle(qtext(l, "menu.export"));
    auto form = new QFormLayout(this);
    auto path = new QHBoxLayout;
    directory_ = new QLineEdit;
    auto browse = new QPushButton("…");
    path->addWidget(directory_);
    path->addWidget(browse);
    form->addRow(qtext(l, "export.output_directory"), path);
    connect(browse, &QPushButton::clicked, this, [this] {
        auto dir = QFileDialog::getExistingDirectory(this, windowTitle(), directory_->text());
        if (!dir.isEmpty())
            directory_->setText(dir);
    });
    auto preset = new QComboBox;
    for (auto key : {"export.preset.fast", "export.preset.balanced", "export.preset.small"})
        preset->addItem(qtext(l, key));
    preset->setCurrentIndex(int(s.preset));
    fitComboBoxWidth(preset, 160, 280);
    form->addRow(qtext(l, "export.preset"), preset);
    auto formatBox = new QComboBox;
    formatBox->addItem(QStringLiteral("Auto"), QString{});
    formatBox->addItem(QStringLiteral("FBX (.fbx)"), QStringLiteral("fbx"));
    formatBox->addItem(QStringLiteral("GLB (.glb)"), QStringLiteral("glb"));
    formatBox->addItem(QStringLiteral("glTF (.gltf)"), QStringLiteral("gltf"));
    formatBox->addItem(QStringLiteral("OBJ (.obj)"), QStringLiteral("obj"));
    formatBox->addItem(QStringLiteral("PNG (.png)"), QStringLiteral("png"));
    formatBox->addItem(QStringLiteral("JSON (.json)"), QStringLiteral("json"));
    formatBox->addItem(QStringLiteral("Raw"), QStringLiteral("raw"));
    fitComboBoxWidth(formatBox, 160, 280);
    form->addRow(qtext(l, "export.format"), formatBox);
    auto spin = [&](const char *key, int min, int max, size_t initial) {
        auto field = new QSpinBox;
        field->setRange(min, max);
        field->setValue(int(std::min(initial, size_t(max))));
        form->addRow(qtext(l, key), field);
        return field;
    };
    auto threads = spin("export.threads", 0, 256, s.threads);
    threads->setSpecialValueText("Auto");
    auto io = spin("export.io_threads", 1, 256, s.io_threads);
    auto memory = spin("export.memory_limit", 1, int(std::min<size_t>(INT_MAX, SIZE_MAX >> 20)), s.memory_limit_bytes >> 20);
    memory->setSuffix(" MiB");
    auto skip = new QCheckBox(qtext(l, "export.skip_existing"));
    skip->setChecked(s.skip_existing);
    auto low = new QCheckBox(qtext(l, "export.low_priority"));
    low->setChecked(s.low_priority);
    form->addRow(skip);
    form->addRow(low);
    auto buttons = new QDialogButtonBox;
    auto selected = buttons->addButton(qtext(l, "export.export_selected") + QString(" (%1)").arg(selectionCount),
                                       QDialogButtonBox::ActionRole);
    auto all = buttons->addButton(qtext(l, "export.export_all"), QDialogButtonBox::ActionRole);
    buttons->addButton(qtext(l, "export.cancel"), QDialogButtonBox::RejectRole);
    form->addRow(buttons);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    auto validate = [=](const QString &value) {
        all->setEnabled(!value.trimmed().isEmpty());
        selected->setEnabled(selectionCount && all->isEnabled());
    };
    validate({});
    connect(directory_, &QLineEdit::textChanged, this, validate);
    auto finish = [=, this](bool selection) {
        selected_ = selection;
        settings_.preset = exporter::ExportPreset(preset->currentIndex());
        format_ = formatBox->currentData().toString().toStdString();
        settings_.threads = size_t(threads->value());
        settings_.io_threads = size_t(io->value());
        settings_.memory_limit_bytes = size_t(memory->value()) << 20;
        settings_.skip_existing = skip->isChecked();
        settings_.low_priority = low->isChecked();
        accept();
    };
    connect(selected, &QPushButton::clicked, this, [finish] { finish(true); });
    connect(all, &QPushButton::clicked, this, [finish] { finish(false); });
}
exporter::ExportOptions ExportDialog::options() const {
    auto opts = settings_.options(native_path(directory_->text()));
    opts.format = format_;
    return opts;
}
}
