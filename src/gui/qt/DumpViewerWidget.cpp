#include "DumpViewerWidget.hpp"
#include <QFontDatabase>
#include <QPlainTextEdit>
#include <QSpinBox>
#include <QVBoxLayout>

namespace assetstudio::gui {
DumpViewerWidget::DumpViewerWidget(QWidget *parent) : QTabWidget(parent) {
    json_ = new QPlainTextEdit;
    hex_ = new QPlainTextEdit;
    for (auto editor : {json_, hex_}) {
        editor->setReadOnly(true);
        editor->setLineWrapMode(QPlainTextEdit::NoWrap);
        editor->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    }
    addTab(json_, "JSON");
    auto pane = new QWidget;
    auto layout = new QVBoxLayout(pane);
    page_ = new QSpinBox;
    layout->addWidget(page_);
    layout->addWidget(hex_);
    addTab(pane, "Hex");
    connect(page_, &QSpinBox::valueChanged, this, [this](int page) {
        if (requestPage)
            requestPage(size_t(page - 1) * 65536);
    });
}
void DumpViewerWidget::display(const InspectorModel &model, uint32_t size) {
    QSignalBlocker blocker(page_);
    page_->setRange(1, int(size ? (size - 1) / 65536 + 1 : 1));
    page_->setSuffix(" / " + QString::number(page_->maximum()));
    page_->setValue(1);
    json_->setPlainText(QString::fromStdString(model.json));
    setHex(model.hex);
}
void DumpViewerWidget::setHex(const std::string &text) { hex_->setPlainText(QString::fromStdString(text)); }
}
