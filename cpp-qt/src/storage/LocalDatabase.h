#pragma once

#include "api/ApiClient.h"

#include <QSqlDatabase>
#include <QVector>
#include <QJsonObject>
#include <QSet>
#include <QString>
#include <QVariantList>

struct AccessCursorState {
    bool hasLastCursor = false;
    QString lastCursorValue;
    QString pendingCursorValue;
    QString pendingDataNo;
    QString status;
};

struct StoredUpload {
    UploadRequest request;
    QString dataNo;
    int retryCount = 0;
    QString status;
    QString lastErrorMessage;
    QString updatedAt;
    QString tableName;
    qlonglong batchId = 0;
};

struct LocalSampleCursor {
    QString time;
    qlonglong id = 0;
};

class LocalDatabase final {
public:
    explicit LocalDatabase(const QString &connectionName = QString());
    ~LocalDatabase();

    bool open(QString *errorMessage);
    void close();
    static QString databasePath();
    bool recordUpload(const UploadRequest &request, const QString &status, QString *errorMessage);
    bool recordAccessConverting(const UploadRequest &request, QString *errorMessage);
    bool recordAccessDeltaUpload(const UploadRequest &request, const QString &status, QString *errorMessage);
    bool markUploaded(const UploadRequest &request, const QString &dataNo, QString *errorMessage);
    bool markUploadFailed(const UploadRequest &request, const QString &message, QString *errorMessage);
    bool resetUploadRetryCount(const UploadRequest &request, QString *errorMessage);
    bool markConversionFailed(const UploadRequest &request, const QString &message, QString *errorMessage);
    bool markTaskResult(const QJsonObject &payload, QString *errorMessage);
    bool accessCursor(int deviceId, const QString &accessFilePath, const QString &tableName, const QString &monitorColumn, AccessCursorState *state, QString *errorMessage);
    bool saveAccessSchemaCache(int deviceId, const QString &accessFilePath, const QString &tableName, const QString &schemaHash, const QString &columnsJson, QString *errorMessage);
    bool accessSchemaCacheHash(int deviceId, const QString &accessFilePath, const QString &tableName, QString *schemaHash, bool *found, QString *errorMessage);
    bool filterUploadedSamples(int deviceId, const QString &accessFilePath, const QString &tableName, const QVector<LocalSampleCursor> &candidates, QVector<bool> *uploaded, QString *errorMessage);
    QVector<StoredUpload> pendingLocalParseUploads(int limit, QString *errorMessage);
    bool abandonLocalParseBatch(qlonglong batchId, const QString &message, QString *errorMessage);
    bool setAccessCursor(int deviceId, const QString &accessFilePath, const QString &tableName, const QString &monitorColumn, const QString &cursorValue, QString *errorMessage);
    bool markAccessBatchPending(const QString &deltaPath, int deviceId, const QString &accessFilePath, const QString &tableName, const QString &monitorColumn, const QString &cursorFrom, const QString &cursorTo, QString *errorMessage);
    bool markAccessBatchUploaded(const QString &deltaPath, const QString &dataNo, QString *errorMessage);

    // P1.1 workstation-side local parsing. Each method owns one SQLite
    // transaction so batch, upload record, cursor and dedup rows cannot be
    // left half-written after a crash.
    bool beginLocalParseBatch(const UploadRequest &request,
                              const QString &tableName,
                              const QString &monitorColumn,
                              const QString &cursorFrom,
                              const QString &cursorTo,
                              qlonglong *batchId,
                              QString *errorMessage);
    bool finishLocalParseBatch(qlonglong batchId,
                               const QString &dataNo,
                               const QString &fileHash,
                               const QVector<LocalSampleCursor> &samples,
                               QString *errorMessage);
    bool recordLocalSkippedBatch(const QString &resultPath,
                                 int deviceId,
                                 const QString &accessFilePath,
                                 const QString &tableName,
                                 const QString &monitorColumn,
                                 const QString &cursorFrom,
                                 const QString &cursorTo,
                                 QString *errorMessage);
    bool markLocalParseBatchFailed(qlonglong batchId, const QString &message, QString *errorMessage);

    int recoverInterruptedUploads(QString *errorMessage);
    // Clears local parse cursors/batches/upload records/schema cache but keeps
    // access_uploaded_samples: a reset means "first run again" and already
    // confirmed samples must still be deduplicated before upload.
    bool resetLocalParseState(QString *errorMessage);
    // Local pause state for the config-change / drain workflow. Paused
    // configs must not start new snapshots, plugin runs or uploads; the state
    // lives in SQLite so it survives a restart.
    bool setLocalParsePaused(int deviceId, bool paused, const QString &reason, QString *errorMessage);
    bool localParsePausedDevices(QSet<int> *deviceIds, QString *errorMessage);
    bool unfinishedLocalParseDevices(QSet<int> *deviceIds, QString *errorMessage);
    QVector<StoredUpload> retryableUploads(int limit, int maxRetries, QString *errorMessage);
    QVector<StoredUpload> pendingParseUploads(int limit, QString *errorMessage);
    QVector<StoredUpload> recentUploads(int limit, QString *errorMessage);
    bool uploadByDataNo(const QString &dataNo, StoredUpload *upload, QString *errorMessage);
    int clearFailedUploads(QString *errorMessage);

private:
    bool ensureColumn(const QString &name, const QString &definition, QString *errorMessage);
    bool ensureUploadRecordIndexes(QString *errorMessage);
    bool compareCursorValues(const QString &candidate, const QString &current, int *result) const;
    bool applyAccessCursorAdvance(int deviceId,
                                  const QString &accessFilePath,
                                  const QString &tableName,
                                  const QString &monitorColumn,
                                  const QString &cursorTo,
                                  QString *errorMessage);
    QVector<StoredUpload> queryUploads(const QString &whereClause, const QString &orderBy, int limit, QString *errorMessage, const QVariantList &whereValues = {});
    static void bindRequest(QSqlQuery *query, const UploadRequest &request);

    QSqlDatabase db_;
    QString connectionName_;
};
