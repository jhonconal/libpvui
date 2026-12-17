#pragma once

#include <QMainWindow>
#include <QMap>
#include <QTimer>
#include <memory>
#include <thread>

#include "pvu/pvu.hpp"
#include "task_runner.hpp"

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QRadioButton;
class QSlider;
class QTableWidget;
class RateSparklineWidget;

class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow() override;

    bool runSelfTest();

protected:
    void closeEvent(QCloseEvent* event) override;

private slots:
    void onStartClicked();
    void onPauseResumeClicked();
    void onCancelClicked();
    void onRateLimitChanged(int mbPerSec);
    void onIntervalChanged(int index);
    void onPullTimerTick();
    void onBrowseSources();
    void onBrowseTarget();

private:
    void setupUi();
    void applyStyleSheet();
    void selectOperation(OperationType op);
    void updateModeWidgets();
    void appendLog(const QString& line);
    void updateStatusBadge(pvu_state_t st);
    void applySnapshot(const pvu::Snapshot& snap, bool pushSparkline);
    void onPushEvent(pvu_event_type_t type, const std::shared_ptr<pvu::Snapshot>& snap);
    void onWorkerFinished(const TaskResult& result);
    void stopRunningTask();

    OperationType currentOp_{OperationType::Copy};
    bool taskRunning_{false};
    bool pullMode_{false};
    double lastRateLimitBps_{20.0 * 1024.0 * 1024.0};
    uint32_t emitIntervalMs_{50};

    std::shared_ptr<pvu::Session> session_;
    std::thread worker_;
    QTimer pullTimer_;
    QMap<QString, QString> itemNotes_;

    // Top operation buttons
    QPushButton* opCopyBtn_{nullptr};
    QPushButton* opMoveBtn_{nullptr};
    QPushButton* opTarBtn_{nullptr};
    QPushButton* opMd5Btn_{nullptr};
    QLabel* opHintLabel_{nullptr};
    QLabel* statusBadge_{nullptr};

    // Config controls
    QRadioButton* simModeRadio_{nullptr};
    QRadioButton* realModeRadio_{nullptr};
    QWidget* simOptionsBox_{nullptr};
    QWidget* realOptionsBox_{nullptr};
    QComboBox* simSizeCombo_{nullptr};
    QComboBox* simCountCombo_{nullptr};
    QLineEdit* srcPathEdit_{nullptr};
    QLineEdit* dstPathEdit_{nullptr};
    QPushButton* browseSrcBtn_{nullptr};
    QPushButton* browseDstBtn_{nullptr};
    QCheckBox* indeterminateCheck_{nullptr};
    QComboBox* consumeModeCombo_{nullptr};

    // Progress & KPIs
    QProgressBar* mainProgressBar_{nullptr};
    QLabel* progressCaptionLabel_{nullptr};
    QLabel* kpiBytesVal_{nullptr};
    QLabel* kpiInstRateVal_{nullptr};
    QLabel* kpiAvgRateVal_{nullptr};
    QLabel* kpiEtaVal_{nullptr};
    QLabel* kpiElapsedVal_{nullptr};
    QLabel* kpiStatsVal_{nullptr};
    RateSparklineWidget* sparkline_{nullptr};

    // Controls
    QPushButton* startBtn_{nullptr};
    QPushButton* pauseBtn_{nullptr};
    QPushButton* cancelBtn_{nullptr};
    QSlider* rateSlider_{nullptr};
    QLabel* rateValueLabel_{nullptr};
    QComboBox* intervalCombo_{nullptr};

    // Bottom Tabs
    QTableWidget* itemsTable_{nullptr};
    QPlainTextEdit* logView_{nullptr};

    // Self-test helper hook
    std::function<void()> onTaskCompletedHook_;
};
