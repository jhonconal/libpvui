#pragma once

#include <QWidget>
#include <deque>
#include <utility>

#include "pvu/pvu.h"

class RateSparklineWidget : public QWidget {
    Q_OBJECT
public:
    explicit RateSparklineWidget(QWidget* parent = nullptr);

    void clear();
    void setUnit(pvu_unit_t unit);
    void setRateLimit(double limitPerSec);
    void pushSample(double instRate, double avgRate, double limitPerSec);

    QSize minimumSizeHint() const override { return QSize(260, 120); }
    QSize sizeHint() const override { return QSize(480, 145); }

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    static constexpr size_t kMaxSamples = 80;
    std::deque<std::pair<double, double>> samples_;
    double rateLimit_{0.0};
    pvu_unit_t unit_{PVU_UNIT_BYTES};
};
