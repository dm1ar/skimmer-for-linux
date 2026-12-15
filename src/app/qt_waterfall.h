/* Qt presentation of the shared waterfall history. GPL-3.0-or-later. */
#pragma once

#include <QImage>
#include <QWidget>
#include <functional>
#include <memory>
#include <vector>

#include "station.h"
#include "wf_compose.h"

class Waterfall final : public QWidget {
public:
    explicit Waterfall(QWidget *parent = nullptr);
    void push(const guint8 *row, guint bins, double center, double bin);
    void clear();
    void setVfo(double frequency);
    void setStations(std::vector<SkimStation> stations, double tuned,
                     std::function<bool(const SkimStation &)> worked);
    std::function<void(const QString &, double)> stationClicked;

protected:
    void paintEvent(QPaintEvent *) override;
    void wheelEvent(QWheelEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    bool event(QEvent *event) override;

private:
    SkimWfWindow window() const;
    int plotWidth() const;
    int stationAt(const QPointF &point) const;

    std::unique_ptr<SkimWfHistory, decltype(&skim_wf_history_free)> history_;
    std::unique_ptr<SkimWfDelay, decltype(&skim_wf_delay_free)> delay_;
    std::vector<SkimStation> stations_;
    std::vector<bool> worked_;
    std::vector<SkimWfLabel> labels_;
    QImage image_;
    double vfo_ = 0;
    double tuned_ = 0;
    double center_ = 0;
    double span_ = 0;
    double dragY_ = 0;
    double dragCenter_ = 0;
    QPointF pressed_;
    QString pressedCall_;
    double pressedHz_ = 0;
    double imageTop_ = 0;
    double imageBottom_ = 0;
    double imageFloor_ = 0;
    guint pendingRows_ = 0;
    int imagePalette_ = -1;
    bool dragging_ = false;
};
