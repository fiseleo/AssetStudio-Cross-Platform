#include "SettingsDialog.hpp"
#include "ComboBoxSizing.hpp"
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QSpinBox>

namespace assetstudio::gui {
SettingsDialog::SettingsDialog(const Localization &l, AppSettings s, QWidget *parent)
    : QDialog(parent), value_(s) {
    setWindowTitle(qtext(l, "menu.settings"));
    auto form = new QFormLayout(this);
    auto theme = new QComboBox;
    for (auto key : {"settings.theme.light", "settings.theme.dark", "settings.theme.system"})
        theme->addItem(qtext(l, key));
    theme->setCurrentIndex(int(s.theme));
    fitComboBoxWidth(theme, 160, 280);
    auto language = new QComboBox;
    language->addItem("English", "en_US");
    language->addItem(QStringLiteral("繁體中文"), "zh_TW");
    language->addItem(QStringLiteral("日本語"), "ja_JP");
    language->setCurrentIndex(std::max(0, language->findData(QString::fromStdString(s.language))));
    fitComboBoxWidth(language, 160, 280);
    auto memory = new QSpinBox;
    memory->setRange(1, int(std::min<size_t>(INT_MAX, SIZE_MAX >> 20)));
    memory->setValue(int(std::min<size_t>(INT_MAX, s.memory_limit_bytes >> 20)));
    memory->setSuffix(" MiB");
    form->addRow(qtext(l, "settings.theme"), theme);
    form->addRow(qtext(l, "settings.language"), language);
    form->addRow(qtext(l, "settings.default_memory_limit"), memory);
    auto buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    form->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, this, [=, this] {
        value_.theme = Theme(theme->currentIndex());
        value_.language = language->currentData().toString().toStdString();
        value_.memory_limit_bytes = size_t(memory->value()) << 20;
        accept();
    });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
}
}
