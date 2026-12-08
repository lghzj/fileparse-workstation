#pragma once

#include "api/ApiClient.h"
#include "app/RuntimeConfig.h"
#include "storage/LocalDatabase.h"

#include <QJsonArray>
#include <QObject>
#include <QQueue>
#include <QSet>
#include <QStringList>
#include <QVector>

class QNetworkAccessManager;

// P1.1 local parsing scheduler. It lives on its own worker thread: snapshots
// the Access file, discovers tables, runs the downloaded Python plugin per
// table, dedups samples locally, uploads to /files/upload-parsed and advances
// cursors only after the server confirms success.
class LocalParseManager final : public QObject {
    Q_OBJECT

public:
    explicit LocalParseManager(QObject *parent = nullptr);
    ~LocalParseManager() override;

public slots:
    void setSettings(const WorkstationSettings &settings);
    void setRuntimeConfig(const RuntimeConfig &config);
    void start();
    void stop();
    void shutdown();
    void enqueueFile(const DeviceConfig &device, const QString &path);
    // Reloads the persisted pause set; called after the UI or config guard
    // changes it so a running worker stops picking up paused devices.
    void reloadPausedDevices();
    void retryPendingBatches();
    // Called after a config pull/push: downloads any missing parser package so
    // the next execution does not have to. One attempt per plugin version per
    // process, so an offline site does not pay the download timeout on every
    // config message; execution-time ensurePlugin still retries.
    void ensureConfiguredPlugins();

signals:
    void logMessage(const QString &message);
    void recordsChanged();

private:
    struct TableInfo {
        QString name;
        QJsonArray schema;
        QString schemaHash;
        bool usable = false;
        QString stopReason;
    };

    struct UploadOutcome {
        bool ok = false;
        bool retryable = false;
        bool duplicate = false;
        QString dataNo;
        QString status;
        QString message;
    };

    bool ensureDatabase(QString *errorMessage);
    bool ensureRunner(QString *errorMessage);
    bool ensurePython(QString *errorMessage);
    bool isPaused(int deviceId) const;
    bool ensurePlugin(const DeviceConfig &device, QString *pluginPath, QString *errorMessage);
    bool cachedPlugin(const DeviceConfig &device, QString *pluginPath, QString *errorMessage) const;
    QString pluginDirectory(const DeviceConfig &device) const;
    // Startup check for every enabled local-parse config: verifies the cached
    // parser exists and matches pluginFileHash without downloading. A missing
    // cache is reported as PLUGIN_NOT_INSTALLED and retried lazily before the
    // next execution, so offline startup is not blocked by network timeouts.
    void precheckPlugins();

    void scanStartupFiles();
    QStringList collectWatchFiles(const DeviceConfig &device) const;
    bool enqueueInternal(const DeviceConfig &device, const QString &path);
    void processQueue();
    void processFile(const DeviceConfig &device, const QString &path);
    void recoverPendingBatches();
    void processTable(const DeviceConfig &device,
                      const QString &sourcePath,
                      const QString &snapshotPath,
                      const QString &pluginPath,
                      const TableInfo &table,
                      int *batchBudget);

    QString createSnapshot(const QString &sourcePath, QString *errorMessage);
    QVector<TableInfo> discoverTables(const DeviceConfig &device,
                                      const QString &sourcePath,
                                      const QString &snapshotPath,
                                      QString *errorMessage);
    void evaluateTable(const DeviceConfig &device, TableInfo *table);

    UploadOutcome uploadParsed(const UploadRequest &request,
                               const QString &tableName,
                               int parseTimeMs,
                               const QByteArray &resultBytes);
    bool downloadPluginPackage(int pluginId,
                               const QString &expectedHash,
                               const QString &targetZip,
                               QString *errorMessage);
    QUrl apiUrl(const QString &path) const;

    static QString compositeCursor(const QString &time, qlonglong id);
    static bool compareCursors(const QString &left, const QString &right, int *result);
    static QJsonObject withoutCursor(const QJsonObject &sample);
    static QVector<LocalSampleCursor> cursorsFromResult(const QByteArray &bytes);
    static bool temporaryFile(const QString &fileName);
    static bool matchesWatchFilePattern(const QString &fileName, const QString &pattern);
    static bool accessFile(const QString &fileName);
    static QString appDataDirectory();

    LocalDatabase database_;
    RuntimeConfig config_;
    WorkstationSettings settings_;
    QString pythonExecutable_;
    QString runnerScriptPath_;

    QNetworkAccessManager *networkManager_ = nullptr;
    QQueue<DeviceConfig> queueDevices_;
    QQueue<QString> queuePaths_;
    QSet<QString> queueKeys_;
    QSet<int> pausedDeviceIds_;
    QSet<QString> pluginDownloadAttempts_;
    bool started_ = false;
    bool stopRequested_ = false;
    bool processing_ = false;
};
