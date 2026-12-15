/* Qt presentation of the shared waterfall history. GPL-3.0-or-later. */
#include "qt_waterfall.h"
#include "callsign.h"

#include <QHelpEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QToolTip>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace {
constexpr int scaleWidth = 75;
constexpr int callWidth = 125;
constexpr int labelPitch = 20;
}

Waterfall::Waterfall(QWidget *parent)
    : QWidget(parent),
      history_(skim_wf_history_new(SKIM_WF_HISTORY_ROWS), skim_wf_history_free),
      delay_(skim_wf_delay_new(std::clamp(qEnvironmentVariableIntValue("SKIM_WF_LAG_ROWS"),
                                       0, SKIM_WF_LABEL_LAG_MAX)), skim_wf_delay_free)
{
    setMinimumSize(320, 140);
    setAccessibleName(tr("Waterfall"));
}

void Waterfall::push(const guint8 *row, guint bins, double center, double bin)
{
    const double fullSpan = bins * bin;
    if (bins != skim_wf_history_bins(history_.get()) ||
        bin != skim_wf_history_bin_hz(history_.get())) {
        image_ = {};
        center_ = center;
        span_ = fullSpan;
    } else if (std::abs(center - center_) > (span_ + fullSpan) / 2) {
        center_ = center;
    }
    skim_wf_history_push(history_.get(), row, bins,
                         skim_wf_delay_push(delay_.get(), center, bin), bin);
    ++pendingRows_;
    update();
}

void Waterfall::clear()
{
    skim_wf_history_clear(history_.get());
    delay_.reset(skim_wf_delay_new(skim_wf_delay_lag(delay_.get())));
    image_ = {};
    pendingRows_ = 0;
    center_ = span_ = vfo_ = tuned_ = 0;
    update();
}

void Waterfall::setVfo(double frequency)
{
    vfo_ = frequency;
    update();
}

void Waterfall::setStations(std::vector<SkimStation> stations, double tuned,
                            std::function<bool(const SkimStation &)> worked)
{
    stations_ = std::move(stations);
    tuned_ = tuned;
    worked_.clear();
    for (const auto &station : stations_)
        worked_.push_back(worked(station));
    update();
}

SkimWfWindow Waterfall::window() const
{
    return {center_ + span_ / 2, center_ - span_ / 2, SKIM_WF_ROWS_PER_PX};
}

int Waterfall::plotWidth() const
{
    return std::max(1, width() - scaleWidth - callWidth);
}

void Waterfall::paintEvent(QPaintEvent *)
{
    QPainter painter(this);
    painter.fillRect(rect(), palette().base());
    const int plot = plotWidth();
    const auto visible = window();
    if (span_ <= 0 || !skim_wf_history_rows(history_.get())) {
        painter.fillRect(0, 0, plot, height(), QColor::fromRgb(skim_wf_palette_argb(0)));
        labels_.clear();
        return;
    }
    const bool resized = image_.size() != QSize(plot, height());
    if (resized)
        image_ = QImage(plot, height(), QImage::Format_RGB32);
    if (image_.isNull())
        return;
    const double floor = skim_wf_history_floor_db(history_.get());
    const int paletteIndex = skim_wf_get_palette();
    const bool full = resized || paletteIndex != imagePalette_ || std::abs(floor - imageFloor_) > 3 ||
                      visible.f_top_hz != imageTop_ || visible.f_bot_hz != imageBottom_;
    const int cols = full ? plot : std::min(pendingRows_ / visible.rows_per_px, guint(plot));
    if (cols) {
        if (!full) {
            for (int y = 0; y < height(); ++y) {
                auto *line = reinterpret_cast<guint32 *>(image_.scanLine(y));
                std::memmove(line, line + cols, (plot - cols) * sizeof(*line));
            }
        }
        skim_wf_compose(history_.get(), &visible, reinterpret_cast<guint32 *>(image_.bits()),
                        plot, height(), cols);
        pendingRows_ %= visible.rows_per_px;
        if (full) {
            imageTop_ = visible.f_top_hz;
            imageBottom_ = visible.f_bot_hz;
            imageFloor_ = floor;
            imagePalette_ = paletteIndex;
        }
    }
    painter.drawImage(0, 0, image_);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(palette().mid().color());
    painter.drawLine(plot, 0, plot, height());
    painter.drawLine(plot + scaleWidth, 0, plot + scaleWidth, height());

    const double rough = span_ * 36 / height();
    const double unit = std::pow(10, std::floor(std::log10(rough)));
    const double step = unit * (rough <= unit ? 1 : rough <= 2 * unit ? 2 : rough <= 5 * unit ? 5 : 10);
    for (double hz = std::ceil(visible.f_bot_hz / step) * step;
         hz <= visible.f_top_hz; hz += step) {
        const double y = skim_wf_y_of_hz(&visible, height(), hz);
        painter.setPen(palette().mid().color());
        painter.drawLine(QPointF(plot, y), QPointF(plot + 5, y));
        painter.setPen(palette().text().color());
        painter.drawText(QRectF(plot + 7, y - 10, scaleWidth - 9, 20),
                         Qt::AlignVCenter, QString::number(hz / 1000, 'f', step < 1000 ? 2 : 0));
    }
    if (vfo_ > 0) {
        const double y = skim_wf_y_of_hz(&visible, height(), vfo_);
        painter.setPen(QPen(QColor("#f4bd68"), 1, Qt::DashLine));
        painter.drawLine(QPointF(0, y), QPointF(plot + scaleWidth, y));
    }

    labels_.resize(stations_.size());
    for (size_t i = 0; i < stations_.size(); ++i) {
        const auto &s = stations_[i];
        labels_[i] = {skim_wf_y_of_hz(&visible, height(), s.freq_hz),
                      (s.freq_hz == tuned_ ? 10000 : 0) + (s.cq ? 1000 : 0) + int(s.snr_db), -1};
    }
    skim_wf_layout_labels(labels_.data(), labels_.size(), labelPitch, height());
    for (size_t i = 0; i < labels_.size(); ++i) {
        const auto &label = labels_[i];
        if (label.anchor_y < 0 || label.anchor_y >= height())
            continue;
        const auto &s = stations_[i];
        const QColor color = worked_[i] ? palette().mid().color() : QColor("#42ad72");
        const int x = plot + scaleWidth;
        painter.setPen(color);
        painter.setBrush(color);
        painter.drawEllipse(QPointF(x + 5, label.anchor_y), 2.5, 2.5);
        if (label.y < 0)
            continue;
        painter.drawLine(QPointF(x + 7, label.anchor_y), QPointF(x + 16, label.y));
        QFont name = font();
        name.setBold(s.freq_hz == tuned_);
        name.setUnderline(skim_callsign_dict_has(s.call));
        painter.setFont(name);
        painter.drawText(QRectF(x + 19, label.y - 10, callWidth - 21, 20),
                         Qt::AlignVCenter, (s.cq ? QStringLiteral("CQ ") : QString{}) +
                                          QString::fromLatin1(s.call));
    }
}

void Waterfall::wheelEvent(QWheelEvent *event)
{
    if (span_ <= 0 || !event->angleDelta().y()) {
        event->ignore();
        return;
    }
    const double steps = event->angleDelta().y() / 120.0;
    if (event->modifiers() & Qt::ControlModifier) {
        const auto visible = window();
        const double full = skim_wf_history_hi_hz(history_.get()) - skim_wf_history_lo_hz(history_.get());
        const double next = std::clamp(span_ * std::pow(0.8, steps), std::min(250., full), full);
        center_ = skim_wf_zoom_centre(&visible, height(), event->position().y(), next);
        span_ = next;
    } else {
        center_ += steps * span_ * 0.1;
    }
    update();
}

int Waterfall::stationAt(const QPointF &point) const
{
    if (point.x() < plotWidth() + scaleWidth || labels_.size() != stations_.size())
        return -1;
    return skim_wf_label_at(labels_.data(), labels_.size(), labelPitch, point.y());
}

void Waterfall::mousePressEvent(QMouseEvent *event)
{
    if (event->button() != Qt::LeftButton || span_ <= 0)
        return;
    const auto point = event->position();
    pressedCall_.clear();
    if (point.x() >= plotWidth() && point.x() < plotWidth() + scaleWidth) {
        dragging_ = true;
        dragY_ = point.y();
        dragCenter_ = center_;
        setCursor(Qt::ClosedHandCursor);
    } else if (const int index = stationAt(point); index >= 0) {
        const auto &station = stations_[index];
        pressed_ = point;
        pressedCall_ = QString::fromLatin1(station.call);
        pressedHz_ = station.freq_hz;
    }
}

void Waterfall::mouseMoveEvent(QMouseEvent *event)
{
    if (dragging_) {
        center_ = dragCenter_ + (event->position().y() - dragY_) * span_ / height();
        update();
    }
}

void Waterfall::mouseReleaseEvent(QMouseEvent *event)
{
    if (event->button() != Qt::LeftButton)
        return;
    if (dragging_) {
        dragging_ = false;
        unsetCursor();
    } else if (!pressedCall_.isEmpty() && stationClicked &&
               (event->position() - pressed_).manhattanLength() <= 5 &&
               event->position().x() >= plotWidth() + scaleWidth) {
        stationClicked(pressedCall_, pressedHz_);
    }
    pressedCall_.clear();
}

bool Waterfall::event(QEvent *event)
{
    if (event->type() == QEvent::ToolTip) {
        auto *help = static_cast<QHelpEvent *>(event);
        const int index = stationAt(help->pos());
        if (index >= 0) {
            const auto &s = stations_[index];
            char text[160];
            const gint64 now = qEnvironmentVariableIsSet("SKIM_IQ_FILE") ? s.last_heard : g_get_monotonic_time();
            skim_wf_tooltip_text(text, sizeof(text), s.call, s.freq_hz, s.mode, s.speed,
                                 s.snr_db, s.reports, s.last_heard, now);
            QToolTip::showText(help->globalPos(), QString::fromUtf8(text), this);
        } else {
            QToolTip::hideText();
        }
        return true;
    }
    return QWidget::event(event);
}
