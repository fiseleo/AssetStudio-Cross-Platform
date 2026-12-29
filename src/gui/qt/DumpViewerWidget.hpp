#pragma once
#include "gui/core/InspectorModel.hpp"
#include <QTabWidget>
class QPlainTextEdit;
class QSpinBox;

namespace assetstudio::gui {
class DumpViewerWidget final : public QTabWidget {
    QPlainTextEdit *json_, *hex_;
    QSpinBox *page_;
  public:
    explicit DumpViewerWidget(QWidget *parent = nullptr);
    void display(const InspectorModel &, uint32_t size);
    void setHex(const std::string &);
    std::function<void(size_t)> requestPage;
};
}
