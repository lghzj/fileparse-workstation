#include "MainWindow.h"

#include "system/FileHasher.h"
#include "system/DiagnosticExporter.h"
#include "system/LogManager.h"
#include "system/SystemDiagnostics.h"
#include "local/LocalParseManager.h"

#include <QAction>
#include <algorithm>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHash>
#include <QHBoxLayout>
#include <QApplication>
#include <QCloseEvent>
#include <QFile>
#include <QLabel>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageBox>
#include <QMetaObject>
#include <QHeaderView>
#include <QScrollArea>
#include <QScreen>
#include <QSizePolicy>
#include <QStandardPaths>
#include <QStyle>
#include <QStatusBar>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>

namespace {

// Binding-level signature of one device config. It mirrors the fields that
// RuntimeConfig::toJsonArray serializes, so plugin binding, device binding,
// source path, parse parameters and enabled state all count as a change.
QString deviceBindingSignature(const DeviceConfig &device) {
    RuntimeConfig single;
    single.devices.append(device);
    const QJsonObject object = single.toJsonArray().first().toObject();
    return QString::fromUtf8(QJsonDocument(object).toJson(QJsonDocument::Compact));
}

}  // namespace

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent), uploadManager_(&apiClient_, &database_, this) {
    qRegisterMetaType<DeviceConfig>("DeviceConfig");
    qRegisterMetaType<UploadRequest>("UploadRequest");

    accessDeltaCapture_ = new AccessDeltaCapture();
    accessDeltaCapture_->moveToThread(&accessCaptureThread_);
    connect(&accessCaptureThread_, &QThread::finished, accessDeltaCapture_, &QObject::deleteLater);
    accessCaptureThread_.start();

    localParseManager_ = new LocalParseManager();
    localParseManager_->moveToThread(&localParseThread_);
    connect(&localParseThread_, &QThread::finished, localParseManager_, &QObject::deleteLater);
    connect(localParseManager_, &LocalParseManager::logMessage, this, &MainWindow::appendLog);
    connect(localParseManager_, &LocalParseManager::recordsChanged, this, &MainWindow::refreshUploadTable);
    localParseThread_.start();

    buildUi();
    setupTray();
    loadSettings();

    QString dbError;
    bool databaseReady = false;
    if (!database_.open(&dbError)) {
        appendLog("SQLite init failed: " + dbError);
    } else {
        databaseReady = true;
        const int recovered = database_.recoverInterruptedUploads(&dbError);
        if (recovered > 0) {
            appendLog(QString("recovered interrupted uploads: %1").arg(recovered));
        } else if (recovered < 0) {
            appendLog("recover uploads failed: " + dbError);
        }
        refreshUploadTable();
    }

    uploadManager_.setUploadsEnabled(!currentSettings().token.trimmed().isEmpty());
    if (databaseReady) {
        uploadManager_.startRetryTimer();
    }

    connect(saveButton_, &QPushButton::clicked, this, [this]() {
        if (!validateSettings(false)) {
            return;
        }
        configStore_.save(currentSettings());
        applySettingsToClients();
        appendLog("settings saved");
        appendLog("registering workstation after save...");
        saveButton_->setEnabled(false);
        registerButton_->setEnabled(false);
        apiClient_.registerWorkstation();
    });

    connect(registerButton_, &QPushButton::clicked, this, [this]() {
        if (!validateSettings(false)) {
            return;
        }
        configStore_.save(currentSettings());
        applySettingsToClients();
        appendLog("registering workstation...");
        registerButton_->setEnabled(false);
        apiClient_.registerWorkstation();
    });

    connect(pullConfigButton_, &QPushButton::clicked, this, [this]() {
        if (!validateSettings(false)) {
            return;
        }
        configStore_.save(currentSettings());
        applySettingsToClients();
        if (currentSettings().token.trimmed().isEmpty()) {
            loadSettings();
            refreshUploadTable();
            appendLog("配置已重新载入");
            QMessageBox::information(this, "重新载入", "本地配置已重新载入。");
            return;
        }
        appendLog("pulling config...");
        pullConfigButton_->setEnabled(false);
        apiClient_.pullConfig();
    });

    connect(connectWsButton_, &QPushButton::clicked, this, [this]() {
        if (!validateSettings(true)) {
            return;
        }
        configStore_.save(currentSettings());
        applySettingsToClients();
        webSocketClient_.start();
    });

    connect(startWatchButton_, &QPushButton::clicked, this, &MainWindow::toggleWorkstation);

    connect(uploadButton_, &QPushButton::clicked, this, [this]() {
        if (!validateSettings(true)) {
            return;
        }
        configStore_.save(currentSettings());
        applySettingsToClients();
        chooseAndUploadFile();
    });

    connect(refreshUploadsButton_, &QPushButton::clicked, this, &MainWindow::refreshUploadTable);
    connect(retrySelectedButton_, &QPushButton::clicked, this, &MainWindow::retrySelectedUpload);
    connect(clearFailedButton_, &QPushButton::clicked, this, &MainWindow::clearFailedUploads);
    connect(resetLocalStorageButton_, &QPushButton::clicked, this, &MainWindow::resetLocalStorage);
    connect(exportDiagnosticsButton_, &QPushButton::clicked, this, &MainWindow::exportDiagnostics);

    connect(&apiClient_, &ApiClient::registerSucceeded, this, [this](const QJsonObject &payload) {
        registerButton_->setEnabled(true);
        saveButton_->setEnabled(true);
        const bool hadToken = !currentSettings().token.trimmed().isEmpty();
        bool receivedToken = false;
        if (payload.contains("workstationToken")) {
            tokenEdit_->setText(payload.value("workstationToken").toString());
            configStore_.save(currentSettings());
            applySettingsToClients();
            receivedToken = !tokenEdit_->text().trimmed().isEmpty();
        }
        appendLog("register ok: " + QString::fromUtf8(QJsonDocument(sanitizedPayload(payload)).toJson(QJsonDocument::Compact)));
        if (startPendingAfterRegister_) {
            startPendingAfterRegister_ = false;
            if (currentSettings().token.trimmed().isEmpty()) {
                startWatchButton_->setEnabled(true);
                QMessageBox::warning(
                    this,
                    "需要重置 Token",
                    "平台已有该 MAC 的工作站记录，但本地没有可用 Token。请在平台重置该工作站 Token 后重新注册。"
                );
                return;
            }
            appendLog("pulling config before start...");
            startPendingAfterConfig_ = true;
            pullConfigButton_->setEnabled(false);
            apiClient_.pullConfig();
            return;
        }
        if (receivedToken) {
            QMessageBox::information(this, "注册成功", "工作站已注册，Token 已保存。请点击“重新载入”同步监听配置。");
        } else if (hadToken) {
            QMessageBox::information(this, "注册成功", "工作站已存在，已沿用本地保存的 Token。请点击“重新载入”同步监听配置。");
        } else {
            QMessageBox::warning(
                this,
                "注册已更新",
                "平台已有该 MAC 的工作站记录，本次注册不会重新返回明文 Token。已尝试从旧版配置导入 Token；如果仍无法启动，请在平台重置该工作站 Token 后重新注册。"
            );
        }
    });

    connect(&apiClient_, &ApiClient::configPulled, this, [this](const QJsonObject &payload) {
        pullConfigButton_->setEnabled(true);
        applyConfigPayload(payload);
        appendLog("config pulled");
        if (startPendingAfterConfig_) {
            startPendingAfterConfig_ = false;
            startWatchButton_->setEnabled(true);
            webSocketClient_.start();
            watchManager_.setRuntimeConfig(runtimeConfig_);
            startLocalParseManager();
            watchManager_.start();
            workstationRunning_ = true;
            appendLog("工作站已启动");
            updateStatusCards();
            return;
        }
        QMessageBox::information(this, "配置已更新", QString("平台配置已同步，当前监听路径数：%1。").arg(runtimeConfig_.devices.size()));
    });

    connect(&apiClient_, &ApiClient::requestFailed, this, [this](const QString &operation, const QString &message) {
        if (operation == "register") {
            registerButton_->setEnabled(true);
            saveButton_->setEnabled(true);
            startPendingAfterRegister_ = false;
        }
        if (operation == "pullConfig") {
            pullConfigButton_->setEnabled(true);
            startPendingAfterConfig_ = false;
        }
        startWatchButton_->setEnabled(true);
        appendLog(operation + " failed: " + message);
        const QString title = operation == "register" ? "注册失败" : (operation == "pullConfig" ? "配置同步失败" : "请求失败");
        QMessageBox::warning(this, title, message);
    });

    connect(&uploadManager_, &UploadManager::logMessage, this, &MainWindow::appendLog);
    connect(&uploadManager_, &UploadManager::recordsChanged, this, &MainWindow::refreshUploadTable);
    connect(&uploadManager_, &UploadManager::taskResultReady, this, &MainWindow::showTaskResultNotice);
    connect(accessDeltaCapture_, &AccessDeltaCapture::logMessage, this, &MainWindow::appendLog);
    connect(&watchManager_, &WatchManager::accessConversionStarted, this, [this](const UploadRequest &request) {
        QString dbError;
        if (!database_.recordAccessConverting(request, &dbError)) {
            appendLog("record access converting failed: " + dbError);
            refreshUploadTable();
            return;
        }
        appendLog("access converting: " + request.fileName);
        refreshUploadTable();
    });
    connect(accessDeltaCapture_, &AccessDeltaCapture::conversionFailed, this, [this](const UploadRequest &request, const QString &message) {
        QString dbError;
        if (!database_.markConversionFailed(request, message, &dbError)) {
            appendLog("record access conversion failed status failed: " + dbError);
        }
        refreshUploadTable();
    });
    connect(accessDeltaCapture_, &AccessDeltaCapture::conversionSkipped, this, [this](const UploadRequest &request, const QString &message) {
        QString dbError;
        if (!database_.recordUpload(request, "no_new_rows", &dbError)) {
            appendLog("record access no new rows failed: " + dbError);
        }
        appendLog(message + ": " + request.fileName);
        refreshUploadTable();
    });
    connect(accessDeltaCapture_, &AccessDeltaCapture::uploadReady, this, [this](const UploadRequest &request) {
        uploadRequest(request);
    });

    connect(&webSocketClient_, &WebSocketClient::logMessage, this, &MainWindow::appendLog);
    connect(&webSocketClient_, &WebSocketClient::connectionStateChanged, this, [this](const QString &state) {
        connectWsButton_->setText(state == "connected" ? "通道已连接" : "连接通道");
        if (runtimeHintLabel_ != nullptr) {
            setStatusValue(runtimeHintLabel_, state == "connected" ? "平台在线" : "平台离线", state == "connected" ? "#2563eb" : "#64748b");
        }
        statusBar()->showMessage("WebSocket: " + state, 5000);
        updateStatusCards();
    });
    connect(&webSocketClient_, &WebSocketClient::configReceived, this, [this](const QJsonObject &payload) {
        applyConfigPayload(payload);
        appendLog("config received from websocket");
    });
    connect(&webSocketClient_, &WebSocketClient::taskResultReceived, this, [this](const QJsonObject &payload) {
        const QString dataNo = payload.value("dataNo").toString().trimmed();
        const QString remoteStatus = payload.value("status").toString().trimmed().toLower();
        const bool terminalResult = !dataNo.isEmpty() && (remoteStatus == "success" || remoteStatus == "failed");

        bool shouldShowNotice = false;
        if (terminalResult) {
            StoredUpload existingUpload;
            QString lookupError;
            if (database_.uploadByDataNo(dataNo, &existingUpload, &lookupError)) {
                const QString existingStatus = existingUpload.status.trimmed().toLower();
                shouldShowNotice = existingStatus != "parse_success" && existingStatus != "parse_failed";
            }
        }

        QString errorMessage;
        if (!database_.markTaskResult(payload, &errorMessage)) {
            appendLog("mark task result failed: " + errorMessage);
        }
        if (shouldShowNotice) {
            appendLog("task result: " + QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Compact)));
            showTaskResultNotice(payload);
        }
        refreshUploadTable();
    });
    connect(&webSocketClient_, &WebSocketClient::doctorRunRequested, this, [this](const QString &messageId, const QString &requestId, bool checkNetwork) {
        appendLog(QString("doctor.run received requestId=%1 checkNetwork=%2").arg(requestId, checkNetwork ? "true" : "false"));
        const QJsonObject result = runDiagnostics(checkNetwork, false);
        webSocketClient_.sendDoctorResult(messageId, requestId, result);
    });
    connect(&watchManager_, &WatchManager::logMessage, this, &MainWindow::appendLog);
    connect(&watchManager_, &WatchManager::fileReady, this, [this](const UploadRequest &request) {
        uploadRequest(request);
    });
    connect(&watchManager_, &WatchManager::accessFileReady, this, [this](const DeviceConfig &device, const QString &path) {
        if (device.localParseMode) {
            enqueueLocalFile(device, path);
            return;
        }
        QMetaObject::invokeMethod(accessDeltaCapture_, "captureFile", Qt::QueuedConnection,
                                  Q_ARG(DeviceConfig, device), Q_ARG(QString, path));
    });
    updateStatusCards();
    refreshDeviceTable();
}

MainWindow::~MainWindow() {
    if (localParseManager_ != nullptr && localParseThread_.isRunning()) {
        QMetaObject::invokeMethod(localParseManager_, "shutdown", Qt::BlockingQueuedConnection);
    }
    localParseThread_.quit();
    if (!localParseThread_.wait(5000)) {
        localParseThread_.terminate();
        localParseThread_.wait(2000);
    }
    accessCaptureThread_.quit();
    accessCaptureThread_.wait(5000);
}

void MainWindow::buildUi() {
    setWindowTitle("NetStar 解析工作站");
    resize(1360, 820);
    applyLegacyStyle();

    auto *root = new QWidget(this);
    auto *rootLayout = new QVBoxLayout(root);
    rootLayout->setContentsMargins(0, 0, 0, 0);
    rootLayout->setSpacing(0);

    auto *navBar = new QWidget(root);
    navBar->setObjectName("navBar");
    auto *navLayout = new QHBoxLayout(navBar);
    navLayout->setContentsMargins(22, 12, 22, 12);
    navLayout->setSpacing(8);
    navLayout->addWidget(buildNavButton("首页", 0));
    navLayout->addWidget(buildNavButton("注册", 1));
    navLayout->addWidget(buildNavButton("日志", 2));
    navLayout->addWidget(buildNavButton("网络诊断", 3));
    navLayout->addStretch(1);

    auto *statusCluster = new QWidget(navBar);
    statusCluster->setObjectName("topStatusBar");
    auto *statusLayout = new QHBoxLayout(statusCluster);
    statusLayout->setContentsMargins(0, 0, 0, 0);
    statusLayout->setSpacing(24);

    auto addStatusItem = [statusCluster, statusLayout](QLabel **valueTarget) {
        auto *value = new QLabel("-", statusCluster);
        value->setObjectName("statusValue");
        statusLayout->addWidget(value, 0, Qt::AlignVCenter);
        *valueTarget = value;
    };

    addStatusItem(&runtimeValueLabel_);
    auto *channelValueLabel = new QLabel("平台离线", statusCluster);
    channelValueLabel->setObjectName("statusValue");
    runtimeHintLabel_ = channelValueLabel;
    statusLayout->addWidget(channelValueLabel, 0, Qt::AlignVCenter);
    addStatusItem(&deviceValueLabel_);
    addStatusItem(&failedValueLabel_);
    navLayout->addWidget(statusCluster, 0, Qt::AlignVCenter);
    navLayout->addStretch(1);

    primaryActionButton_ = new QPushButton("启动工作站", navBar);
    primaryActionButton_->setObjectName("primaryButton");
    primaryActionButton_->setMinimumWidth(132);
    connect(primaryActionButton_, &QPushButton::clicked, this, &MainWindow::toggleWorkstation);
    navLayout->addWidget(primaryActionButton_, 0, Qt::AlignRight | Qt::AlignVCenter);

    pages_ = new QStackedWidget(root);
    pages_->addWidget(buildStatusTab());
    pages_->addWidget(buildConnectionTab());
    pages_->addWidget(buildLogsTab());
    pages_->addWidget(buildDiagnosticsTab());

    rootLayout->addWidget(navBar);
    rootLayout->addWidget(pages_, 1);
    setCentralWidget(root);
    setCurrentPage(0);
}

void MainWindow::applyLegacyStyle() {
    setStyleSheet(R"(
        QMainWindow, QWidget {
            background: #f7f9fb;
            color: #1f2d3d;
            font-size: 13px;
            font-family: "PingFang SC", "Hiragino Sans GB", "Microsoft YaHei", "Arial";
        }
        QTabWidget {
            background: #f7f9fb;
        }
        QTabWidget::pane {
            border: 0;
            background: #f7f9fb;
        }
        QTabBar::tab {
            min-width: 104px;
            min-height: 42px;
            padding: 8px 18px;
            margin: 0;
            border: 1px solid transparent;
            border-radius: 0;
            background: #172536;
            color: #aebdca;
            font-weight: 700;
        }
        QTabBar::tab:selected {
            background: #0f766e;
            color: #ffffff;
            border-color: #0f766e;
        }
        QTabBar::tab:hover:!selected {
            background: #213247;
            color: #ffffff;
        }
        QWidget#navBar {
            background: #ffffff;
            border-bottom: 1px solid #e5ebf0;
        }
        QWidget#topStatusBar {
            background: #ffffff;
        }
        QLabel#statusValue {
            color: #102033;
            font-size: 13px;
            font-weight: 800;
        }
        QPushButton#navButton {
            min-height: 32px;
            padding: 0 17px;
            border: 1px solid transparent;
            border-radius: 8px;
            background: #f1f5f9;
            color: #475569;
            text-align: center;
            font-weight: 800;
        }
        QPushButton#navButton:hover {
            background: #e8eef5;
            color: #102033;
        }
        QPushButton#navButton[active="true"] {
            background: #0f766e;
            color: #ffffff;
            border-color: #0f766e;
        }
        QGroupBox {
            border: 0;
            border-radius: 0;
            margin-top: 18px;
            padding: 0;
            background: transparent;
            font-weight: 700;
            color: #18324a;
        }
        QGroupBox[panelRole="settings"] {
            border: 1px solid #e1e8ef;
            border-radius: 10px;
            background: #ffffff;
            padding: 16px 16px 14px;
        }
        QGroupBox::title {
            subcontrol-origin: margin;
            left: 0;
            padding: 0 0 4px 0;
            color: #102033;
            font-size: 14px;
            font-weight: 800;
        }
        QLabel#sectionTitle {
            color: #102033;
            font-size: 14px;
            font-weight: 800;
        }
        QWidget#heroPanel {
            border: 1px solid #dde5ec;
            border-radius: 10px;
            background: #ffffff;
        }
        QWidget#statusStrip {
            border: 0;
            background: transparent;
        }
        QWidget#summaryCard {
            border: 1px solid #e1e8ef;
            border-left: 3px solid #94a3b8;
            border-radius: 8px;
            background: #ffffff;
        }
        QWidget#actionBar {
            background: transparent;
        }
        QWidget#formShell {
            background: transparent;
        }
        QWidget#summaryCard[tone="running"], QWidget#summaryCard[tone="ready"] {
            border-left-color: #0f766e;
            background: #ffffff;
        }
        QWidget#summaryCard[tone="alert"] {
            border-left-color: #dc2626;
            background: #ffffff;
        }
        QLabel { background: transparent; }
        QLabel#heroTitle {
            color: #102033;
            font-size: 18px;
            font-weight: 800;
        }
        QLabel#heroMeta {
            color: #64748b;
            font-size: 11px;
        }
        QLabel#summaryTitle {
            color: #64748b;
            font-size: 11px;
            font-weight: 700;
        }
        QLabel#summaryValue {
            color: #11324d;
            font-size: 19px;
            font-weight: 800;
        }
        QLabel#summaryHint {
            color: #92a0ae;
            font-size: 11px;
        }
        QLabel#fieldValue {
            min-height: 32px;
            background: #f8fafc;
            color: #334155;
            border: 1px solid #d7e0e8;
            border-radius: 8px;
            padding: 6px 12px;
        }
        QPushButton {
            min-height: 30px;
            padding: 2px 12px;
            border: 1px solid #cfd9e3;
            border-radius: 7px;
            background: #ffffff;
            color: #18324a;
            font-weight: 700;
        }
        QPushButton:hover {
            background: #f4f8fa;
            border-color: #87a1b7;
        }
        QPushButton#primaryButton {
            background: #0f766e;
            color: #ffffff;
            border-color: #0f766e;
        }
        QPushButton#primaryButton:hover {
            background: #0d9488;
            border-color: #0d9488;
        }
        QLineEdit, QPlainTextEdit, QSpinBox {
            border: 1px solid #d7e0e8;
            border-radius: 8px;
            background: #ffffff;
            color: #24384d;
            selection-background-color: #c8e7e3;
        }
        QLineEdit, QSpinBox {
            min-height: 34px;
            padding: 0 12px;
        }
        QLineEdit:focus, QSpinBox:focus, QPlainTextEdit:focus {
            border-color: #7ba7b8;
        }
        QPlainTextEdit { padding: 8px 10px; }
        QLineEdit:read-only, QPlainTextEdit:read-only {
            background: #f8fafc;
            color: #475569;
        }
        QTableWidget {
            border: 1px solid #e1e8ef;
            border-radius: 8px;
            background: #ffffff;
            gridline-color: #edf2f5;
            alternate-background-color: #f8fafc;
            selection-background-color: #dbeafe;
            selection-color: #102033;
        }
        QHeaderView::section {
            background: #f1f5f9;
            padding: 8px 8px;
            border: 0;
            border-right: 1px solid #dde5eb;
            color: #4f6274;
            font-weight: 700;
        }
        QTableWidget::item { padding: 5px 8px; }
        QTableWidget::item:selected {
            background: #dbeafe;
            color: #102033;
        }
        QGroupBox QPushButton {
            min-height: 28px;
            padding: 2px 11px;
        }
        QPlainTextEdit#logConsole {
            border: 1px solid #d7e0e8;
            border-radius: 10px;
            background: #0f172a;
            color: #dbeafe;
            selection-background-color: #334155;
            font-family: "Menlo", "Monaco", "Courier New";
        }
        QScrollArea {
            border: 0;
            background: #f7f9fb;
        }
        QScrollArea > QWidget > QWidget {
            background: #f7f9fb;
        }
    )");
}

QWidget *MainWindow::buildStatusTab() {
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(18, 12, 18, 16);
    layout->setSpacing(12);

    auto *deviceGroup = new QGroupBox("监听配置", page);
    auto *deviceLayout = new QVBoxLayout(deviceGroup);
    deviceLayout->setContentsMargins(0, 6, 0, 0);
    deviceLayout->setSpacing(6);
    deviceTable_ = new QTableWidget(0, 5, deviceGroup);
    deviceTable_->setHorizontalHeaderLabels({"设备", "监听文件/目录", "类型", "启用", "本地解析"});
    configureTable(deviceTable_);
    deviceTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Interactive);
    deviceTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    deviceTable_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Interactive);
    deviceTable_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Interactive);
    deviceTable_->horizontalHeader()->setSectionResizeMode(4, QHeaderView::Interactive);
    deviceTable_->setColumnWidth(0, 180);
    deviceTable_->setColumnWidth(2, 100);
    deviceTable_->setColumnWidth(3, 70);
    deviceTable_->setColumnWidth(4, 110);
    deviceTable_->setToolTip("右键本地解析配置可暂停或恢复采集与上传");
    deviceTable_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(deviceTable_, &QTableWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        const int row = deviceTable_->rowAt(pos.y());
        if (row < 0 || row >= runtimeConfig_.devices.size()) {
            return;
        }
        const DeviceConfig device = runtimeConfig_.devices[row];
        if (!device.localParseMode) {
            return;
        }
        QSet<int> pausedIds;
        QString errorMessage;
        if (!database_.localParsePausedDevices(&pausedIds, &errorMessage)) {
            appendLog("读取本地解析暂停状态失败: " + errorMessage);
            return;
        }
        const bool paused = pausedIds.contains(device.deviceId);
        QMenu menu(this);
        QAction *toggle = menu.addAction(paused ? "恢复本地解析" : "暂停本地解析");
        if (menu.exec(deviceTable_->viewport()->mapToGlobal(pos)) == toggle) {
            setDeviceLocalParsePaused(device.deviceId, !paused, paused ? QString() : QStringLiteral("手动暂停"));
        }
    });
    deviceTable_->setMinimumHeight(130);
    deviceTable_->setMaximumHeight(190);
    deviceTable_->clearSelection();
    deviceTable_->setCurrentCell(-1, -1);
    deviceLayout->addWidget(deviceTable_, 1);
    layout->addWidget(deviceGroup, 0);

    auto *recentGroup = new QWidget(page);
    auto *recentLayout = new QVBoxLayout(recentGroup);
    recentLayout->setContentsMargins(0, 0, 0, 0);
    recentLayout->setSpacing(8);
    auto *recentHeader = new QHBoxLayout();
    recentHeader->setContentsMargins(0, 0, 0, 0);
    recentHeader->setSpacing(8);
    auto *recentTitle = new QLabel("文件记录", recentGroup);
    recentTitle->setObjectName("sectionTitle");
    recentHeader->addWidget(recentTitle);
    recentHeader->addStretch(1);
    auto *actions = new QHBoxLayout();
    actions->setContentsMargins(0, 0, 0, 0);
    actions->setSpacing(8);
    refreshUploadsButton_ = new QPushButton("刷新", recentGroup);
    retrySelectedButton_ = new QPushButton("重试上传", recentGroup);
    clearFailedButton_ = new QPushButton("清除失败记录", recentGroup);
    resetLocalStorageButton_ = new QPushButton("重置", recentGroup);
    uploadButton_ = new QPushButton("上传文件", recentGroup);
    actions->addWidget(uploadButton_);
    actions->addWidget(refreshUploadsButton_);
    actions->addWidget(retrySelectedButton_);
    actions->addWidget(clearFailedButton_);
    actions->addWidget(resetLocalStorageButton_);
    recentHeader->addLayout(actions);
    recentLayout->addLayout(recentHeader);

    uploadTable_ = new QTableWidget(0, 5, recentGroup);
    uploadTable_->setHorizontalHeaderLabels({"目录", "文件名", "大小", "状态", "上传时间"});
    configureTable(uploadTable_);
    uploadTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Interactive);
    uploadTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Interactive);
    uploadTable_->setColumnWidth(0, 360);
    uploadTable_->horizontalHeader()->setSectionResizeMode(4, QHeaderView::Interactive);
    uploadTable_->setColumnWidth(1, 320);
    uploadTable_->setColumnWidth(2, 90);
    uploadTable_->setColumnWidth(3, 90);
    uploadTable_->setColumnWidth(4, 180);
    uploadTable_->setMinimumHeight(330);
    recentLayout->addWidget(uploadTable_, 1);
    layout->addWidget(recentGroup, 1);

    return wrapPage(page);
}

QWidget *MainWindow::buildConnectionTab() {
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(24, 20, 24, 22);
    layout->setSpacing(16);

    auto *shell = new QWidget(page);
    shell->setObjectName("formShell");
    shell->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    auto *shellLayout = new QVBoxLayout(shell);
    shellLayout->setContentsMargins(0, 0, 0, 0);
    shellLayout->setSpacing(16);

    auto *accessGroup = new QGroupBox("接入配置", page);
    accessGroup->setProperty("panelRole", "settings");
    auto *accessForm = new QFormLayout(accessGroup);
    accessForm->setHorizontalSpacing(16);
    accessForm->setVerticalSpacing(10);
    accessForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    accessForm->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    baseUrlEdit_ = new QLineEdit(accessGroup);
    ipEdit_ = new QLineEdit(accessGroup);
    ipEdit_->setPlaceholderText("本机 IP，可留空");
    tokenEdit_ = new QLineEdit(accessGroup);
    tokenEdit_->setVisible(false);
    accessForm->addRow("平台地址", baseUrlEdit_);
    accessForm->addRow("IP 地址", ipEdit_);
    shellLayout->addWidget(accessGroup);

    auto *infoGroup = new QGroupBox("工作站信息", page);
    infoGroup->setProperty("panelRole", "settings");
    auto *infoForm = new QFormLayout(infoGroup);
    infoForm->setHorizontalSpacing(16);
    infoForm->setVerticalSpacing(10);
    infoForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    infoForm->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    macEdit_ = new QLineEdit(infoGroup);
    hostnameEdit_ = new QLineEdit(infoGroup);
    macEdit_->setReadOnly(true);
    hostnameEdit_->setReadOnly(true);
    configVersionLabel_ = new QLabel("-", infoGroup);
    configVersionLabel_->setObjectName("fieldValue");
    infoForm->addRow("MAC", macEdit_);
    infoForm->addRow("主机名", hostnameEdit_);
    infoForm->addRow("监听路径数", configVersionLabel_);
    shellLayout->addWidget(infoGroup);

    deviceIdSpin_ = new QSpinBox(page);
    deviceIdSpin_->setRange(1, 1000000000);
    deviceIdSpin_->setVisible(false);

    auto *buttonRow = new QHBoxLayout();
    buttonRow->setContentsMargins(0, 4, 0, 0);
    buttonRow->setSpacing(10);
    pullConfigButton_ = new QPushButton("重新载入", page);
    registerButton_ = new QPushButton("注册", page);
    registerButton_->setVisible(false);
    saveButton_ = new QPushButton("保存", page);
    saveButton_->setObjectName("primaryButton");
    buttonRow->addWidget(pullConfigButton_);
    buttonRow->addWidget(saveButton_);
    buttonRow->addStretch(1);
    shellLayout->addLayout(buttonRow);

    connectWsButton_ = new QPushButton("连接通道", page);
    connectWsButton_->setVisible(false);
    startWatchButton_ = new QPushButton("启动监听", page);
    startWatchButton_->setVisible(false);
    layout->addWidget(shell, 0, Qt::AlignTop);
    layout->addStretch(1);
    return wrapPage(page);
}

QWidget *MainWindow::buildLogsTab() {
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(24, 24, 24, 24);
    layout->setSpacing(16);

    auto *logGroup = new QGroupBox("详细日志", page);
    auto *logLayout = new QVBoxLayout(logGroup);
    logPathLabel_ = new QLabel(LogManager::logFilePath(), logGroup);
    logPathLabel_->setObjectName("fieldValue");
    logPathLabel_->setWordWrap(true);
    logPathLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    logLayout->addWidget(logPathLabel_);

    auto *buttonRow = new QHBoxLayout();
    openLogDirectoryButton_ = new QPushButton("打开日志目录", logGroup);
    connect(openLogDirectoryButton_, &QPushButton::clicked, this, &MainWindow::openLogDirectory);
    buttonRow->addWidget(openLogDirectoryButton_);
    buttonRow->addStretch(1);
    logLayout->addLayout(buttonRow);

    logEdit_ = new QPlainTextEdit(logGroup);
    logEdit_->setObjectName("logConsole");
    logEdit_->setReadOnly(true);
    logEdit_->setLineWrapMode(QPlainTextEdit::NoWrap);
    logLayout->addWidget(logEdit_, 1);
    layout->addWidget(logGroup, 1);
    return wrapPage(page);
}

QWidget *MainWindow::buildDiagnosticsTab() {
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(24, 24, 24, 24);
    layout->setSpacing(16);

    auto *group = new QGroupBox("网络诊断", page);
    group->setProperty("panelRole", "settings");
    auto *groupLayout = new QVBoxLayout(group);
    diagnosticsStatusLabel_ = new QLabel("未检查", group);
    diagnosticsStatusLabel_->setObjectName("fieldValue");
    groupLayout->addWidget(diagnosticsStatusLabel_);

    auto *buttonRow = new QHBoxLayout();
    auto *runButton = new QPushButton("诊断", group);
    runButton->setObjectName("primaryButton");
    exportDiagnosticsButton_ = new QPushButton("导出诊断包", group);
    buttonRow->addWidget(runButton);
    buttonRow->addWidget(exportDiagnosticsButton_);
    buttonRow->addStretch(1);
    groupLayout->addLayout(buttonRow);

    diagnosticsTable_ = new QTableWidget(0, 3, group);
    diagnosticsTable_->setHorizontalHeaderLabels({"检查项", "状态", "说明"});
    configureTable(diagnosticsTable_);
    diagnosticsTable_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    groupLayout->addWidget(diagnosticsTable_, 1);
    connect(runButton, &QPushButton::clicked, this, [this]() { runDiagnostics(true, true); });
    layout->addWidget(group, 1);
    return wrapPage(page);
}

QWidget *MainWindow::wrapPage(QWidget *content) {
    auto *scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setWidget(content);
    return scroll;
}

void MainWindow::configureTable(QTableWidget *table) const {
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setAlternatingRowColors(true);
    table->setShowGrid(false);
    table->setWordWrap(false);
    table->verticalHeader()->setVisible(false);
    table->verticalHeader()->setDefaultSectionSize(34);
    table->horizontalHeader()->setMinimumHeight(38);
    table->horizontalHeader()->setSectionsMovable(true);
    table->horizontalHeader()->setStretchLastSection(false);
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
}

QPushButton *MainWindow::buildNavButton(const QString &text, int pageIndex) {
    auto *button = new QPushButton(text, this);
    button->setObjectName("navButton");
    button->setCheckable(true);
    button->setProperty("active", false);
    connect(button, &QPushButton::clicked, this, [this, pageIndex]() { setCurrentPage(pageIndex); });
    navButtons_.append(button);
    return button;
}

void MainWindow::setCurrentPage(int pageIndex) {
    if (pages_ == nullptr || pageIndex < 0 || pageIndex >= pages_->count()) {
        return;
    }
    pages_->setCurrentIndex(pageIndex);
    for (int index = 0; index < navButtons_.size(); ++index) {
        QPushButton *button = navButtons_[index];
        const bool active = index == pageIndex;
        button->setChecked(active);
        button->setProperty("active", active);
        button->style()->unpolish(button);
        button->style()->polish(button);
    }
}

void MainWindow::setupTray() {
    const QIcon icon(":/assets/assets/netstar-workstation.png");
    setWindowIcon(icon);

    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        appendLog("系统托盘不可用");
        return;
    }

    trayMenu_ = new QMenu(this);
    QAction *showAction = trayMenu_->addAction("打开");
    QAction *startAction = trayMenu_->addAction("启动监听");
    QAction *stopAction = trayMenu_->addAction("停止监听");
    QAction *logsAction = trayMenu_->addAction("打开日志目录");
    trayMenu_->addSeparator();
    QAction *quitAction = trayMenu_->addAction("退出");

    connect(showAction, &QAction::triggered, this, [this]() {
        showNormal();
        raise();
        activateWindow();
    });
    connect(startAction, &QAction::triggered, this, &MainWindow::toggleWorkstation);
    connect(stopAction, &QAction::triggered, this, &MainWindow::stopWorkstation);
    connect(logsAction, &QAction::triggered, this, &MainWindow::openLogDirectory);
    connect(quitAction, &QAction::triggered, this, &MainWindow::quitApplication);

    trayIcon_ = new QSystemTrayIcon(icon, this);
    trayIcon_->setToolTip("NetStar Parse Hub");
    trayIcon_->setContextMenu(trayMenu_);
    connect(trayIcon_, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
        if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick) {
            if (isVisible()) {
                hide();
            } else {
                showNormal();
                raise();
                activateWindow();
            }
        }
    });
    trayIcon_->show();
}

void MainWindow::loadSettings() {
    const WorkstationSettings settings = configStore_.load();
    baseUrlEdit_->setText(settings.baseUrl);
    if (ipEdit_ != nullptr) {
        ipEdit_->setText(settings.ip);
    }
    macEdit_->setText(settings.mac);
    if (settings.mac.trimmed().isEmpty()) {
        macEdit_->setReadOnly(false);
        macEdit_->setPlaceholderText("未检测到 MAC，请手动填写后注册");
    }
    tokenEdit_->setText(settings.token);
    hostnameEdit_->setText(settings.hostname);
    apiClient_.setSettings(settings);
    webSocketClient_.setSettings(settings);

    QString configError;
    RuntimeConfig cachedConfig = configStore_.loadRuntimeConfig(&configError);
    if (!configError.isEmpty()) {
        appendLog("cached config ignored: " + configError);
        return;
    }
    if (!cachedConfig.devices.isEmpty()) {
        runtimeConfig_ = cachedConfig;
        webSocketClient_.setHeartbeatIntervalSeconds(runtimeConfig_.heartbeatIntervalSeconds);
        watchManager_.setRuntimeConfig(runtimeConfig_);
        syncLocalParseSettings();
        appendLog(QString("cached config loaded version=%1 items=%2")
                      .arg(runtimeConfig_.configVersion)
                      .arg(runtimeConfig_.devices.size()));
    }
    refreshDeviceTable();
    updateStatusCards();
}

WorkstationSettings MainWindow::currentSettings() const {
    WorkstationSettings settings;
    settings.baseUrl = baseUrlEdit_->text();
    settings.mac = macEdit_->text().trimmed();
    settings.ip = ipEdit_ != nullptr ? ipEdit_->text().trimmed() : QString();
    settings.token = tokenEdit_->text().trimmed();
    settings.hostname = hostnameEdit_->text().trimmed();
    return settings;
}

bool MainWindow::validateSettings(bool requireToken) const {
    const WorkstationSettings settings = currentSettings();
    const QUrl url(settings.baseUrl.trimmed());
    const bool validHttpUrl = url.isValid() && (url.scheme() == "http" || url.scheme() == "https") && !url.host().isEmpty();
    if (!validHttpUrl) {
        QMessageBox::warning(nullptr, "配置不完整", "平台地址必须是完整的 HTTP 或 HTTPS 地址。");
        return false;
    }
    if (settings.mac.isEmpty()) {
        QMessageBox::warning(nullptr, "配置不完整", "未读取到 MAC 地址，请确认网络接口可用后重试。");
        return false;
    }
    if (settings.hostname.isEmpty()) {
        QMessageBox::warning(nullptr, "配置不完整", "未读取到主机名，请确认系统信息可用后重试。");
        return false;
    }
    if (requireToken && settings.token.isEmpty()) {
        QMessageBox::warning(nullptr, "需要注册", "请先在“注册”页面完成工作站注册，再启动工作站。");
        return false;
    }
    return true;
}

void MainWindow::applySettingsToClients() {
    const WorkstationSettings settings = currentSettings();
    apiClient_.setSettings(settings);
    webSocketClient_.setSettings(settings);
    uploadManager_.setUploadsEnabled(!settings.token.trimmed().isEmpty());
    syncLocalParseSettings();
}

void MainWindow::appendLog(const QString &message) {
    logEdit_->appendPlainText(QString("[%1] %2").arg(QDateTime::currentDateTime().toString(Qt::ISODateWithMs), message));
    statusBar()->showMessage(message.left(180), 5000);
    LogManager::appendLine(message);
}

void MainWindow::toggleWorkstation() {
    if (workstationRunning_) {
        stopWorkstation();
        return;
    }
    if (!validateSettings(false)) {
        return;
    }
    configStore_.save(currentSettings());
    applySettingsToClients();
    startPendingAfterRegister_ = true;
    startPendingAfterConfig_ = false;
    startWatchButton_->setEnabled(false);
    registerButton_->setEnabled(false);
    saveButton_->setEnabled(false);
    appendLog("registering workstation before start...");
    apiClient_.registerWorkstation();
    updateStatusCards();
}

void MainWindow::stopWorkstation() {
    watchManager_.stop();
    stopLocalParseManager();
    webSocketClient_.stop();
    workstationRunning_ = false;
    appendLog("工作站已停止");
    updateStatusCards();
}

void MainWindow::enqueueLocalFile(const DeviceConfig &device, const QString &path) {
    if (localParseManager_ == nullptr) {
        return;
    }
    const DeviceConfig deviceCopy = device;
    const QString pathCopy = path;
    QMetaObject::invokeMethod(localParseManager_, [manager = localParseManager_, deviceCopy, pathCopy]() {
        manager->enqueueFile(deviceCopy, pathCopy);
    }, Qt::QueuedConnection);
}

void MainWindow::startLocalParseManager() {
    if (localParseManager_ == nullptr) {
        return;
    }
    const WorkstationSettings settings = currentSettings();
    const RuntimeConfig config = runtimeConfig_;
    QMetaObject::invokeMethod(localParseManager_, [manager = localParseManager_, settings, config]() {
        manager->setSettings(settings);
        manager->setRuntimeConfig(config);
        manager->start();
    }, Qt::QueuedConnection);
}

void MainWindow::stopLocalParseManager() {
    if (localParseManager_ == nullptr) {
        return;
    }
    QMetaObject::invokeMethod(localParseManager_, [manager = localParseManager_]() {
        manager->stop();
    }, Qt::QueuedConnection);
}

void MainWindow::syncLocalParseSettings() {
    if (localParseManager_ == nullptr) {
        return;
    }
    const WorkstationSettings settings = currentSettings();
    const RuntimeConfig config = runtimeConfig_;
    QMetaObject::invokeMethod(localParseManager_, [manager = localParseManager_, settings, config]() {
        manager->setSettings(settings);
        manager->setRuntimeConfig(config);
        manager->reloadPausedDevices();
    }, Qt::QueuedConnection);
}

void MainWindow::setStatusValue(QLabel *label, const QString &text, const QString &color) {
    if (label == nullptr) {
        return;
    }
    label->setText(text);
    label->setStyleSheet(QString("color: %1; font-weight: 700;").arg(color));
}

void MainWindow::updateStatusCards() {
    if (runtimeValueLabel_ != nullptr) {
        setStatusValue(runtimeValueLabel_, workstationRunning_ ? "运行中" : "未启动", workstationRunning_ ? "#0f766e" : "#64748b");
    }
    if (runtimeHintLabel_ != nullptr && !workstationRunning_) {
        setStatusValue(runtimeHintLabel_, "平台离线", "#64748b");
    }
    if (deviceValueLabel_ != nullptr) {
        const int enabledCount = std::count_if(runtimeConfig_.devices.cbegin(), runtimeConfig_.devices.cend(), [](const DeviceConfig &device) {
            return device.enabled;
        });
        const bool hasEnabledDevice = enabledCount > 0;
        setStatusValue(deviceValueLabel_, QString("监听 %1/%2").arg(enabledCount).arg(runtimeConfig_.devices.size()), hasEnabledDevice ? "#0f766e" : "#64748b");
    }
    if (configVersionLabel_ != nullptr) {
        configVersionLabel_->setText(QString("%1 个 / 版本 %2").arg(runtimeConfig_.devices.size()).arg(runtimeConfig_.configVersion));
    }
    if (primaryActionButton_ != nullptr) {
        primaryActionButton_->setText(workstationRunning_ ? "停止工作站" : "启动工作站");
    }
    if (startWatchButton_ != nullptr) {
        startWatchButton_->setText(workstationRunning_ ? "停止监听" : "启动监听");
    }
}

void MainWindow::refreshDeviceTable() {
    if (deviceTable_ == nullptr) {
        return;
    }
    deviceTable_->setRowCount(runtimeConfig_.devices.size());
    QSet<int> pausedIds;
    QString pauseError;
    if (!database_.localParsePausedDevices(&pausedIds, &pauseError) && !pauseError.isEmpty()) {
        appendLog("读取本地解析暂停状态失败: " + pauseError);
    }
    for (int row = 0; row < runtimeConfig_.devices.size(); ++row) {
        const DeviceConfig &device = runtimeConfig_.devices[row];
        QString localParseState = "—";
        if (device.localParseMode) {
            localParseState = pausedIds.contains(device.deviceId) ? "已暂停" : "运行";
        }
        QStringList values;
        if (deviceTable_->columnCount() == 5) {
            values = QStringList({
                device.deviceName.isEmpty() ? QString::number(device.deviceId) : device.deviceName,
                device.watchFilePattern.isEmpty() ? device.watchPath : QString("%1 (%2)").arg(device.watchPath, device.watchFilePattern),
                device.fileType,
                device.enabled ? "是" : "否",
                localParseState,
            });
        } else {
            values = QStringList({
                QString::number(device.deviceId),
                device.deviceCode,
                device.deviceName,
                device.watchPath,
                device.fileType,
                QString::number(device.stableSeconds),
                device.enabled ? "是" : "否",
                localParseState,
            });
        }
        for (int column = 0; column < values.size(); ++column) {
            auto *item = new QTableWidgetItem(values[column]);
            item->setToolTip(values[column]);
            deviceTable_->setItem(row, column, item);
        }
    }
    deviceTable_->clearSelection();
    deviceTable_->setCurrentCell(-1, -1);
}

void MainWindow::setDeviceLocalParsePaused(int deviceId, bool paused, const QString &reason) {
    QString errorMessage;
    if (!database_.setLocalParsePaused(deviceId, paused, reason, &errorMessage)) {
        appendLog(QString("保存本地解析暂停状态失败 device=%1: %2").arg(deviceId).arg(errorMessage));
        return;
    }
    if (localParseManager_ != nullptr) {
        QMetaObject::invokeMethod(localParseManager_, "reloadPausedDevices", Qt::QueuedConnection);
    }
    appendLog(paused ? QString("本地解析配置 %1 已暂停: %2").arg(deviceId).arg(reason)
                     : QString("本地解析配置 %1 已恢复").arg(deviceId));
    refreshDeviceTable();
}

bool MainWindow::configChangeBlockedByUnfinishedBatches(const RuntimeConfig &incoming) {
    QHash<int, DeviceConfig> baselineById;
    for (const DeviceConfig &device : runtimeConfig_.devices) {
        baselineById.insert(device.deviceId, device);
    }

    // Any local-parse config whose binding, source path or parse parameters
    // changed - including a switch to/from local mode and a config removed
    // from the platform payload - needs a drain check first (doc §1.6.5).
    QSet<int> changed;
    QSet<int> seen;
    for (const DeviceConfig &device : incoming.devices) {
        seen.insert(device.deviceId);
        const auto it = baselineById.constFind(device.deviceId);
        const bool baselineLocal = it != baselineById.constEnd() && it->localParseMode;
        if (device.localParseMode) {
            if (it == baselineById.constEnd()
                || deviceBindingSignature(*it) != deviceBindingSignature(device)) {
                changed.insert(device.deviceId);
            }
        } else if (baselineLocal) {
            changed.insert(device.deviceId);
        }
    }
    for (const DeviceConfig &device : runtimeConfig_.devices) {
        if (!seen.contains(device.deviceId) && device.localParseMode) {
            changed.insert(device.deviceId);
        }
    }
    if (changed.isEmpty()) {
        return false;
    }

    QSet<int> unfinished;
    QString errorMessage;
    if (!database_.unfinishedLocalParseDevices(&unfinished, &errorMessage)) {
        appendLog("检查未完成本地解析批次失败，拒绝应用新配置: " + errorMessage);
        return true;
    }
    QVector<int> blocked;
    QStringList blockedIds;
    for (int deviceId : changed) {
        if (unfinished.contains(deviceId)) {
            blocked.append(deviceId);
            blockedIds.append(QString::number(deviceId));
        }
    }
    if (blocked.isEmpty()) {
        return false;
    }
    for (int deviceId : blocked) {
        setDeviceLocalParsePaused(deviceId, true, QStringLiteral("平台配置已变更但存在未完成批次"));
    }
    appendLog(QString("平台配置已变更但配置 %1 仍有未完成批次，已暂停这些配置；请先排空或人工对账后再同步配置")
                  .arg(blockedIds.join(",")));
    return true;
}

QJsonObject MainWindow::runDiagnostics(bool checkNetwork, bool showMessage) {
    const QJsonObject result = SystemDiagnostics::run(currentSettings(), runtimeConfig_, checkNetwork);
    renderDiagnostics(result);
    appendLog("diagnostics completed: " + result.value("status").toString());
    if (showMessage) {
        QMessageBox::information(this, "诊断完成", "网络诊断已完成。");
    }
    return result;
}

void MainWindow::renderDiagnostics(const QJsonObject &result) {
    if (diagnosticsStatusLabel_ != nullptr) {
        diagnosticsStatusLabel_->setText(result.value("status").toString() == "ok" ? "总体：正常" : "总体：失败");
    }
    if (diagnosticsTable_ == nullptr) {
        return;
    }

    const QHash<QString, QString> names = {
        {"config", "配置文件"},
        {"token", "注册状态"},
        {"watchPath", "监听路径"},
        {"api", "平台连接"},
        {"stateDb", "状态库"},
        {"logDir", "日志目录"},
        {"diagnostics", "诊断"},
    };
    const QHash<QString, QString> statuses = {
        {"ok", "正常"},
        {"failed", "失败"},
        {"skipped", "跳过"},
    };
    const QHash<QString, QHash<QString, QString>> messages = {
        {"config", {{"ok", "配置文件已加载"}, {"failed", "配置文件读取失败"}}},
        {"token", {{"ok", "工作站已注册"}, {"failed", "工作站尚未注册"}}},
        {"watchPath", {{"ok", "监听路径可访问"}, {"failed", "监听路径不可访问"}}},
        {"api", {{"ok", "平台连接正常"}, {"failed", "平台连接异常"}, {"skipped", "未执行网络检查"}}},
        {"stateDb", {{"ok", "状态库可用"}, {"failed", "状态库异常"}}},
        {"logDir", {{"ok", "日志目录可写"}, {"failed", "日志目录不可写"}}},
    };

    const QJsonArray checks = result.value("checks").toArray();
    diagnosticsTable_->setRowCount(checks.size());
    for (int row = 0; row < checks.size(); ++row) {
        const QJsonObject check = checks[row].toObject();
        const QString rawName = check.value("name").toString();
        const QString rawStatus = check.value("status").toString();
        const QString displayName = names.value(rawName, rawName.isEmpty() ? "检查项" : rawName);
        const QString displayStatus = statuses.value(rawStatus, rawStatus);
        const QString displayMessage = messages.value(rawName).value(rawStatus, check.value("message").toString());
        const QStringList values = {displayName, displayStatus, displayMessage};
        for (int column = 0; column < values.size(); ++column) {
            auto *item = new QTableWidgetItem(values[column]);
            item->setToolTip(check.value("message").toString());
            diagnosticsTable_->setItem(row, column, item);
        }
    }
    diagnosticsTable_->resizeColumnsToContents();
    diagnosticsTable_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
}

void MainWindow::chooseAndUploadFile() {
    const QString path = QFileDialog::getOpenFileName(this, "Choose file to upload");
    if (path.isEmpty()) {
        return;
    }

    QString errorMessage;
    const QString hash = FileHasher::sha256(path, &errorMessage);
    if (!errorMessage.isEmpty()) {
        QMessageBox::warning(this, "Hash failed", errorMessage);
        return;
    }

    QFileInfo info(path);
    UploadRequest request;
    request.deviceId = deviceIdSpin_->value();
    request.localPath = info.absoluteFilePath();
    request.fileName = info.fileName();
    request.fileSize = info.size();
    request.fileMtime = info.lastModified();
    request.fileHash = hash;

    appendLog(QString("uploading %1 sha256=%2").arg(request.fileName, request.fileHash));
    uploadRequest(request, true);
}

void MainWindow::applyConfigPayload(const QJsonObject &payload) {
    QString errorMessage;
    RuntimeConfig parsed = RuntimeConfig::fromJson(payload, &errorMessage);
    if (!errorMessage.isEmpty()) {
        appendLog("config rejected: " + errorMessage);
        return;
    }
    if (configChangeBlockedByUnfinishedBatches(parsed)) {
        // Do not apply, do not overwrite the cached baseline: the operator
        // must drain the old batches first, then pull the config again.
        return;
    }
    runtimeConfig_ = parsed;
    configStore_.saveRuntimeConfig(runtimeConfig_);
    webSocketClient_.setHeartbeatIntervalSeconds(runtimeConfig_.heartbeatIntervalSeconds);
    watchManager_.setRuntimeConfig(runtimeConfig_);
    syncLocalParseSettings();
    if (localParseManager_ != nullptr) {
        QMetaObject::invokeMethod(localParseManager_, "ensureConfiguredPlugins", Qt::QueuedConnection);
    }
    appendLog(QString("config version=%1 items=%2 heartbeat=%3s")
                  .arg(runtimeConfig_.configVersion)
                  .arg(runtimeConfig_.devices.size())
                  .arg(runtimeConfig_.heartbeatIntervalSeconds));
    refreshDeviceTable();
    updateStatusCards();
}

void MainWindow::uploadRequest(const UploadRequest &request, bool manual) {
    uploadManager_.submitUpload(request, manual);
}

void MainWindow::showTaskResultNotice(const QJsonObject &payload) {
    const QString dataNo = payload.value("dataNo").toString().trimmed();
    const QString remoteStatus = payload.value("status").toString().trimmed().toLower();
    if (dataNo.isEmpty() || (remoteStatus != "success" && remoteStatus != "failed")) {
        return;
    }
    if (notifiedTaskResults_.contains(dataNo)) {
        return;
    }
    notifiedTaskResults_.insert(dataNo);

    QString errorMessage;
    StoredUpload upload;
    const bool found = database_.uploadByDataNo(dataNo, &upload, &errorMessage);
    if (!found && !errorMessage.isEmpty()) {
        appendLog("task result notice lookup failed: " + errorMessage);
    }

    const QString fileName = found && !upload.request.fileName.isEmpty() ? upload.request.fileName : dataNo;
    const bool success = remoteStatus == "success";
    const QString title = success ? fileName + " 解析完成" : fileName + " 解析失败";
    QString message = success ? "平台已完成解析，可在管理端查看结果。" : "平台解析失败，请检查结果。";
    const QString detail = payload.value("errorMessage").toString().trimmed();
    if (!success && !detail.isEmpty()) {
        message = detail.left(180);
    }

    appendLog(title + "：" + message);
    statusBar()->showMessage(title, 5000);
    if (trayIcon_ != nullptr && trayIcon_->isVisible()) {
        trayIcon_->showMessage(
            title,
            message,
            success ? QSystemTrayIcon::Information : QSystemTrayIcon::Warning,
            5000
        );
    }

    auto *notice = new QWidget(nullptr, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
    notice->setAttribute(Qt::WA_DeleteOnClose);
    notice->setFixedWidth(360);
    notice->setStyleSheet(QString(
        "QWidget { background: white; border: 1px solid %1; border-radius: 6px; }"
        "QLabel { border: none; background: transparent; color: #111827; }"
    ).arg(success ? "#22c55e" : "#ef4444"));

    auto *layout = new QVBoxLayout(notice);
    layout->setContentsMargins(14, 12, 14, 12);
    layout->setSpacing(6);

    auto *titleLabel = new QLabel(title, notice);
    titleLabel->setStyleSheet("font-weight: 700; font-size: 13px;");
    auto *messageLabel = new QLabel(message, notice);
    messageLabel->setWordWrap(true);
    messageLabel->setStyleSheet("font-size: 12px; color: #374151;");
    layout->addWidget(titleLabel);
    layout->addWidget(messageLabel);

    notice->adjustSize();
    QScreen *screen = this->screen();
    if (screen == nullptr) {
        screen = QApplication::primaryScreen();
    }
    const QRect available = screen != nullptr ? screen->availableGeometry() : QRect(0, 0, 1024, 768);
    notice->move(available.right() - notice->width() - 24, available.bottom() - notice->height() - 48);
    notice->show();
    notice->raise();
    QTimer::singleShot(5000, notice, &QWidget::close);
}

void MainWindow::refreshUploadTable() {
    if (uploadTable_ == nullptr) {
        return;
    }
    QString errorMessage;
    const QVector<StoredUpload> uploads = database_.recentUploads(200, &errorMessage);
    if (!errorMessage.isEmpty()) {
        appendLog("refresh uploads failed: " + errorMessage);
        return;
    }

    int failedCount = 0;
    uploadTable_->setRowCount(uploads.size());
    for (int row = 0; row < uploads.size(); ++row) {
        const StoredUpload &upload = uploads[row];
        if (upload.status.contains("failed", Qt::CaseInsensitive) || upload.status.contains("error", Qt::CaseInsensitive)) {
            ++failedCount;
        }
        const QFileInfo fileInfo(upload.request.localPath);
        const QStringList values = {
            fileInfo.dir().absolutePath(),
            upload.request.fileName,
            formattedBytes(upload.request.fileSize),
            translatedStatus(upload.status),
            upload.updatedAt,
        };
        for (int column = 0; column < values.size(); ++column) {
            auto *item = new QTableWidgetItem(values[column]);
            const QString tooltip = column == 3 && !upload.lastErrorMessage.isEmpty() ? upload.lastErrorMessage : values[column];
            if (!tooltip.isEmpty()) {
                item->setToolTip(tooltip);
            }
            if (column == 0) {
                item->setData(Qt::UserRole, QVariant::fromValue(upload.request.localPath));
                item->setData(Qt::UserRole + 1, upload.request.deviceId);
                item->setData(Qt::UserRole + 2, upload.request.fileSize);
                item->setData(Qt::UserRole + 3, upload.request.fileMtime.toUTC().toString(Qt::ISODateWithMs));
                item->setData(Qt::UserRole + 4, upload.request.fileHash);
                item->setData(Qt::UserRole + 5, upload.request.fileName);
                item->setData(Qt::UserRole + 6, upload.batchId);
            }
            uploadTable_->setItem(row, column, item);
        }
    }
    if (failedValueLabel_ != nullptr) {
        setStatusValue(failedValueLabel_, QString("异常 %1").arg(failedCount), failedCount == 0 ? "#334155" : "#dc2626");
    }
}

void MainWindow::retrySelectedUpload() {
    const int row = uploadTable_->currentRow();
    if (row < 0 || uploadTable_->item(row, 0) == nullptr) {
        appendLog("no upload selected for retry");
        return;
    }

    QTableWidgetItem *anchor = uploadTable_->item(row, 0);
    UploadRequest request;
    request.localPath = anchor->data(Qt::UserRole).toString();
    request.deviceId = anchor->data(Qt::UserRole + 1).toInt();
    request.fileSize = anchor->data(Qt::UserRole + 2).toLongLong();
    request.fileMtime = QDateTime::fromString(anchor->data(Qt::UserRole + 3).toString(), Qt::ISODateWithMs);
    request.fileHash = anchor->data(Qt::UserRole + 4).toString();
    request.fileName = anchor->data(Qt::UserRole + 5).toString();
    const qlonglong batchId = anchor->data(Qt::UserRole + 6).toLongLong();

    if (batchId > 0) {
        // Local-parse batches must be re-uploaded from the stored resultFile
        // bytes (doc §1.6.12 path semantics), never from the source .mdb.
        QSet<int> pausedIds;
        QString pauseError;
        if (!database_.localParsePausedDevices(&pausedIds, &pauseError)) {
            appendLog("读取本地解析暂停状态失败: " + pauseError);
            return;
        }
        if (pausedIds.contains(request.deviceId)) {
            appendLog(QString("本地解析配置 %1 已暂停，拒绝重试").arg(request.deviceId));
            return;
        }
        if (localParseManager_ != nullptr && localParseThread_.isRunning()) {
            QMetaObject::invokeMethod(localParseManager_, "retryPendingBatches", Qt::QueuedConnection);
            appendLog(QString("已提交本地解析批次恢复上传 batch=%1").arg(batchId));
        }
        return;
    }

    QFileInfo info(request.localPath);
    if (!info.exists() || !info.isFile()) {
        appendLog("selected file is missing: " + request.localPath);
        return;
    }
    uploadRequest(request, true);
}

void MainWindow::clearFailedUploads() {
    QString errorMessage;
    const int removed = database_.clearFailedUploads(&errorMessage);
    if (removed < 0) {
        appendLog("clear failed uploads failed: " + errorMessage);
        return;
    }
    appendLog(QString("cleared failed upload records: %1").arg(removed));
    refreshUploadTable();
}

void MainWindow::resetLocalStorage() {
    const QMessageBox::StandardButton confirmed = QMessageBox::warning(
        this,
        "重置本地存储",
        "将停止工作站，并删除本机解析记录、Access 增量文件、快照和日志。平台地址、MAC 和 Token 会保留。是否继续？",
        QMessageBox::Yes | QMessageBox::No,
        QMessageBox::No
    );
    if (confirmed != QMessageBox::Yes) {
        return;
    }

    const bool wasRunning = workstationRunning_;
    watchManager_.stop();
    webSocketClient_.stop();
    uploadManager_.stopRetryTimer();
    workstationRunning_ = false;
    watchManager_.resetState();

    if (accessDeltaCapture_ != nullptr) {
        QMetaObject::invokeMethod(accessDeltaCapture_, "closeDatabase", Qt::BlockingQueuedConnection);
    }
    if (localParseManager_ != nullptr && localParseThread_.isRunning()) {
        QMetaObject::invokeMethod(localParseManager_, "shutdown", Qt::BlockingQueuedConnection);
    }

    QString pendingError;
    const QVector<StoredUpload> pendingBatches = database_.pendingLocalParseUploads(1, &pendingError);
    if (!pendingError.isEmpty() || !pendingBatches.isEmpty()) {
        uploadManager_.startRetryTimer();
        if (wasRunning) {
            webSocketClient_.start();
            startLocalParseManager();
            watchManager_.start(false);
            workstationRunning_ = true;
        }
        updateStatusCards();
        if (pendingError.isEmpty()) {
            QMessageBox::warning(this, "无法重置", "存在未完成的本地解析批次，请等待重传完成或人工对账后再重置。");
        } else {
            QMessageBox::warning(this, "无法重置", "读取未完成批次失败：" + pendingError);
        }
        return;
    }

    QString dbError;
    if (!database_.resetLocalParseState(&dbError)) {
        QMessageBox::warning(this, "重置失败", "清理本地解析状态失败：" + dbError);
        return;
    }

    const QString appDataDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (appDataDir.trimmed().isEmpty()) {
        QMessageBox::warning(this, "重置失败", "无法定位本地存储目录。");
        return;
    }

    bool success = true;
    QStringList failedTargets;
    const QStringList directories = {"access-delta", "access-snapshots", "local-parse", "logs"};
    for (const QString &name : directories) {
        QDir dir(QDir(appDataDir).filePath(name));
        if (dir.exists() && !dir.removeRecursively()) {
            success = false;
            failedTargets.append(dir.absolutePath());
        }
    }

    uploadManager_.startRetryTimer();
    if (wasRunning) {
        webSocketClient_.start();
        startLocalParseManager();
        watchManager_.start(false);
        workstationRunning_ = true;
    }
    if (logEdit_ != nullptr) {
        logEdit_->clear();
    }
    notifiedTaskResults_.clear();
    refreshUploadTable();
    updateStatusCards();

    if (!success) {
        appendLog("local storage reset partially failed: " + failedTargets.join("; "));
        QMessageBox::warning(this, "重置未完全完成", "以下本地文件未能删除：\n" + failedTargets.join("\n"));
        return;
    }

    appendLog("local storage reset completed: " + appDataDir);
    QMessageBox::information(this, "重置完成", "本地存储文件和数据库已清理，接入配置已保留。");
}

void MainWindow::exportDiagnostics() {
    const QString directory = QFileDialog::getExistingDirectory(this, "Choose diagnostics output folder");
    if (directory.isEmpty()) {
        return;
    }

    QString errorMessage;
    const QVector<StoredUpload> uploads = database_.recentUploads(500, &errorMessage);
    if (!errorMessage.isEmpty()) {
        appendLog("export diagnostics failed: " + errorMessage);
        return;
    }

    QString resultPath;
    if (!DiagnosticExporter::exportBundle(directory, currentSettings(), runtimeConfig_, uploads, &resultPath, &errorMessage)) {
        appendLog("export diagnostics failed: " + errorMessage);
        QMessageBox::warning(this, "Export failed", errorMessage);
        return;
    }
    appendLog("diagnostics exported: " + resultPath);
    QMessageBox::information(this, "Diagnostics exported", resultPath);
}

void MainWindow::closeEvent(QCloseEvent *event) {
    if (allowQuit_ || trayIcon_ == nullptr || !trayIcon_->isVisible()) {
        event->accept();
        return;
    }
    hide();
    trayIcon_->showMessage("NetStar Parse Hub", "工作站仍在系统托盘运行。", QSystemTrayIcon::Information, 2500);
    event->ignore();
}

void MainWindow::quitApplication() {
    allowQuit_ = true;
    watchManager_.stop();
    webSocketClient_.stop();
    uploadManager_.stopRetryTimer();
    workstationRunning_ = false;
    QApplication::quit();
}

void MainWindow::openLogDirectory() {
    const QFileInfo info(LogManager::logFilePath());
    QDir dir = info.dir();
    if (!dir.exists()) {
        dir.mkpath(".");
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(dir.absolutePath()));
}

QString MainWindow::translatedStatus(const QString &status) {
    const QString normalized = status.trimmed().toLower();
    if (normalized == "converting") {
        return "转化中";
    }
    if (normalized == "uploaded") {
        return "解析中";
    }
    if (normalized == "no_new_rows") {
        return "无新增";
    }
    if (normalized == "conversion_failed") {
        return "转化失败";
    }
    if (normalized == "success" || normalized == "completed") {
        return "解析完成";
    }
    if (normalized == "uploading" || normalized == "pending" || normalized == "queued") {
        return "上传中";
    }
    if (normalized == "failed" || normalized == "upload_failed" || normalized.contains("error")) {
        return "上传失败";
    }
    if (normalized == "parse_success" || normalized == "parsed") {
        return "解析完成";
    }
    if (normalized == "parse_failed") {
        return "解析失败";
    }
    return status.isEmpty() ? "-" : status;
}

QString MainWindow::formattedBytes(qint64 bytes) {
    static constexpr double kib = 1024.0;
    static constexpr double mib = 1024.0 * 1024.0;
    static constexpr double gib = 1024.0 * 1024.0 * 1024.0;
    if (bytes >= gib) {
        return QString::number(bytes / gib, 'f', 2) + " GB";
    }
    if (bytes >= mib) {
        return QString::number(bytes / mib, 'f', 2) + " MB";
    }
    if (bytes >= kib) {
        return QString::number(bytes / kib, 'f', 1) + " KB";
    }
    return QString::number(bytes) + " B";
}

QJsonObject MainWindow::sanitizedPayload(QJsonObject payload) {
    if (payload.contains("workstationToken")) {
        const QString token = payload.value("workstationToken").toString();
        payload["workstationToken"] = token.size() <= 8 ? "***" : token.left(4) + "***" + token.right(4);
    }
    return payload;
}
