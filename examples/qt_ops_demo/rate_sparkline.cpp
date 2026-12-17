#include "rate_sparkline.hpp"

#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QPaintEvent>
#include <algorithm>
#include <cmath>

RateSparklineWidget::RateSparklineWidget(QWidget* parent)
    : QWidget(parent) {
    setMinimumHeight(125);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
}

void RateSparklineWidget::clear() {
    samples_.clear();
    update();
}

void RateSparklineWidget::setUnit(pvu_unit_t unit) {
    if (unit_ != unit) {
        unit_ = unit;
        update();
    }
}

void RateSparklineWidget::setRateLimit(double limitPerSec) {
    rateLimit_ = (limitPerSec > 0.0 && std::isfinite(limitPerSec)) ? limitPerSec : 0.0;
    update();
}

void RateSparklineWidget::pushSample(double instRate, double avgRate, double limitPerSec) {
    double r1 = (instRate > 0.0 && std::isfinite(instRate)) ? instRate : 0.0;
    double r2 = (avgRate > 0.0 && std::isfinite(avgRate)) ? avgRate : 0.0;
    if (limitPerSec >= 0.0 && std::isfinite(limitPerSec)) {
        rateLimit_ = limitPerSec;
    }
    samples_.emplace_back(r1, r2);
    while (samples_.size() > kMaxSamples) {
        samples_.pop_front();
    }
    update();
}

void RateSparklineWidget::paintEvent(QPaintEvent* event) {
    Q_UNUSED(event);
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const QRectF bounds = rect().adjusted(1.0, 1.0, -1.0, -1.0);
    p.setPen(QPen(QColor("#dbe2ea"), 1.0));
    p.setBrush(QColor("#f8fafc"));
    p.drawRoundedRect(bounds, 8.0, 8.0);

    const QRectF plot = bounds.adjusted(12.0, 26.0, -12.0, -10.0);
    if (plot.width() <= 10.0 || plot.height() <= 10.0) {
        return;
    }

    double peak = rateLimit_;
    for (const auto& pt : samples_) {
        peak = std::max(peak, std::max(pt.first, pt.second));
    }
    if (peak <= 1.0) {
        peak = 1024.0 * 1024.0;
    } else {
        peak *= 1.15;
    }

    // Horizontal grid lines
    QPen gridPen(QColor("#e2e8f0"), 1.0, Qt::DotLine);
    p.setPen(gridPen);
    for (int i = 0; i <= 2; ++i) {
        double y = plot.top() + (plot.height() * i) / 2.0;
        p.drawLine(QPointF(plot.left(), y), QPointF(plot.right(), y));
    }

    auto yForRate = [&](double r) {
        double ratio = std::clamp(r / peak, 0.0, 1.0);
        return plot.bottom() - ratio * plot.height();
    };

    // Legend & peak label
    QFont legendFont = font();
    legendFont.setPointSize(std::max(8, legendFont.pointSize() - 1));
    p.setFont(legendFont);

    double lx = plot.left();
    const double ly = bounds.top() + 16.0;

    p.setPen(QColor("#2563eb"));
    p.drawText(QPointF(lx, ly), QStringLiteral("● 瞬时速率"));
    lx += 78.0;

    p.setPen(QColor("#059669"));
    p.drawText(QPointF(lx, ly), QStringLiteral("● 滑动均值"));
    lx += 78.0;

    if (rateLimit_ > 0.0) {
        char limBuf[48];
        pvu_format_rate(rateLimit_, unit_, limBuf, sizeof(limBuf));
        p.setPen(QColor("#dc2626"));
        p.drawText(QPointF(lx, ly), QStringLiteral("--- 限速 %1").arg(QString::fromUtf8(limBuf)));
    }

    char peakBuf[48];
    pvu_format_rate(peak, unit_, peakBuf, sizeof(peakBuf));
    p.setPen(QColor("#64748b"));
    p.drawText(QRectF(plot.left(), bounds.top() + 4.0, plot.width(), 16.0),
               Qt::AlignRight | Qt::AlignVCenter,
               QStringLiteral("Peak: %1").arg(QString::fromUtf8(peakBuf)));

    if (samples_.empty()) {
        p.setPen(QColor("#94a3b8"));
        p.drawText(plot, Qt::AlignCenter, QStringLiteral("等待速率采样..."));
        return;
    }

    const size_t n = samples_.size();
    auto xForIndex = [&](size_t idx) {
        if (kMaxSamples <= 1) {
            return plot.left();
        }
        // Right-aligned scrolling waveform
        size_t offset = kMaxSamples - n + idx;
        return plot.left() + (plot.width() * static_cast<double>(offset)) / static_cast<double>(kMaxSamples - 1);
    };

    QPainterPath instPath;
    QPainterPath avgPath;
    QPainterPath fillPath;

    for (size_t i = 0; i < n; ++i) {
        double x = xForIndex(i);
        double yInst = yForRate(samples_[i].first);
        double yAvg = yForRate(samples_[i].second);
        if (i == 0) {
            instPath.moveTo(x, yInst);
            avgPath.moveTo(x, yAvg);
            fillPath.moveTo(x, plot.bottom());
            fillPath.lineTo(x, yInst);
        } else {
            instPath.lineTo(x, yInst);
            avgPath.lineTo(x, yAvg);
            fillPath.lineTo(x, yInst);
        }
    }
    fillPath.lineTo(xForIndex(n - 1), plot.bottom());
    fillPath.closeSubpath();

    QLinearGradient grad(0.0, plot.top(), 0.0, plot.bottom());
    grad.setColorAt(0.0, QColor(37, 99, 235, 65));
    grad.setColorAt(1.0, QColor(37, 99, 235, 8));
    p.setPen(Qt::NoPen);
    p.setBrush(grad);
    p.drawPath(fillPath);

    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(QColor("#2563eb"), 1.6));
    p.drawPath(instPath);

    p.setPen(QPen(QColor("#059669"), 2.2));
    p.drawPath(avgPath);

    if (rateLimit_ > 0.0) {
        double yLim = yForRate(rateLimit_);
        QPen limPen(QColor("#dc2626"), 1.3, Qt::DashLine);
        p.setPen(limPen);
        p.drawLine(QPointF(plot.left(), yLim), QPointF(plot.right(), yLim));
    }
}
