#include "main_window.hpp"
#include "rate_sparkline.hpp"

#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QEventLoop>
#include <QFileDialog>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMetaObject>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <QSlider>
#include <QTabWidget>
#include <QTableWidget>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>

namespace {

QString stateDisplayName(pvu_state_t st) {
    switch (st) {
    case PVU_STATE_IDLE:      return QStringLiteral("IDLE");
    case PVU_STATE_RUNNING:   return QStringLiteral("RUNNING");
    case PVU_STATE_PAUSED:    return QStringLiteral("PAUSED");
    case PVU_STATE_COMPLETED: return QStringLiteral("COMPLETED");
    case PVU_STATE_CANCELLED: return QStringLiteral("CANCELLED");
    case PVU_STATE_FAILED:    return QStringLiteral("FAILED");
    default:                  return QStringLiteral("UNKNOWN");
    }
}

QString eventDisplayName(pvu_event_type_t ev) {
    switch (ev) {
    case PVU_EVENT_STARTED:      return QStringLiteral("PVU_EVENT_STARTED");
    case PVU_EVENT_PROGRESS:     return QStringLiteral("PVU_EVENT_PROGRESS");
    case PVU_EVENT_ITEM_ADDED:   return QStringLiteral("PVU_EVENT_ITEM_ADDED");
    case PVU_EVENT_ITEM_CLOSED:  return QStringLiteral("PVU_EVENT_ITEM_CLOSED");
    case PVU_EVENT_PAUSED:       return QStringLiteral("PVU_EVENT_PAUSED");
    case PVU_EVENT_RESUMED:      return QStringLiteral("PVU_EVENT_RESUMED");
    case PVU_EVENT_RATE_CHANGED: return QStringLiteral("PVU_EVENT_RATE_CHANGED");
    case PVU_EVENT_FINISHED:     return QStringLiteral("PVU_EVENT_FINISHED");
    case PVU_EVENT_ERROR:        return QStringLiteral("PVU_EVENT_ERROR");
    default:                     return QStringLiteral("PVU_EVENT_UNKNOWN");
    }
}

QString formatBytesQt(uint64_t bytes, pvu_unit_t unit) {
    char buf[64];
    pvu_format_bytes(static_cast<double>(bytes), unit, buf, sizeof(buf));
    return QString::fromUtf8(buf);
}

QString formatRateQt(double rate, pvu_unit_t unit) {
    char buf[64];
    pvu_format_rate(rate, unit, buf, sizeof(buf));
    return QString::fromUtf8(buf);
}

QString formatEtaQt(double etaSec, bool valid) {
    char buf[64];
    pvu_format_eta(etaSec, valid, buf, sizeof(buf));
    return QString::fromUtf8(buf);
}

QFrame* makeKpiCard(const QString& title, QLabel** outValLabel, QWidget* parent) {
    auto* card = new QFrame(parent);
    card->setObjectName(QStringLiteral("KpiCard"));
    auto* lay = new QVBoxLayout(card);
    lay->setContentsMargins(12, 8, 12, 8);
    lay->setSpacing(3);

    auto* titleLbl = new QLabel(title, card);
    titleLbl->setObjectName(QStringLiteral("KpiTitle"));
    auto* valLbl = new QLabel(QStringLiteral("--"), card);
    valLbl->setObjectName(QStringLiteral("KpiValue"));

    lay->addWidget(titleLbl);
    lay->addWidget(valLbl);
    *outValLabel = valLbl;
    return card;
}

} // namespace

MainWindow::MainWindow(QWidget* parent)
    : QMainWindow(parent) {
    setWindowTitle(QStringLiteral("libpvui Qt GUI Demo - cp / mv / tar / md5sum 进度可视化"));
    resize(980, 760);
    setupUi();
    applyStyleSheet();
    selectOperation(OperationType::Copy);
    updateModeWidgets();
    updateStatusBadge(PVU_STATE_IDLE);

    connect(&pullTimer_, &QTimer::timeout, this, &MainWindow::onPullTimerTick);
}

MainWindow::~MainWindow() {
    stopRunningTask();
}

void MainWindow::closeEvent(QCloseEvent* event) {
    stopRunningTask();
    QMainWindow::closeEvent(event);
}

void MainWindow::stopRunningTask() {
    pullTimer_.stop();
    if (session_) {
        try {
            session_->cancel();
        } catch (...) {
        }
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    session_.reset();
    taskRunning_ = false;
}

void MainWindow::setupUi() {
    auto* central = new QWidget(this);
    setCentralWidget(central);

    auto* root = new QVBoxLayout(central);
    root->setContentsMargins(16, 14, 16, 14);
    root->setSpacing(12);

    // 1. Header bar
    auto* headerLay = new QHBoxLayout();
    auto* titleCol = new QVBoxLayout();
    titleCol->setSpacing(2);
    auto* titleLbl = new QLabel(QStringLiteral("libpvui 通用进度引擎 & Qt GUI 接入演示"), central);
    titleLbl->setObjectName(QStringLiteral("AppTitle"));
    auto* subLbl = new QLabel(
        QStringLiteral("演示 pvu::Session / pvu::Item / pvu_transfer_run 与 Push/Pull 双模、动态限速、暂停扣除"),
        central);
    subLbl->setObjectName(QStringLiteral("AppSubtitle"));
    titleCol->addWidget(titleLbl);
    titleCol->addWidget(subLbl);

    statusBadge_ = new QLabel(QStringLiteral("IDLE"), central);
    statusBadge_->setObjectName(QStringLiteral("StatusBadge"));
    statusBadge_->setAlignment(Qt::AlignCenter);
    statusBadge_->setMinimumWidth(112);
    statusBadge_->setFixedHeight(28);

    headerLay->addLayout(titleCol, 1);
    headerLay->addWidget(statusBadge_);
    root->addLayout(headerLay);

    // 2. Operation & Source Config Card
    auto* cfgCard = new QFrame(central);
    cfgCard->setObjectName(QStringLiteral("SectionCard"));
    auto* cfgLay = new QVBoxLayout(cfgCard);
    cfgLay->setContentsMargins(14, 12, 14, 12);
    cfgLay->setSpacing(10);

    auto* opRow = new QHBoxLayout();
    opRow->setSpacing(8);
    opCopyBtn_ = new QPushButton(QStringLiteral("cp  文件复制"), cfgCard);
    opMoveBtn_ = new QPushButton(QStringLiteral("mv  移动文件"), cfgCard);
    opTarBtn_ = new QPushButton(QStringLiteral("tar  归档打包"), cfgCard);
    opMd5Btn_ = new QPushButton(QStringLiteral("md5sum  哈希校验"), cfgCard);
    for (auto* btn : {opCopyBtn_, opMoveBtn_, opTarBtn_, opMd5Btn_}) {
        btn->setCheckable(true);
        btn->setObjectName(QStringLiteral("OpButton"));
        btn->setCursor(Qt::PointingHandCursor);
        opRow->addWidget(btn);
    }
    opRow->addStretch(1);

    consumeModeCombo_ = new QComboBox(cfgCard);
    consumeModeCombo_->addItem(QStringLiteral("消费模式: Push 节流回调"), false);
    consumeModeCombo_->addItem(QStringLiteral("消费模式: Pull 定时器轮询"), true);
    opRow->addWidget(consumeModeCombo_);

    indeterminateCheck_ = new QCheckBox(QStringLiteral("模拟未知总量 (Indeterminate)"), cfgCard);
    opRow->addWidget(indeterminateCheck_);
    cfgLay->addLayout(opRow);

    opHintLabel_ = new QLabel(cfgCard);
    opHintLabel_->setObjectName(QStringLiteral("OpHint"));
    cfgLay->addWidget(opHintLabel_);

    auto* modeRow = new QHBoxLayout();
    simModeRadio_ = new QRadioButton(QStringLiteral("内置模拟数据"), cfgCard);
    realModeRadio_ = new QRadioButton(QStringLiteral("本地真实文件"), cfgCard);
    simModeRadio_->setChecked(true);
    modeRow->addWidget(simModeRadio_);
    modeRow->addWidget(realModeRadio_);
    modeRow->addSpacing(12);

    simOptionsBox_ = new QWidget(cfgCard);
    auto* simLay = new QHBoxLayout(simOptionsBox_);
    simLay->setContentsMargins(0, 0, 0, 0);
    simLay->setSpacing(8);
    simLay->addWidget(new QLabel(QStringLiteral("模拟总大小:"), simOptionsBox_));
    simSizeCombo_ = new QComboBox(simOptionsBox_);
    simSizeCombo_->addItem(QStringLiteral("16 MiB"), QVariant::fromValue<qulonglong>(16ULL * 1024ULL * 1024ULL));
    simSizeCombo_->addItem(QStringLiteral("64 MiB"), QVariant::fromValue<qulonglong>(64ULL * 1024ULL * 1024ULL));
    simSizeCombo_->addItem(QStringLiteral("128 MiB"), QVariant::fromValue<qulonglong>(128ULL * 1024ULL * 1024ULL));
    simSizeCombo_->setCurrentIndex(1);
    simLay->addWidget(simSizeCombo_);
    simLay->addWidget(new QLabel(QStringLiteral("子项文件数:"), simOptionsBox_));
    simCountCombo_ = new QComboBox(simOptionsBox_);
    simCountCombo_->addItem(QStringLiteral("1 个"), 1);
    simCountCombo_->addItem(QStringLiteral("3 个"), 3);
    simCountCombo_->addItem(QStringLiteral("5 个"), 5);
    simCountCombo_->setCurrentIndex(1);
    simLay->addWidget(simCountCombo_);
    simLay->addStretch(1);
    modeRow->addWidget(simOptionsBox_, 1);

    realOptionsBox_ = new QWidget(cfgCard);
    auto* realLay = new QHBoxLayout(realOptionsBox_);
    realLay->setContentsMargins(0, 0, 0, 0);
    realLay->setSpacing(6);
    srcPathEdit_ = new QLineEdit(realOptionsBox_);
    srcPathEdit_->setPlaceholderText(QStringLiteral("源文件 (多个路径用 ; 分隔)"));
    browseSrcBtn_ = new QPushButton(QStringLiteral("选择源..."), realOptionsBox_);
    dstPathEdit_ = new QLineEdit(realOptionsBox_);
    dstPathEdit_->setPlaceholderText(QStringLiteral("目标文件或目录"));
    browseDstBtn_ = new QPushButton(QStringLiteral("选择目标..."), realOptionsBox_);
    realLay->addWidget(srcPathEdit_, 2);
    realLay->addWidget(browseSrcBtn_);
    realLay->addWidget(dstPathEdit_, 2);
    realLay->addWidget(browseDstBtn_);
    modeRow->addWidget(realOptionsBox_, 1);

    cfgLay->addLayout(modeRow);
    root->addWidget(cfgCard);

    // 3. Progress, KPIs & Sparkline Card
    auto* visCard = new QFrame(central);
    visCard->setObjectName(QStringLiteral("SectionCard"));
    auto* visLay = new QVBoxLayout(visCard);
    visLay->setContentsMargins(14, 12, 14, 12);
    visLay->setSpacing(10);

    auto* progTop = new QHBoxLayout();
    progressCaptionLabel_ = new QLabel(QStringLiteral("就绪 — 点击“开始任务”运行演示"), visCard);
    progressCaptionLabel_->setObjectName(QStringLiteral("ProgressCaption"));
    progTop->addWidget(progressCaptionLabel_, 1);
    visLay->addLayout(progTop);

    mainProgressBar_ = new QProgressBar(visCard);
    mainProgressBar_->setObjectName(QStringLiteral("MainProgressBar"));
    mainProgressBar_->setRange(0, 1000);
    mainProgressBar_->setValue(0);
    mainProgressBar_->setTextVisible(true);
    mainProgressBar_->setFormat(QStringLiteral("%p%"));
    mainProgressBar_->setFixedHeight(24);
    visLay->addWidget(mainProgressBar_);

    auto* kpiGrid = new QGridLayout();
    kpiGrid->setSpacing(8);
    kpiGrid->addWidget(makeKpiCard(QStringLiteral("已传输 / 总量"), &kpiBytesVal_, visCard), 0, 0);
    kpiGrid->addWidget(makeKpiCard(QStringLiteral("瞬时速率 (rate)"), &kpiInstRateVal_, visCard), 0, 1);
    kpiGrid->addWidget(makeKpiCard(QStringLiteral("滑动平均 (avg_rate)"), &kpiAvgRateVal_, visCard), 0, 2);
    kpiGrid->addWidget(makeKpiCard(QStringLiteral("预计剩余 (ETA)"), &kpiEtaVal_, visCard), 1, 0);
    kpiGrid->addWidget(makeKpiCard(QStringLiteral("有效耗时 / 暂停"), &kpiElapsedVal_, visCard), 1, 1);
    kpiGrid->addWidget(makeKpiCard(QStringLiteral("Welford (min / max / stddev)"), &kpiStatsVal_, visCard), 1, 2);
    visLay->addLayout(kpiGrid);

    sparkline_ = new RateSparklineWidget(visCard);
    sparkline_->setRateLimit(lastRateLimitBps_);
    visLay->addWidget(sparkline_);

    // Control bar inside visCard
    auto* ctrlRow = new QHBoxLayout();
    ctrlRow->setSpacing(8);
    startBtn_ = new QPushButton(QStringLiteral("▶ 开始任务"), visCard);
    startBtn_->setObjectName(QStringLiteral("PrimaryButton"));
    pauseBtn_ = new QPushButton(QStringLiteral("⏸ 暂停"), visCard);
    cancelBtn_ = new QPushButton(QStringLiteral("⏹ 取消"), visCard);
    cancelBtn_->setObjectName(QStringLiteral("DangerButton"));
    pauseBtn_->setEnabled(false);
    cancelBtn_->setEnabled(false);

    ctrlRow->addWidget(startBtn_);
    ctrlRow->addWidget(pauseBtn_);
    ctrlRow->addWidget(cancelBtn_);
    ctrlRow->addSpacing(12);

    ctrlRow->addWidget(new QLabel(QStringLiteral("动态限速:"), visCard));
    rateSlider_ = new QSlider(Qt::Horizontal, visCard);
    rateSlider_->setRange(0, 100);
    rateSlider_->setValue(20);
    rateSlider_->setMinimumWidth(160);
    rateValueLabel_ = new QLabel(QStringLiteral("20 MiB/s"), visCard);
    rateValueLabel_->setObjectName(QStringLiteral("MonoLabel"));
    rateValueLabel_->setMinimumWidth(84);
    ctrlRow->addWidget(rateSlider_, 1);
    ctrlRow->addWidget(rateValueLabel_);

    ctrlRow->addSpacing(8);
    ctrlRow->addWidget(new QLabel(QStringLiteral("采样周期:"), visCard));
    intervalCombo_ = new QComboBox(visCard);
    intervalCombo_->addItem(QStringLiteral("20 ms"), 20);
    intervalCombo_->addItem(QStringLiteral("50 ms"), 50);
    intervalCombo_->addItem(QStringLiteral("100 ms"), 100);
    intervalCombo_->addItem(QStringLiteral("250 ms"), 250);
    intervalCombo_->setCurrentIndex(1);
    ctrlRow->addWidget(intervalCombo_);

    visLay->addLayout(ctrlRow);
    root->addWidget(visCard);

    // 4. Bottom Tabs: Item table & API/Event log
    auto* tabs = new QTabWidget(central);

    itemsTable_ = new QTableWidget(0, 6, tabs);
    itemsTable_->setHorizontalHeaderLabels({
        QStringLiteral("子项名称"),
        QStringLiteral("状态"),
        QStringLiteral("进度"),
        QStringLiteral("已处理 / 总量"),
        QStringLiteral("速率"),
        QStringLiteral("结果 / 备注")
    });
    itemsTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    itemsTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    itemsTable_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Fixed);
    itemsTable_->setColumnWidth(2, 140);
    itemsTable_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    itemsTable_->horizontalHeader()->setSectionResizeMode(4, QHeaderView::ResizeToContents);
    itemsTable_->horizontalHeader()->setSectionResizeMode(5, QHeaderView::Stretch);
    itemsTable_->verticalHeader()->setVisible(false);
    itemsTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    itemsTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    tabs->addTab(itemsTable_, QStringLiteral("子项明细 (pvu_item_snapshot_t)"));

    logView_ = new QPlainTextEdit(tabs);
    logView_->setReadOnly(true);
    logView_->setMaximumBlockCount(400);
    tabs->addTab(logView_, QStringLiteral("事件与 API 调用日志"));

    root->addWidget(tabs, 1);

    // Connections
    connect(opCopyBtn_, &QPushButton::clicked, this, [this]() { selectOperation(OperationType::Copy); });
    connect(opMoveBtn_, &QPushButton::clicked, this, [this]() { selectOperation(OperationType::Move); });
    connect(opTarBtn_,  &QPushButton::clicked, this, [this]() { selectOperation(OperationType::Tar); });
    connect(opMd5Btn_,  &QPushButton::clicked, this, [this]() { selectOperation(OperationType::Md5sum); });

    connect(simModeRadio_, &QRadioButton::toggled, this, &MainWindow::updateModeWidgets);
    connect(browseSrcBtn_, &QPushButton::clicked, this, &MainWindow::onBrowseSources);
    connect(browseDstBtn_, &QPushButton::clicked, this, &MainWindow::onBrowseTarget);

    connect(startBtn_, &QPushButton::clicked, this, &MainWindow::onStartClicked);
    connect(pauseBtn_, &QPushButton::clicked, this, &MainWindow::onPauseResumeClicked);
    connect(cancelBtn_, &QPushButton::clicked, this, &MainWindow::onCancelClicked);
    connect(rateSlider_, &QSlider::valueChanged, this, &MainWindow::onRateLimitChanged);
    connect(intervalCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &MainWindow::onIntervalChanged);
}

void MainWindow::applyStyleSheet() {
    setStyleSheet(QStringLiteral(
        "QMainWindow { background-color: #f1f5f9; }"
        "QLabel#AppTitle { font-size: 17px; font-weight: 700; color: #0f172a; }"
        "QLabel#AppSubtitle { font-size: 12px; color: #475569; }"
        "QLabel#OpHint { font-size: 12px; color: #1d4ed8; background: #eff6ff; padding: 6px 10px; border-radius: 6px; }"
        "QLabel#ProgressCaption { font-size: 13px; font-weight: 600; color: #1e293b; }"
        "QFrame#SectionCard { background: #ffffff; border: 1px solid #dbe2ea; border-radius: 10px; }"
        "QFrame#KpiCard { background: #f8fafc; border: 1px solid #e2e8f0; border-radius: 8px; }"
        "QLabel#KpiTitle { font-size: 11px; color: #64748b; }"
        "QLabel#KpiValue { font-size: 13px; font-weight: 700; color: #0f172a; font-family: monospace; }"
        "QLabel#MonoLabel { font-family: monospace; font-weight: 600; color: #0f172a; }"
        "QPushButton { background: #f8fafc; border: 1px solid #cbd5e1; border-radius: 6px; padding: 6px 14px; color: #0f172a; font-weight: 600; }"
        "QPushButton:hover:!disabled { background: #e2e8f0; }"
        "QPushButton:disabled { color: #94a3b8; background: #f1f5f9; border-color: #e2e8f0; }"
        "QPushButton#OpButton:checked { background: #2563eb; color: #ffffff; border-color: #1d4ed8; }"
        "QPushButton#PrimaryButton { background: #2563eb; color: #ffffff; border-color: #1d4ed8; }"
        "QPushButton#PrimaryButton:hover:!disabled { background: #1d4ed8; }"
        "QPushButton#DangerButton { background: #fee2e2; color: #b91c1c; border-color: #fca5a5; }"
        "QPushButton#DangerButton:hover:!disabled { background: #fecaca; }"
        "QProgressBar#MainProgressBar { border: 1px solid #cbd5e1; border-radius: 6px; background: #e2e8f0; text-align: center; font-weight: 700; color: #0f172a; }"
        "QProgressBar#MainProgressBar::chunk { background-color: #10b981; border-radius: 5px; }"
        "QPlainTextEdit { font-family: monospace; font-size: 12px; background: #0f172a; color: #e2e8f0; border-radius: 6px; padding: 6px; }"
        "QTableWidget { background: #ffffff; border: 1px solid #e2e8f0; border-radius: 6px; gridline-color: #f1f5f9; }"
    ));
}

void MainWindow::selectOperation(OperationType op) {
    currentOp_ = op;
    opCopyBtn_->setChecked(op == OperationType::Copy);
    opMoveBtn_->setChecked(op == OperationType::Move);
    opTarBtn_->setChecked(op == OperationType::Tar);
    opMd5Btn_->setChecked(op == OperationType::Md5sum);

    switch (op) {
    case OperationType::Copy:
        opHintLabel_->setText(QStringLiteral(
            "cp 演示：单文件直接接入内置 pvu_transfer_run()（零拷贝 / 令牌桶限速 / 唤醒取消），未知总量时切换 read_fn 演示 Indeterminate 动画。"));
        break;
    case OperationType::Move:
        opHintLabel_->setText(QStringLiteral(
            "mv 演示：每个文件创建独立 pvu::Item，展示阶段一拷贝 (advance/throttle) + 阶段二 item.set_label('[verify/unlink]') 动态改名与聚合进度。"));
        break;
    case OperationType::Tar:
        opHintLabel_->setText(QStringLiteral(
            "tar 演示：实时写入 POSIX ustar 归档文件，多个 pvu::Item 子项聚合为总进度条、滑动均值与 Welford 统计。"));
        break;
    case OperationType::Md5sum:
        opHintLabel_->setText(QStringLiteral(
            "md5sum 演示：分块读取并计算真实 32 位 MD5 摘要，演示非拷贝类计算任务接入 pvu_item_advance() 与反向暂停/限速。"));
        break;
    }
    updateModeWidgets();
}

void MainWindow::updateModeWidgets() {
    bool sim = simModeRadio_->isChecked();
    simOptionsBox_->setVisible(sim);
    realOptionsBox_->setVisible(!sim);
    simCountCombo_->setEnabled(currentOp_ != OperationType::Copy);
    dstPathEdit_->setEnabled(currentOp_ != OperationType::Md5sum);
    browseDstBtn_->setEnabled(currentOp_ != OperationType::Md5sum);
}

void MainWindow::appendLog(const QString& line) {
    QString ts = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss.zzz"));
    logView_->appendPlainText(QStringLiteral("[%1] %2").arg(ts, line));
}

void MainWindow::updateStatusBadge(pvu_state_t st) {
    QString bg = QStringLiteral("#e2e8f0");
    QString fg = QStringLiteral("#334155");
    switch (st) {
    case PVU_STATE_RUNNING:
        bg = QStringLiteral("#dbeafe"); fg = QStringLiteral("#1d4ed8"); break;
    case PVU_STATE_PAUSED:
        bg = QStringLiteral("#fef3c7"); fg = QStringLiteral("#b45309"); break;
    case PVU_STATE_COMPLETED:
        bg = QStringLiteral("#d1fae5"); fg = QStringLiteral("#047857"); break;
    case PVU_STATE_CANCELLED:
        bg = QStringLiteral("#ffedd5"); fg = QStringLiteral("#c2410c"); break;
    case PVU_STATE_FAILED:
        bg = QStringLiteral("#fee2e2"); fg = QStringLiteral("#b91c1c"); break;
    case PVU_STATE_IDLE:
    default:
        break;
    }
    statusBadge_->setText(stateDisplayName(st));
    statusBadge_->setStyleSheet(QStringLiteral(
        "background-color: %1; color: %2; border-radius: 14px; font-weight: 700; font-size: 12px;")
                                    .arg(bg, fg));
}

void MainWindow::onBrowseSources() {
    QStringList files = QFileDialog::getOpenFileNames(this, QStringLiteral("选择一个或多个源文件"));
    if (!files.isEmpty()) {
        srcPathEdit_->setText(files.join(QStringLiteral(";")));
    }
}

void MainWindow::onBrowseTarget() {
    QString path;
    if (currentOp_ == OperationType::Tar) {
        path = QFileDialog::getSaveFileName(this, QStringLiteral("保存 tar 归档"), QString(), QStringLiteral("TAR (*.tar);;All (*)"));
    } else if (currentOp_ == OperationType::Copy && !srcPathEdit_->text().contains(QLatin1Char(';'))) {
        path = QFileDialog::getSaveFileName(this, QStringLiteral("选择目标文件"));
    } else {
        path = QFileDialog::getExistingDirectory(this, QStringLiteral("选择目标目录"));
    }
    if (!path.isEmpty()) {
        dstPathEdit_->setText(path);
    }
}

void MainWindow::onRateLimitChanged(int mbPerSec) {
    lastRateLimitBps_ = static_cast<double>(mbPerSec) * 1024.0 * 1024.0;
    if (mbPerSec == 0) {
        rateValueLabel_->setText(QStringLiteral("不限速"));
    } else {
        rateValueLabel_->setText(QStringLiteral("%1 MiB/s").arg(mbPerSec));
    }
    sparkline_->setRateLimit(lastRateLimitBps_);
    if (session_ && taskRunning_) {
        try {
            session_->set_rate_limit(lastRateLimitBps_);
            appendLog(QStringLiteral("[Control] pvu_session_set_rate_limit(%1 MiB/s)").arg(mbPerSec));
        } catch (...) {
        }
    }
}

void MainWindow::onIntervalChanged(int index) {
    emitIntervalMs_ = static_cast<uint32_t>(intervalCombo_->itemData(index).toUInt());
    if (pullMode_ && pullTimer_.isActive()) {
        pullTimer_.setInterval(static_cast<int>(emitIntervalMs_));
    }
    if (session_ && taskRunning_) {
        try {
            session_->set_emit_interval_ms(emitIntervalMs_);
            appendLog(QStringLiteral("[Control] pvu_session_set_emit_interval_ms(%1 ms)").arg(emitIntervalMs_));
        } catch (...) {
        }
    }
}

void MainWindow::onStartClicked() {
    if (taskRunning_) {
        return;
    }
    stopRunningTask();

    TaskParams params;
    params.op = currentOp_;
    params.useSimulation = simModeRadio_->isChecked();
    params.simTotalBytes = simSizeCombo_->currentData().toULongLong();
    params.simFileCount = simCountCombo_->currentData().toInt();
    params.indeterminate = indeterminateCheck_->isChecked();
    if (!params.useSimulation) {
        const QString raw = srcPathEdit_->text().trimmed();
        if (!raw.isEmpty()) {
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
            params.sourcePaths = raw.split(QLatin1Char(';'), Qt::SkipEmptyParts);
#else
            params.sourcePaths = raw.split(QLatin1Char(';'), QString::SkipEmptyParts);
#endif
            for (QString& s : params.sourcePaths) {
                s = s.trimmed();
            }
        }
        params.targetPath = dstPathEdit_->text().trimmed();
    }

    pullMode_ = consumeModeCombo_->currentData().toBool();
    emitIntervalMs_ = static_cast<uint32_t>(intervalCombo_->currentData().toUInt());
    itemNotes_.clear();
    itemsTable_->setRowCount(0);
    sparkline_->clear();
    sparkline_->setRateLimit(lastRateLimitBps_);

    pvu_session_config_t scfg;
    pvu_session_config_init(&scfg);
    QByteArray sessName = QStringLiteral("QtDemo").toUtf8();
    scfg.session_name = sessName.constData();
    scfg.emit_interval_ms = emitIntervalMs_;
    scfg.initial_rate_limit = lastRateLimitBps_;
    scfg.avg_window_sec = 8u;

    session_ = std::make_shared<pvu::Session>(scfg);

    if (!pullMode_) {
        QPointer<MainWindow> self(this);
        session_->on_event([self](pvu_event_type_t type, uint64_t, const pvu_snapshot_t& rawSnap) {
            if (!self) {
                return;
            }
            auto snap = std::make_shared<pvu::Snapshot>(&rawSnap);
            QMetaObject::invokeMethod(
                self,
                [self, type, snap]() {
                    if (self) {
                        self->onPushEvent(type, snap);
                    }
                },
                Qt::QueuedConnection);
        });
        appendLog(QStringLiteral("[Init] 已注册 Push 事件回调 (emit_interval=%1 ms)").arg(emitIntervalMs_));
    } else {
        pullTimer_.start(static_cast<int>(emitIntervalMs_));
        appendLog(QStringLiteral("[Init] 已启动 Pull 定时器轮询 (period=%1 ms)").arg(emitIntervalMs_));
    }

    taskRunning_ = true;
    startBtn_->setEnabled(false);
    pauseBtn_->setEnabled(true);
    pauseBtn_->setText(QStringLiteral("⏸ 暂停"));
    cancelBtn_->setEnabled(true);
    opCopyBtn_->setEnabled(false);
    opMoveBtn_->setEnabled(false);
    opTarBtn_->setEnabled(false);
    opMd5Btn_->setEnabled(false);

    QPointer<MainWindow> self(this);
    auto sess = session_;
    worker_ = std::thread([self, sess, params]() {
        TaskResult result = executeTask(sess, params, [self](const QString& line) {
            if (!self) return;
            QMetaObject::invokeMethod(
                self,
                [self, line]() {
                    if (self) self->appendLog(line);
                },
                Qt::QueuedConnection);
        });

        if (self) {
            QMetaObject::invokeMethod(
                self,
                [self, result]() {
                    if (self) self->onWorkerFinished(result);
                },
                Qt::QueuedConnection);
        }
    });
}

void MainWindow::onPauseResumeClicked() {
    if (!session_ || !taskRunning_) {
        return;
    }
    try {
        if (session_->is_paused()) {
            session_->resume();
            pauseBtn_->setText(QStringLiteral("⏸ 暂停"));
            appendLog(QStringLiteral("[Control] pvu_session_resume()"));
        } else {
            session_->pause();
            pauseBtn_->setText(QStringLiteral("▶ 恢复"));
            appendLog(QStringLiteral("[Control] pvu_session_pause()"));
        }
    } catch (...) {
    }
}

void MainWindow::onCancelClicked() {
    if (!session_ || !taskRunning_) {
        return;
    }
    try {
        session_->cancel();
        cancelBtn_->setEnabled(false);
        appendLog(QStringLiteral("[Control] pvu_session_cancel()"));
    } catch (...) {
    }
}

void MainWindow::onPullTimerTick() {
    if (!session_ || !taskRunning_) {
        return;
    }
    try {
        pvu::Snapshot snap = session_->take_snapshot();
        if (snap) {
            applySnapshot(snap, true);
        }
    } catch (...) {
    }
}

void MainWindow::onPushEvent(pvu_event_type_t type, const std::shared_ptr<pvu::Snapshot>& snap) {
    if (!snap || !(*snap)) {
        return;
    }
    if (type != PVU_EVENT_PROGRESS) {
        appendLog(QStringLiteral("[Event] %1 (seq=%2, state=%3)")
                      .arg(eventDisplayName(type))
                      .arg((*snap)->sequence_no)
                      .arg(stateDisplayName((*snap)->session_state)));
    }
    bool pushChart = (type == PVU_EVENT_PROGRESS || type == PVU_EVENT_FINISHED);
    applySnapshot(*snap, pushChart);
}

void MainWindow::onWorkerFinished(const TaskResult& result) {
    pullTimer_.stop();
    if (worker_.joinable()) {
        worker_.join();
    }
    taskRunning_ = false;

    for (const auto& pair : result.itemNotes) {
        itemNotes_.insert(pair.first, pair.second);
    }

    if (session_) {
        try {
            pvu::Snapshot finalSnap = session_->take_snapshot();
            if (finalSnap) {
                applySnapshot(finalSnap, true);
            }
        } catch (...) {
        }
    }

    appendLog(QStringLiteral("[Result] %1").arg(result.summary));

    startBtn_->setEnabled(true);
    pauseBtn_->setEnabled(false);
    pauseBtn_->setText(QStringLiteral("⏸ 暂停"));
    cancelBtn_->setEnabled(false);
    opCopyBtn_->setEnabled(true);
    opMoveBtn_->setEnabled(true);
    opTarBtn_->setEnabled(true);
    opMd5Btn_->setEnabled(true);

    if (onTaskCompletedHook_) {
        auto cb = std::move(onTaskCompletedHook_);
        onTaskCompletedHook_ = nullptr;
        cb();
    }
}

void MainWindow::applySnapshot(const pvu::Snapshot& snap, bool pushSparkline) {
    const auto& agg = snap.aggregate();
    updateStatusBadge(snap->session_state);

    if (!agg.size_known) {
        mainProgressBar_->setRange(0, 0);
        progressCaptionLabel_->setText(
            QStringLiteral("正在处理 (%1) — 未知总量 Indeterminate 模式 | 已处理 %2")
                .arg(stateDisplayName(snap->session_state))
                .arg(formatBytesQt(agg.current, agg.unit)));
    } else {
        mainProgressBar_->setRange(0, 1000);
        int val = static_cast<int>(std::round(std::clamp(agg.percentage, 0.0, 100.0) * 10.0));
        mainProgressBar_->setValue(val);
        mainProgressBar_->setFormat(QStringLiteral("%1%").arg(agg.percentage, 0, 'f', 1));
        progressCaptionLabel_->setText(
            QStringLiteral("%1 — %2 / %3 (%4%)")
                .arg(stateDisplayName(snap->session_state))
                .arg(formatBytesQt(agg.current, agg.unit))
                .arg(formatBytesQt(agg.total, agg.unit))
                .arg(agg.percentage, 0, 'f', 1));
    }

    kpiBytesVal_->setText(agg.size_known
                              ? QStringLiteral("%1 / %2").arg(formatBytesQt(agg.current, agg.unit),
                                                              formatBytesQt(agg.total, agg.unit))
                              : QStringLiteral("%1 / ?").arg(formatBytesQt(agg.current, agg.unit)));
    kpiInstRateVal_->setText(formatRateQt(agg.rate, agg.unit));
    kpiAvgRateVal_->setText(formatRateQt(agg.avg_rate, agg.unit));
    kpiEtaVal_->setText(formatEtaQt(agg.eta_sec, agg.eta_valid));
    kpiElapsedVal_->setText(QStringLiteral("%1s / %2s")
                                .arg(agg.elapsed_sec, 0, 'f', 2)
                                .arg(agg.paused_sec, 0, 'f', 2));
    kpiStatsVal_->setText(QStringLiteral("%1 / %2 / %3")
                              .arg(formatRateQt(agg.rate_min, agg.unit),
                                   formatRateQt(agg.rate_max, agg.unit),
                                   formatRateQt(agg.rate_stddev, agg.unit)));

    if (pushSparkline) {
        sparkline_->setUnit(agg.unit);
        sparkline_->pushSample(agg.rate, agg.avg_rate, snap->rate_limit);
    }

    const auto items = snap.items();
    itemsTable_->setRowCount(static_cast<int>(items.size()));
    for (int row = 0; row < static_cast<int>(items.size()); ++row) {
        const auto& it = items[static_cast<size_t>(row)];
        QString label = QString::fromUtf8(it.label ? it.label : "");

        auto setCell = [&](int col, const QString& txt) {
            auto* cell = itemsTable_->item(row, col);
            if (!cell) {
                cell = new QTableWidgetItem();
                itemsTable_->setItem(row, col, cell);
            }
            cell->setText(txt);
        };

        setCell(0, label);
        setCell(1, stateDisplayName(it.state));

        auto* bar = qobject_cast<QProgressBar*>(itemsTable_->cellWidget(row, 2));
        if (!bar) {
            bar = new QProgressBar(itemsTable_);
            bar->setFixedHeight(16);
            bar->setTextVisible(true);
            itemsTable_->setCellWidget(row, 2, bar);
        }
        if (!it.size_known) {
            bar->setRange(0, 0);
        } else {
            bar->setRange(0, 1000);
            bar->setValue(static_cast<int>(std::round(std::clamp(it.percentage, 0.0, 100.0) * 10.0)));
            bar->setFormat(QStringLiteral("%1%").arg(it.percentage, 0, 'f', 1));
        }

        QString amountStr = it.size_known
                                ? QStringLiteral("%1 / %2").arg(formatBytesQt(it.current, it.unit),
                                                                formatBytesQt(it.total, it.unit))
                                : formatBytesQt(it.current, it.unit);
        setCell(3, amountStr);
        setCell(4, formatRateQt(it.avg_rate > 0.0 ? it.avg_rate : it.rate, it.unit));
        setCell(5, itemNotes_.value(label, it.resource_path ? QString::fromUtf8(it.resource_path) : QString()));
    }
}

bool MainWindow::runSelfTest() {
    show();
    simModeRadio_->setChecked(true);
    simSizeCombo_->setItemData(0, QVariant::fromValue<qulonglong>(4ULL * 1024ULL * 1024ULL));
    simSizeCombo_->setCurrentIndex(0);
    simCountCombo_->setCurrentIndex(1); // 3 files
    rateSlider_->setValue(0);           // Unlimited for fast self-test

    auto runAndWait = [&](OperationType op, bool usePull, bool indet, bool exercisePause) -> bool {
        selectOperation(op);
        consumeModeCombo_->setCurrentIndex(usePull ? 1 : 0);
        indeterminateCheck_->setChecked(indet);
        rateSlider_->setValue(exercisePause ? 4 : 0);

        QEventLoop loop;
        onTaskCompletedHook_ = [&]() { loop.quit(); };
        onStartClicked();

        if (exercisePause && session_) {
            QTimer::singleShot(40, this, [this]() {
                if (taskRunning_ && session_) {
                    onPauseResumeClicked();
                }
            });
            QTimer::singleShot(180, this, [this]() {
                if (taskRunning_ && session_ && session_->is_paused()) {
                    onPauseResumeClicked();
                    rateSlider_->setValue(0);
                }
            });
        }

        QTimer timeout;
        timeout.setSingleShot(true);
        bool timedOut = false;
        connect(&timeout, &QTimer::timeout, &loop, [&]() {
            timedOut = true;
            loop.quit();
        });
        timeout.start(10000);
        loop.exec();

        if (timedOut || !session_) {
            stopRunningTask();
            return false;
        }
        pvu::Snapshot snap = session_->take_snapshot();
        if (!snap || snap->session_state != PVU_STATE_COMPLETED) {
            return false;
        }
        if (!indet && snap.aggregate().percentage != 100.0) {
            return false;
        }
        if (indet && (snap.aggregate().size_known || snap.aggregate().percentage != -1.0)) {
            return false;
        }
        if (exercisePause && snap.aggregate().paused_sec < 0.05) {
            return false;
        }
        return true;
    };

    if (!runAndWait(OperationType::Copy, false, false, false)) return false;
    if (!runAndWait(OperationType::Move, true, false, false))  return false;
    if (!runAndWait(OperationType::Tar, false, true, true))    return false;
    if (!runAndWait(OperationType::Md5sum, false, false, false)) return false;

    // Exercise full widget painting (including sparkline & table)
    QPixmap rendered = grab();
    if (rendered.isNull()) {
        return false;
    }

    stopRunningTask();
    return true;
}
