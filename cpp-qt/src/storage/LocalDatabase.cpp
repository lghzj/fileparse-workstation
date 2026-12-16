#include "LocalDatabase.h"

#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QStandardPaths>
#include <QSqlError>
#include <QSqlQuery>
#include <QSqlRecord>
#include <QUuid>
#include <QVariant>

LocalDatabase::LocalDatabase(const QString &connectionName)
    : connectionName_(connectionName.trimmed().isEmpty()
          ? "workstation_sqlite_" + QUuid::createUuid().toString(QUuid::WithoutBraces)
          : connectionName) {}

LocalDatabase::~LocalDatabase() {
    close();
}

void LocalDatabase::close() {
    const QString name = db_.connectionName();
    if (!name.isEmpty()) {
        db_.close();
        db_ = QSqlDatabase();
        QSqlDatabase::removeDatabase(name);
    }
}

QString LocalDatabase::databasePath() {
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/workstation.db";
}

bool LocalDatabase::open(QString *errorMessage) {
    if (db_.isOpen()) {
        return true;
    }
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (!QDir().mkpath(dir)) {
        *errorMessage = QString("cannot create app data directory: %1").arg(dir);
        return false;
    }

    db_ = QSqlDatabase::addDatabase("QSQLITE", connectionName_);
    db_.setDatabaseName(databasePath());
    if (!db_.open()) {
        *errorMessage = db_.lastError().text();
        return false;
    }

    QSqlQuery query(db_);
    // The UI thread and the local-parse worker each hold their own SQLite
    // connection; WAL plus a busy timeout keeps concurrent writes from
    // failing with "database is locked".
    query.exec("PRAGMA journal_mode=WAL");
    query.exec("PRAGMA busy_timeout=5000");
    if (!query.exec("CREATE TABLE IF NOT EXISTS upload_records ("
                    "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                    "device_id INTEGER NOT NULL,"
                    "local_path TEXT NOT NULL,"
                    "file_name TEXT NOT NULL,"
                    "upload_path TEXT,"
                    "file_size INTEGER NOT NULL,"
                    "file_mtime TEXT NOT NULL,"
                    "file_hash TEXT NOT NULL,"
                    "status TEXT NOT NULL,"
                    "data_no TEXT,"
                    "retry_count INTEGER NOT NULL DEFAULT 0,"
                    "last_error_message TEXT,"
                    "created_at TEXT NOT NULL DEFAULT (datetime('now','+8 hours')),"
                    "updated_at TEXT NOT NULL DEFAULT (datetime('now','+8 hours'))"
                    ")")) {
        *errorMessage = query.lastError().text();
        return false;
    }
    if (!ensureColumn("data_no", "ALTER TABLE upload_records ADD COLUMN data_no TEXT", errorMessage)) return false;
    if (!ensureColumn("upload_path", "ALTER TABLE upload_records ADD COLUMN upload_path TEXT", errorMessage)) return false;
    if (!ensureColumn("retry_count", "ALTER TABLE upload_records ADD COLUMN retry_count INTEGER NOT NULL DEFAULT 0", errorMessage)) return false;
    if (!ensureColumn("last_error_message", "ALTER TABLE upload_records ADD COLUMN last_error_message TEXT", errorMessage)) return false;
    if (!ensureColumn("table_name", "ALTER TABLE upload_records ADD COLUMN table_name TEXT", errorMessage)) return false;
    if (!ensureColumn("batch_id", "ALTER TABLE upload_records ADD COLUMN batch_id INTEGER", errorMessage)) return false;
    if (!ensureUploadRecordIndexes(errorMessage)) return false;

    if (!query.exec("CREATE TABLE IF NOT EXISTS access_uploaded_samples ("
                    "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                    "device_id INTEGER NOT NULL,"
                    "access_file_path TEXT NOT NULL,"
                    "table_name TEXT NOT NULL,"
                    "sample_time TEXT NOT NULL,"
                    "sample_id INTEGER NOT NULL,"
                    "data_no TEXT,"
                    "file_hash TEXT,"
                    "created_at TEXT NOT NULL DEFAULT (datetime('now','+8 hours')),"
                    "UNIQUE(device_id, access_file_path, table_name, sample_time, sample_id)"
                    ")")) {
        *errorMessage = query.lastError().text();
        return false;
    }
    if (!query.exec("CREATE TABLE IF NOT EXISTS access_schema_cache ("
                    "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                    "device_id INTEGER NOT NULL,"
                    "access_file_path TEXT NOT NULL,"
                    "table_name TEXT NOT NULL,"
                    "schema_hash TEXT NOT NULL,"
                    "columns_json TEXT NOT NULL,"
                    "updated_at TEXT NOT NULL DEFAULT (datetime('now','+8 hours')),"
                    "UNIQUE(device_id, access_file_path, table_name)"
                    ")")) {
        *errorMessage = query.lastError().text();
        return false;
    }
    if (!query.exec("CREATE TABLE IF NOT EXISTS access_table_cursors ("
                    "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                    "device_id INTEGER NOT NULL,"
                    "access_file_path TEXT NOT NULL,"
                    "table_name TEXT NOT NULL,"
                    "monitor_column TEXT NOT NULL,"
                    "last_cursor_value TEXT,"
                    "pending_cursor_value TEXT,"
                    "pending_data_no TEXT,"
                    "status TEXT NOT NULL DEFAULT 'idle',"
                    "updated_at TEXT NOT NULL DEFAULT (datetime('now','+8 hours')),"
                    "UNIQUE(device_id, access_file_path, table_name, monitor_column)"
                    ")")) {
        *errorMessage = query.lastError().text();
        return false;
    }
    if (!query.exec("CREATE TABLE IF NOT EXISTS local_parse_pauses ("
                    "device_id INTEGER PRIMARY KEY,"
                    "reason TEXT,"
                    "updated_at TEXT NOT NULL DEFAULT (datetime('now','+8 hours'))"
                    ")")) {
        *errorMessage = query.lastError().text();
        return false;
    }
    if (!query.exec("CREATE TABLE IF NOT EXISTS access_capture_batches ("
                    "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                    "delta_path TEXT NOT NULL,"
                    "device_id INTEGER NOT NULL,"
                    "access_file_path TEXT NOT NULL,"
                    "table_name TEXT NOT NULL,"
                    "monitor_column TEXT NOT NULL,"
                    "cursor_from TEXT,"
                    "cursor_to TEXT NOT NULL,"
                    "data_no TEXT,"
                    "status TEXT NOT NULL DEFAULT 'pending_upload',"
                    "created_at TEXT NOT NULL DEFAULT (datetime('now','+8 hours')),"
                    "updated_at TEXT NOT NULL DEFAULT (datetime('now','+8 hours')),"
                    "UNIQUE(delta_path, table_name, monitor_column)"
                    ")")) {
        *errorMessage = query.lastError().text();
        return false;
    }
    return true;
}

bool LocalDatabase::recordUpload(const UploadRequest &request, const QString &status, QString *errorMessage) {
    if (status != "converting") {
        QSqlQuery updateConverting(db_);
        updateConverting.prepare("UPDATE upload_records SET file_name=?, upload_path=?, file_size=?, file_mtime=?, file_hash=COALESCE(NULLIF(?, ''), file_hash), "
                                 "status=?, data_no=NULL, last_error_message=NULL, updated_at=datetime('now','+8 hours') "
                                 "WHERE device_id=? AND local_path=? AND status='converting'");
        updateConverting.addBindValue(request.fileName);
        updateConverting.addBindValue(request.uploadPath.trimmed().isEmpty() ? request.localPath : request.uploadPath);
        updateConverting.addBindValue(request.fileSize);
        updateConverting.addBindValue(request.fileMtime.toUTC().toString(Qt::ISODateWithMs));
        updateConverting.addBindValue(request.fileHash);
        updateConverting.addBindValue(status);
        updateConverting.addBindValue(request.deviceId);
        updateConverting.addBindValue(request.localPath);
        if (!updateConverting.exec()) {
            *errorMessage = updateConverting.lastError().text();
            return false;
        }
        if (updateConverting.numRowsAffected() > 0) {
            return true;
        }
    }

    QSqlQuery query(db_);
    query.prepare("INSERT INTO upload_records "
                  "(device_id, local_path, file_name, upload_path, file_size, file_mtime, file_hash, status, updated_at) "
                  "VALUES (?, ?, ?, ?, ?, ?, ?, ?, datetime('now','+8 hours')) "
                  "ON CONFLICT(device_id, local_path, file_size, file_mtime) WHERE batch_id IS NULL "
                  "DO UPDATE SET status=excluded.status, file_name=excluded.file_name, upload_path=excluded.upload_path, file_hash=excluded.file_hash, "
                  "last_error_message=NULL, updated_at=datetime('now','+8 hours')");
    bindRequest(&query, request);
    query.addBindValue(status);
    if (!query.exec()) {
        *errorMessage = query.lastError().text();
        return false;
    }
    return true;
}

bool LocalDatabase::recordAccessConverting(const UploadRequest &request, QString *errorMessage) {
    return recordUpload(request, "converting", errorMessage);
}

bool LocalDatabase::recordAccessDeltaUpload(const UploadRequest &request, const QString &status, QString *errorMessage) {
    QSqlQuery update(db_);
    update.prepare("UPDATE upload_records SET file_name=?, upload_path=?, file_size=?, file_mtime=?, file_hash=?, "
                   "status=?, data_no=NULL, last_error_message=NULL, updated_at=datetime('now','+8 hours') "
                   "WHERE device_id=? AND local_path=? AND status='converting'");
    update.addBindValue(request.fileName);
    update.addBindValue(request.uploadPath);
    update.addBindValue(request.fileSize);
    update.addBindValue(request.fileMtime.toUTC().toString(Qt::ISODateWithMs));
    update.addBindValue(request.fileHash);
    update.addBindValue(status);
    update.addBindValue(request.deviceId);
    update.addBindValue(request.localPath);
    if (!update.exec()) {
        *errorMessage = update.lastError().text();
        return false;
    }
    if (update.numRowsAffected() > 0) {
        return true;
    }
    return recordUpload(request, status, errorMessage);
}

bool LocalDatabase::markUploaded(const UploadRequest &request, const QString &dataNo, QString *errorMessage) {
    QSqlQuery query(db_);
    query.prepare("UPDATE upload_records SET status='uploaded', data_no=?, last_error_message=NULL, updated_at=datetime('now','+8 hours') "
                  "WHERE device_id=? AND local_path=? AND file_size=? AND file_mtime=? AND batch_id IS NULL");
    query.addBindValue(dataNo);
    query.addBindValue(request.deviceId);
    query.addBindValue(request.localPath);
    query.addBindValue(request.fileSize);
    query.addBindValue(request.fileMtime.toUTC().toString(Qt::ISODateWithMs));
    if (!query.exec()) {
        *errorMessage = query.lastError().text();
        return false;
    }
    const QString batchPath = request.uploadPath.trimmed().isEmpty() ? request.localPath : request.uploadPath;
    if (!markAccessBatchUploaded(batchPath, dataNo, errorMessage)) return false;
    return true;
}

bool LocalDatabase::markUploadFailed(const UploadRequest &request, const QString &message, QString *errorMessage) {
    QSqlQuery updateConverting(db_);
    updateConverting.prepare("UPDATE upload_records SET file_name=?, upload_path=?, file_size=?, file_mtime=?, file_hash=COALESCE(NULLIF(?, ''), file_hash), "
                             "status='upload_failed', retry_count=retry_count + 1, last_error_message=?, updated_at=datetime('now','+8 hours') "
                             "WHERE device_id=? AND local_path=? AND status='converting'");
    updateConverting.addBindValue(request.fileName);
    updateConverting.addBindValue(request.uploadPath.trimmed().isEmpty() ? request.localPath : request.uploadPath);
    updateConverting.addBindValue(request.fileSize);
    updateConverting.addBindValue(request.fileMtime.toUTC().toString(Qt::ISODateWithMs));
    updateConverting.addBindValue(request.fileHash);
    updateConverting.addBindValue(message.left(2000));
    updateConverting.addBindValue(request.deviceId);
    updateConverting.addBindValue(request.localPath);
    if (!updateConverting.exec()) {
        *errorMessage = updateConverting.lastError().text();
        return false;
    }
    if (updateConverting.numRowsAffected() > 0) {
        return true;
    }

    QSqlQuery query(db_);
    query.prepare("INSERT INTO upload_records "
                  "(device_id, local_path, file_name, upload_path, file_size, file_mtime, file_hash, status, retry_count, last_error_message, updated_at) "
                  "VALUES (?, ?, ?, ?, ?, ?, ?, 'upload_failed', 1, ?, datetime('now','+8 hours')) "
                  "ON CONFLICT(device_id, local_path, file_size, file_mtime) WHERE batch_id IS NULL "
                  "DO UPDATE SET status='upload_failed', retry_count=retry_count + 1, "
                  "file_name=excluded.file_name, upload_path=excluded.upload_path, "
                  "last_error_message=excluded.last_error_message, updated_at=datetime('now','+8 hours')");
    bindRequest(&query, request);
    query.addBindValue(message.left(2000));
    if (!query.exec()) {
        *errorMessage = query.lastError().text();
        return false;
    }
    return true;
}

bool LocalDatabase::resetUploadRetryCount(const UploadRequest &request, QString *errorMessage) {
    QSqlQuery query(db_);
    query.prepare("UPDATE upload_records SET retry_count=0, updated_at=datetime('now','+8 hours') "
                  "WHERE device_id=? AND local_path=? AND file_size=? AND file_mtime=? "
                  "AND batch_id IS NULL AND status='upload_failed'");
    query.addBindValue(request.deviceId);
    query.addBindValue(request.localPath);
    query.addBindValue(request.fileSize);
    query.addBindValue(request.fileMtime.toUTC().toString(Qt::ISODateWithMs));
    if (!query.exec()) {
        *errorMessage = query.lastError().text();
        return false;
    }
    return true;
}

bool LocalDatabase::markConversionFailed(const UploadRequest &request, const QString &message, QString *errorMessage) {
    QSqlQuery updateConverting(db_);
    updateConverting.prepare("UPDATE upload_records SET file_name=?, upload_path=?, file_size=?, file_mtime=?, file_hash=COALESCE(NULLIF(?, ''), file_hash), "
                             "status='conversion_failed', last_error_message=?, updated_at=datetime('now','+8 hours') "
                             "WHERE device_id=? AND local_path=? AND status='converting'");
    updateConverting.addBindValue(request.fileName);
    updateConverting.addBindValue(request.uploadPath.trimmed().isEmpty() ? request.localPath : request.uploadPath);
    updateConverting.addBindValue(request.fileSize);
    updateConverting.addBindValue(request.fileMtime.toUTC().toString(Qt::ISODateWithMs));
    updateConverting.addBindValue(request.fileHash.isNull() ? QString("") : request.fileHash);
    updateConverting.addBindValue(message.left(2000));
    updateConverting.addBindValue(request.deviceId);
    updateConverting.addBindValue(request.localPath);
    if (!updateConverting.exec()) {
        *errorMessage = updateConverting.lastError().text();
        return false;
    }
    if (updateConverting.numRowsAffected() > 0) {
        return true;
    }

    QSqlQuery query(db_);
    query.prepare("INSERT INTO upload_records "
                  "(device_id, local_path, file_name, upload_path, file_size, file_mtime, file_hash, status, retry_count, last_error_message, updated_at) "
                  "VALUES (?, ?, ?, ?, ?, ?, ?, 'conversion_failed', 0, ?, datetime('now','+8 hours')) "
                  "ON CONFLICT(device_id, local_path, file_size, file_mtime) WHERE batch_id IS NULL "
                  "DO UPDATE SET status='conversion_failed', file_name=excluded.file_name, upload_path=excluded.upload_path, "
                  "file_hash=COALESCE(NULLIF(excluded.file_hash, ''), upload_records.file_hash), "
                  "last_error_message=excluded.last_error_message, updated_at=datetime('now','+8 hours')");
    query.addBindValue(request.deviceId);
    query.addBindValue(request.localPath);
    query.addBindValue(request.fileName);
    query.addBindValue(request.uploadPath.trimmed().isEmpty() ? request.localPath : request.uploadPath);
    query.addBindValue(request.fileSize);
    query.addBindValue(request.fileMtime.toUTC().toString(Qt::ISODateWithMs));
    query.addBindValue(request.fileHash.isNull() ? QString("") : request.fileHash);
    query.addBindValue(message.left(2000));
    if (!query.exec()) {
        *errorMessage = query.lastError().text();
        return false;
    }
    return true;
}

bool LocalDatabase::accessCursor(int deviceId, const QString &accessFilePath, const QString &tableName, const QString &monitorColumn, AccessCursorState *state, QString *errorMessage) {
    QSqlQuery query(db_);
    query.prepare("SELECT last_cursor_value, pending_cursor_value, pending_data_no, status "
                  "FROM access_table_cursors WHERE device_id=? AND access_file_path=? AND table_name=? AND monitor_column=?");
    query.addBindValue(deviceId);
    query.addBindValue(accessFilePath);
    query.addBindValue(tableName);
    query.addBindValue(monitorColumn);
    if (!query.exec()) {
        *errorMessage = query.lastError().text();
        return false;
    }
    if (query.next() && state != nullptr) {
        state->lastCursorValue = query.value(0).toString();
        state->hasLastCursor = !query.value(0).isNull() && !state->lastCursorValue.isEmpty();
        state->pendingCursorValue = query.value(1).toString();
        state->pendingDataNo = query.value(2).toString();
        state->status = query.value(3).toString();
    }
    return true;
}

bool LocalDatabase::saveAccessSchemaCache(int deviceId, const QString &accessFilePath, const QString &tableName, const QString &schemaHash, const QString &columnsJson, QString *errorMessage) {
    QSqlQuery query(db_);
    query.prepare("INSERT INTO access_schema_cache "
                  "(device_id, access_file_path, table_name, schema_hash, columns_json, updated_at) "
                  "VALUES (?, ?, ?, ?, ?, datetime('now','+8 hours')) "
                  "ON CONFLICT(device_id, access_file_path, table_name) "
                  "DO UPDATE SET schema_hash=excluded.schema_hash, columns_json=excluded.columns_json, updated_at=datetime('now','+8 hours')");
    query.addBindValue(deviceId);
    query.addBindValue(accessFilePath);
    query.addBindValue(tableName);
    query.addBindValue(schemaHash);
    query.addBindValue(columnsJson);
    if (!query.exec()) {
        *errorMessage = query.lastError().text();
        return false;
    }
    return true;
}

bool LocalDatabase::accessSchemaCacheHash(int deviceId, const QString &accessFilePath, const QString &tableName, QString *schemaHash, bool *found, QString *errorMessage) {
    if (found != nullptr) {
        *found = false;
    }
    QSqlQuery query(db_);
    query.prepare("SELECT schema_hash FROM access_schema_cache "
                  "WHERE device_id=? AND access_file_path=? AND table_name=?");
    query.addBindValue(deviceId);
    query.addBindValue(accessFilePath);
    query.addBindValue(tableName);
    if (!query.exec()) {
        *errorMessage = query.lastError().text();
        return false;
    }
    if (query.next()) {
        if (found != nullptr) {
            *found = true;
        }
        if (schemaHash != nullptr) {
            *schemaHash = query.value(0).toString();
        }
    }
    return true;
}

bool LocalDatabase::filterUploadedSamples(int deviceId, const QString &accessFilePath, const QString &tableName, const QVector<LocalSampleCursor> &candidates, QVector<bool> *uploaded, QString *errorMessage) {
    if (uploaded != nullptr) {
        uploaded->fill(false, candidates.size());
    }
    constexpr int kChunkSize = 200;
    for (int offset = 0; offset < candidates.size(); offset += kChunkSize) {
        const int end = qMin(offset + kChunkSize, candidates.size());
        QStringList clauses;
        for (int index = offset; index < end; ++index) {
            clauses.append("(sample_time=? AND sample_id=?)");
        }
        QSqlQuery query(db_);
        query.prepare("SELECT sample_time, sample_id FROM access_uploaded_samples "
                      "WHERE device_id=? AND access_file_path=? AND table_name=? AND ("
                      + clauses.join(" OR ") + ")");
        query.addBindValue(deviceId);
        query.addBindValue(accessFilePath);
        query.addBindValue(tableName);
        for (int index = offset; index < end; ++index) {
            query.addBindValue(candidates[index].time);
            query.addBindValue(candidates[index].id);
        }
        if (!query.exec()) {
            *errorMessage = query.lastError().text();
            return false;
        }
        while (query.next()) {
            const QString time = query.value(0).toString();
            const qlonglong id = query.value(1).toLongLong();
            for (int index = offset; index < end; ++index) {
                if (candidates[index].time == time && candidates[index].id == id) {
                    if (uploaded != nullptr) {
                        (*uploaded)[index] = true;
                    }
                    break;
                }
            }
        }
    }
    return true;
}

bool LocalDatabase::abandonLocalParseBatch(qlonglong batchId, const QString &message, QString *errorMessage) {
    if (!db_.transaction()) {
        *errorMessage = db_.lastError().text();
        return false;
    }
    const auto fail = [&](const QString &text) {
        db_.rollback();
        *errorMessage = text;
        return false;
    };

    QSqlQuery batchQuery(db_);
    batchQuery.prepare("SELECT device_id, access_file_path, table_name, monitor_column "
                       "FROM access_capture_batches WHERE id=?");
    batchQuery.addBindValue(batchId);
    if (!batchQuery.exec()) {
        return fail(batchQuery.lastError().text());
    }
    if (!batchQuery.next()) {
        return fail(QString("local parse batch not found: %1").arg(batchId));
    }
    const int deviceId = batchQuery.value(0).toInt();
    const QString accessFilePath = batchQuery.value(1).toString();
    const QString tableName = batchQuery.value(2).toString();
    const QString monitorColumn = batchQuery.value(3).toString();

    QSqlQuery uploadQuery(db_);
    uploadQuery.prepare("UPDATE upload_records SET status='upload_failed', last_error_message=?, "
                        "updated_at=datetime('now','+8 hours') WHERE batch_id=?");
    uploadQuery.addBindValue(message.left(2000));
    uploadQuery.addBindValue(batchId);
    if (!uploadQuery.exec()) {
        return fail(uploadQuery.lastError().text());
    }

    QSqlQuery batchUpdate(db_);
    batchUpdate.prepare("UPDATE access_capture_batches SET status='upload_failed', "
                        "updated_at=datetime('now','+8 hours') WHERE id=?");
    batchUpdate.addBindValue(batchId);
    if (!batchUpdate.exec()) {
        return fail(batchUpdate.lastError().text());
    }

    QSqlQuery cursorQuery(db_);
    cursorQuery.prepare("UPDATE access_table_cursors SET pending_cursor_value=NULL, pending_data_no=NULL, "
                        "status='idle', updated_at=datetime('now','+8 hours') "
                        "WHERE device_id=? AND access_file_path=? AND table_name=? AND monitor_column=?");
    cursorQuery.addBindValue(deviceId);
    cursorQuery.addBindValue(accessFilePath);
    cursorQuery.addBindValue(tableName);
    cursorQuery.addBindValue(monitorColumn);
    if (!cursorQuery.exec()) {
        return fail(cursorQuery.lastError().text());
    }

    if (!db_.commit()) {
        const QString text = db_.lastError().text();
        db_.rollback();
        *errorMessage = text;
        return false;
    }
    return true;
}

bool LocalDatabase::setAccessCursor(int deviceId, const QString &accessFilePath, const QString &tableName, const QString &monitorColumn, const QString &cursorValue, QString *errorMessage) {
    QSqlQuery query(db_);
    query.prepare("INSERT INTO access_table_cursors "
                  "(device_id, access_file_path, table_name, monitor_column, last_cursor_value, pending_cursor_value, pending_data_no, status, updated_at) "
                  "VALUES (?, ?, ?, ?, ?, NULL, NULL, 'idle', datetime('now','+8 hours')) "
                  "ON CONFLICT(device_id, access_file_path, table_name, monitor_column) "
                  "DO UPDATE SET last_cursor_value=excluded.last_cursor_value, pending_cursor_value=NULL, pending_data_no=NULL, "
                  "status='idle', updated_at=datetime('now','+8 hours')");
    query.addBindValue(deviceId);
    query.addBindValue(accessFilePath);
    query.addBindValue(tableName);
    query.addBindValue(monitorColumn);
    query.addBindValue(cursorValue);
    if (!query.exec()) {
        *errorMessage = query.lastError().text();
        return false;
    }
    return true;
}

bool LocalDatabase::markAccessBatchPending(const QString &deltaPath, int deviceId, const QString &accessFilePath, const QString &tableName, const QString &monitorColumn, const QString &cursorFrom, const QString &cursorTo, QString *errorMessage) {
    QSqlQuery query(db_);
    query.prepare("INSERT INTO access_capture_batches "
                  "(delta_path, device_id, access_file_path, table_name, monitor_column, cursor_from, cursor_to, status, updated_at) "
                  "VALUES (?, ?, ?, ?, ?, ?, ?, 'pending_upload', datetime('now','+8 hours')) "
                  "ON CONFLICT(delta_path, table_name, monitor_column) DO UPDATE SET cursor_to=excluded.cursor_to, status='pending_upload', updated_at=datetime('now','+8 hours')");
    query.addBindValue(deltaPath);
    query.addBindValue(deviceId);
    query.addBindValue(accessFilePath);
    query.addBindValue(tableName);
    query.addBindValue(monitorColumn);
    query.addBindValue(cursorFrom);
    query.addBindValue(cursorTo);
    if (!query.exec()) {
        *errorMessage = query.lastError().text();
        return false;
    }
    QSqlQuery cursorQuery(db_);
    cursorQuery.prepare("INSERT INTO access_table_cursors "
                        "(device_id, access_file_path, table_name, monitor_column, last_cursor_value, pending_cursor_value, pending_data_no, status, updated_at) "
                        "VALUES (?, ?, ?, ?, ?, ?, NULL, 'pending_upload', datetime('now','+8 hours')) "
                        "ON CONFLICT(device_id, access_file_path, table_name, monitor_column) "
                        "DO UPDATE SET pending_cursor_value=excluded.pending_cursor_value, status='pending_upload', updated_at=datetime('now','+8 hours')");
    cursorQuery.addBindValue(deviceId);
    cursorQuery.addBindValue(accessFilePath);
    cursorQuery.addBindValue(tableName);
    cursorQuery.addBindValue(monitorColumn);
    cursorQuery.addBindValue(cursorFrom.isEmpty() ? QVariant() : QVariant(cursorFrom));
    cursorQuery.addBindValue(cursorTo);
    if (!cursorQuery.exec()) {
        *errorMessage = cursorQuery.lastError().text();
        return false;
    }
    return true;
}

bool LocalDatabase::markAccessBatchUploaded(const QString &deltaPath, const QString &dataNo, QString *errorMessage) {
    QSqlQuery query(db_);
    query.prepare("UPDATE access_capture_batches SET data_no=?, status='uploaded', updated_at=datetime('now','+8 hours') "
                  "WHERE delta_path=? AND status='pending_upload'");
    query.addBindValue(dataNo);
    query.addBindValue(deltaPath);
    if (!query.exec()) {
        *errorMessage = query.lastError().text();
        return false;
    }

    QSqlQuery cursorQuery(db_);
    cursorQuery.prepare("UPDATE access_table_cursors SET pending_cursor_value=("
                        "SELECT b.cursor_to FROM access_capture_batches b WHERE b.delta_path=? "
                        "AND b.device_id=access_table_cursors.device_id "
                        "AND b.access_file_path=access_table_cursors.access_file_path "
                        "AND b.table_name=access_table_cursors.table_name "
                        "AND b.monitor_column=access_table_cursors.monitor_column), "
                        "pending_data_no=?, status='uploaded', updated_at=datetime('now','+8 hours') "
                        "WHERE EXISTS (SELECT 1 FROM access_capture_batches b WHERE b.delta_path=? "
                        "AND b.device_id=access_table_cursors.device_id "
                        "AND b.access_file_path=access_table_cursors.access_file_path "
                        "AND b.table_name=access_table_cursors.table_name "
                        "AND b.monitor_column=access_table_cursors.monitor_column)");
    cursorQuery.addBindValue(deltaPath);
    cursorQuery.addBindValue(dataNo);
    cursorQuery.addBindValue(deltaPath);
    if (!cursorQuery.exec()) {
        *errorMessage = cursorQuery.lastError().text();
        return false;
    }
    return true;
}

bool LocalDatabase::beginLocalParseBatch(const UploadRequest &request,
                                         const QString &tableName,
                                         const QString &monitorColumn,
                                         const QString &cursorFrom,
                                         const QString &cursorTo,
                                         qlonglong *batchId,
                                         QString *errorMessage) {
    if (batchId != nullptr) {
        *batchId = 0;
    }
    if (!db_.transaction()) {
        *errorMessage = db_.lastError().text();
        return false;
    }
    const auto fail = [&](const QString &message) {
        db_.rollback();
        *errorMessage = message;
        return false;
    };

    QSqlQuery batchQuery(db_);
    batchQuery.prepare("INSERT INTO access_capture_batches "
                       "(delta_path, device_id, access_file_path, table_name, monitor_column, cursor_from, cursor_to, status, updated_at) "
                       "VALUES (?, ?, ?, ?, ?, ?, ?, 'pending_upload', datetime('now','+8 hours'))");
    // access_capture_batches has UNIQUE(delta_path, table_name, monitor_column);
    // a result path must therefore be per-batch. Never fall back to the source
    // path, which repeats for every table and every round.
    const QString deltaPath = request.uploadPath.trimmed().isEmpty()
        ? QString("local-parse://%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces))
        : request.uploadPath;
    batchQuery.addBindValue(deltaPath);
    batchQuery.addBindValue(request.deviceId);
    batchQuery.addBindValue(request.localPath);
    batchQuery.addBindValue(tableName);
    batchQuery.addBindValue(monitorColumn);
    batchQuery.addBindValue(cursorFrom.isEmpty() ? QVariant() : QVariant(cursorFrom));
    batchQuery.addBindValue(cursorTo);
    if (!batchQuery.exec()) {
        return fail(batchQuery.lastError().text());
    }
    const qlonglong newBatchId = batchQuery.lastInsertId().toLongLong();
    if (newBatchId <= 0) {
        return fail("cannot resolve local parse batch id");
    }

    QSqlQuery uploadQuery(db_);
    uploadQuery.prepare("INSERT INTO upload_records "
                        "(device_id, local_path, file_name, upload_path, file_size, file_mtime, file_hash, status, table_name, batch_id, updated_at) "
                        "VALUES (?, ?, ?, ?, ?, ?, ?, 'uploading', ?, ?, datetime('now','+8 hours'))");
    bindRequest(&uploadQuery, request);
    uploadQuery.addBindValue(tableName);
    uploadQuery.addBindValue(newBatchId);
    if (!uploadQuery.exec()) {
        return fail(uploadQuery.lastError().text());
    }

    QSqlQuery cursorQuery(db_);
    cursorQuery.prepare("INSERT INTO access_table_cursors "
                        "(device_id, access_file_path, table_name, monitor_column, last_cursor_value, pending_cursor_value, pending_data_no, status, updated_at) "
                        "VALUES (?, ?, ?, ?, ?, ?, NULL, 'pending_upload', datetime('now','+8 hours')) "
                        "ON CONFLICT(device_id, access_file_path, table_name, monitor_column) "
                        "DO UPDATE SET pending_cursor_value=excluded.pending_cursor_value, status='pending_upload', updated_at=datetime('now','+8 hours')");
    cursorQuery.addBindValue(request.deviceId);
    cursorQuery.addBindValue(request.localPath);
    cursorQuery.addBindValue(tableName);
    cursorQuery.addBindValue(monitorColumn);
    cursorQuery.addBindValue(cursorFrom.isEmpty() ? QVariant() : QVariant(cursorFrom));
    cursorQuery.addBindValue(cursorTo);
    if (!cursorQuery.exec()) {
        return fail(cursorQuery.lastError().text());
    }

    if (!db_.commit()) {
        const QString message = db_.lastError().text();
        db_.rollback();
        *errorMessage = message;
        return false;
    }
    if (batchId != nullptr) {
        *batchId = newBatchId;
    }
    return true;
}

bool LocalDatabase::finishLocalParseBatch(qlonglong batchId,
                                          const QString &dataNo,
                                          const QString &fileHash,
                                          const QVector<LocalSampleCursor> &samples,
                                          QString *errorMessage) {
    if (!db_.transaction()) {
        *errorMessage = db_.lastError().text();
        return false;
    }
    const auto fail = [&](const QString &message) {
        db_.rollback();
        *errorMessage = message;
        return false;
    };

    QSqlQuery batchQuery(db_);
    batchQuery.prepare("SELECT device_id, access_file_path, table_name, monitor_column, cursor_to "
                       "FROM access_capture_batches WHERE id=? AND status='pending_upload'");
    batchQuery.addBindValue(batchId);
    if (!batchQuery.exec()) {
        return fail(batchQuery.lastError().text());
    }
    if (!batchQuery.next()) {
        return fail(QString("local parse batch is not pending: %1").arg(batchId));
    }
    const int deviceId = batchQuery.value(0).toInt();
    const QString accessFilePath = batchQuery.value(1).toString();
    const QString tableName = batchQuery.value(2).toString();
    const QString monitorColumn = batchQuery.value(3).toString();
    const QString cursorTo = batchQuery.value(4).toString();

    QSqlQuery uploadQuery(db_);
    uploadQuery.prepare("UPDATE upload_records SET status='parse_success', data_no=?, last_error_message=NULL, "
                        "updated_at=datetime('now','+8 hours') WHERE batch_id=? AND status IN ('uploading', 'upload_failed')");
    uploadQuery.addBindValue(dataNo);
    uploadQuery.addBindValue(batchId);
    if (!uploadQuery.exec()) {
        return fail(uploadQuery.lastError().text());
    }
    if (uploadQuery.numRowsAffected() == 0) {
        return fail(QString("local parse upload record is missing: batch=%1").arg(batchId));
    }

    QSqlQuery doneQuery(db_);
    doneQuery.prepare("UPDATE access_capture_batches SET data_no=?, status='parse_success', "
                      "updated_at=datetime('now','+8 hours') WHERE id=? AND status='pending_upload'");
    doneQuery.addBindValue(dataNo);
    doneQuery.addBindValue(batchId);
    if (!doneQuery.exec()) {
        return fail(doneQuery.lastError().text());
    }

    if (!applyAccessCursorAdvance(deviceId, accessFilePath, tableName, monitorColumn, cursorTo, errorMessage)) {
        db_.rollback();
        return false;
    }

    for (const LocalSampleCursor &sample : samples) {
        QSqlQuery sampleQuery(db_);
        sampleQuery.prepare("INSERT OR IGNORE INTO access_uploaded_samples "
                            "(device_id, access_file_path, table_name, sample_time, sample_id, data_no, file_hash) "
                            "VALUES (?, ?, ?, ?, ?, ?, ?)");
        sampleQuery.addBindValue(deviceId);
        sampleQuery.addBindValue(accessFilePath);
        sampleQuery.addBindValue(tableName);
        sampleQuery.addBindValue(sample.time);
        sampleQuery.addBindValue(sample.id);
        sampleQuery.addBindValue(dataNo);
        sampleQuery.addBindValue(fileHash);
        if (!sampleQuery.exec()) {
            return fail(sampleQuery.lastError().text());
        }
    }

    if (!db_.commit()) {
        const QString message = db_.lastError().text();
        db_.rollback();
        *errorMessage = message;
        return false;
    }
    return true;
}

bool LocalDatabase::recordLocalSkippedBatch(const QString &resultPath,
                                            int deviceId,
                                            const QString &accessFilePath,
                                            const QString &tableName,
                                            const QString &monitorColumn,
                                            const QString &cursorFrom,
                                            const QString &cursorTo,
                                            QString *errorMessage) {
    if (!db_.transaction()) {
        *errorMessage = db_.lastError().text();
        return false;
    }
    const auto fail = [&](const QString &message) {
        db_.rollback();
        *errorMessage = message;
        return false;
    };

    QSqlQuery batchQuery(db_);
    batchQuery.prepare("INSERT INTO access_capture_batches "
                       "(delta_path, device_id, access_file_path, table_name, monitor_column, cursor_from, cursor_to, status, updated_at) "
                       "VALUES (?, ?, ?, ?, ?, ?, ?, 'skipped', datetime('now','+8 hours'))");
    batchQuery.addBindValue(resultPath);
    batchQuery.addBindValue(deviceId);
    batchQuery.addBindValue(accessFilePath);
    batchQuery.addBindValue(tableName);
    batchQuery.addBindValue(monitorColumn);
    batchQuery.addBindValue(cursorFrom.isEmpty() ? QVariant() : QVariant(cursorFrom));
    batchQuery.addBindValue(cursorTo);
    if (!batchQuery.exec()) {
        return fail(batchQuery.lastError().text());
    }

    if (!applyAccessCursorAdvance(deviceId, accessFilePath, tableName, monitorColumn, cursorTo, errorMessage)) {
        db_.rollback();
        return false;
    }

    if (!db_.commit()) {
        const QString message = db_.lastError().text();
        db_.rollback();
        *errorMessage = message;
        return false;
    }
    return true;
}

bool LocalDatabase::markLocalParseBatchFailed(qlonglong batchId, const QString &message, QString *errorMessage) {
    QSqlQuery query(db_);
    query.prepare("UPDATE upload_records SET status='upload_failed', retry_count=retry_count + 1, "
                  "last_error_message=?, updated_at=datetime('now','+8 hours') "
                  "WHERE batch_id=? AND status='uploading'");
    query.addBindValue(message.left(2000));
    query.addBindValue(batchId);
    if (!query.exec()) {
        *errorMessage = query.lastError().text();
        return false;
    }
    return true;
}

bool LocalDatabase::applyAccessCursorAdvance(int deviceId,
                                             const QString &accessFilePath,
                                             const QString &tableName,
                                             const QString &monitorColumn,
                                             const QString &cursorTo,
                                             QString *errorMessage) {
    QSqlQuery readQuery(db_);
    readQuery.prepare("SELECT last_cursor_value FROM access_table_cursors "
                      "WHERE device_id=? AND access_file_path=? AND table_name=? AND monitor_column=?");
    readQuery.addBindValue(deviceId);
    readQuery.addBindValue(accessFilePath);
    readQuery.addBindValue(tableName);
    readQuery.addBindValue(monitorColumn);
    if (!readQuery.exec()) {
        *errorMessage = readQuery.lastError().text();
        return false;
    }
    const QString current = readQuery.next() ? readQuery.value(0).toString() : QString();

    int compare = 0;
    if (!compareCursorValues(cursorTo, current, &compare)) {
        *errorMessage = "invalid composite cursor: " + cursorTo;
        return false;
    }
    const QVariant nextValue = compare > 0 ? QVariant(cursorTo)
                                           : (current.isEmpty() ? QVariant() : QVariant(current));

    QSqlQuery updateQuery(db_);
    updateQuery.prepare("INSERT INTO access_table_cursors "
                        "(device_id, access_file_path, table_name, monitor_column, last_cursor_value, pending_cursor_value, pending_data_no, status, updated_at) "
                        "VALUES (?, ?, ?, ?, ?, NULL, NULL, 'idle', datetime('now','+8 hours')) "
                        "ON CONFLICT(device_id, access_file_path, table_name, monitor_column) "
                        "DO UPDATE SET last_cursor_value=excluded.last_cursor_value, pending_cursor_value=NULL, "
                        "pending_data_no=NULL, status='idle', updated_at=datetime('now','+8 hours')");
    updateQuery.addBindValue(deviceId);
    updateQuery.addBindValue(accessFilePath);
    updateQuery.addBindValue(tableName);
    updateQuery.addBindValue(monitorColumn);
    updateQuery.addBindValue(nextValue);
    if (!updateQuery.exec()) {
        *errorMessage = updateQuery.lastError().text();
        return false;
    }
    return true;
}

bool LocalDatabase::compareCursorValues(const QString &candidate, const QString &current, int *result) const {
    if (result != nullptr) {
        *result = 0;
    }
    const auto parse = [](const QString &value, QString *time, qlonglong *id) {
        const QJsonDocument document = QJsonDocument::fromJson(value.toUtf8());
        if (document.isObject()) {
            const QJsonObject object = document.object();
            const QJsonValue timeValue = object.value("time");
            const QJsonValue idValue = object.value("id");
            if (timeValue.isString() && idValue.isDouble()) {
                *time = timeValue.toString();
                *id = static_cast<qlonglong>(idValue.toDouble());
                return true;
            }
        }
        // Legacy cursor: a bare 19-character time string.
        *time = value;
        *id = 0;
        return !value.isEmpty();
    };
    if (current.isEmpty()) {
        if (result != nullptr) {
            *result = candidate.isEmpty() ? 0 : 1;
        }
        return true;
    }
    if (candidate.isEmpty()) {
        if (result != nullptr) {
            *result = -1;
        }
        return true;
    }

    QString candidateTime;
    QString currentTime;
    qlonglong candidateId = 0;
    qlonglong currentId = 0;
    if (!parse(candidate, &candidateTime, &candidateId) || !parse(current, &currentTime, &currentId)) {
        return false;
    }
    const int timeCompare = QString::compare(candidateTime, currentTime, Qt::CaseSensitive);
    if (timeCompare != 0) {
        if (result != nullptr) {
            *result = timeCompare;
        }
        return true;
    }
    if (result != nullptr) {
        *result = candidateId == currentId ? 0 : (candidateId > currentId ? 1 : -1);
    }
    return true;
}

bool LocalDatabase::markTaskResult(const QJsonObject &payload, QString *errorMessage) {
    const QString dataNo = payload.value("dataNo").toString();
    if (dataNo.isEmpty()) {
        return true;
    }
    const QString remoteStatus = payload.value("status").toString();
    const QString localStatus = remoteStatus == "success" ? "parse_success" : "parse_failed";
    const QString error = payload.value("errorMessage").toString();

    QSqlQuery query(db_);
    query.prepare("UPDATE upload_records SET status=?, last_error_message=?, updated_at=datetime('now','+8 hours') WHERE data_no=?");
    query.addBindValue(localStatus);
    query.addBindValue(error);
    query.addBindValue(dataNo);
    if (!query.exec()) {
        *errorMessage = query.lastError().text();
        return false;
    }
    if (localStatus == "parse_success") {
        QSqlQuery batchQuery(db_);
        batchQuery.prepare("SELECT device_id, access_file_path, table_name, monitor_column, cursor_to "
                           "FROM access_capture_batches WHERE data_no=? AND status='uploaded'");
        batchQuery.addBindValue(dataNo);
        if (!batchQuery.exec()) {
            *errorMessage = batchQuery.lastError().text();
            return false;
        }
        while (batchQuery.next()) {
            QSqlQuery cursorQuery(db_);
            cursorQuery.prepare("INSERT INTO access_table_cursors "
                                "(device_id, access_file_path, table_name, monitor_column, last_cursor_value, pending_cursor_value, pending_data_no, status, updated_at) "
                                "VALUES (?, ?, ?, ?, ?, NULL, NULL, 'idle', datetime('now','+8 hours')) "
                                "ON CONFLICT(device_id, access_file_path, table_name, monitor_column) "
                                "DO UPDATE SET last_cursor_value=excluded.last_cursor_value, pending_cursor_value=NULL, "
                                "pending_data_no=NULL, status='idle', updated_at=datetime('now','+8 hours')");
            cursorQuery.addBindValue(batchQuery.value(0));
            cursorQuery.addBindValue(batchQuery.value(1));
            cursorQuery.addBindValue(batchQuery.value(2));
            cursorQuery.addBindValue(batchQuery.value(3));
            cursorQuery.addBindValue(batchQuery.value(4));
            if (!cursorQuery.exec()) {
                *errorMessage = cursorQuery.lastError().text();
                return false;
            }
        }
        QSqlQuery doneQuery(db_);
        doneQuery.prepare("UPDATE access_capture_batches SET status='parse_success', updated_at=datetime('now','+8 hours') WHERE data_no=?");
        doneQuery.addBindValue(dataNo);
        if (!doneQuery.exec()) {
            *errorMessage = doneQuery.lastError().text();
            return false;
        }
    } else if (localStatus == "parse_failed") {
        QSqlQuery failedQuery(db_);
        failedQuery.prepare("UPDATE access_capture_batches SET status='parse_failed', updated_at=datetime('now','+8 hours') WHERE data_no=?");
        failedQuery.addBindValue(dataNo);
        if (!failedQuery.exec()) {
            *errorMessage = failedQuery.lastError().text();
            return false;
        }

        QSqlQuery cursorQuery(db_);
        cursorQuery.prepare("UPDATE access_table_cursors SET pending_cursor_value=NULL, pending_data_no=NULL, status='idle', updated_at=datetime('now','+8 hours') "
                            "WHERE pending_data_no=?");
        cursorQuery.addBindValue(dataNo);
        if (!cursorQuery.exec()) {
            *errorMessage = cursorQuery.lastError().text();
            return false;
        }
    }
    return true;
}

int LocalDatabase::recoverInterruptedUploads(QString *errorMessage) {
    QSqlQuery query(db_);
    if (!query.exec("UPDATE upload_records SET status='upload_failed', retry_count=retry_count + 1, "
                    "last_error_message='upload interrupted before workstation restart', updated_at=datetime('now','+8 hours') "
                    "WHERE status='uploading'")) {
        *errorMessage = query.lastError().text();
        return -1;
    }
    return query.numRowsAffected();
}

QVector<StoredUpload> LocalDatabase::pendingLocalParseUploads(int limit, QString *errorMessage) {
    return queryUploads("WHERE batch_id IS NOT NULL AND status IN ('uploading', 'upload_failed')",
                        "ORDER BY id ASC", limit, errorMessage);
}

QVector<StoredUpload> LocalDatabase::retryableUploads(int limit, int maxRetries, QString *errorMessage) {
    // P1.1 rows (batch_id NOT NULL) are retried by the local parse scheduler,
    // never by the legacy /files/upload retry loop. retry_count counts failed
    // attempts including the initial upload, so allowing retries while
    // retry_count <= maxRetries gives maxRetries automatic retries after the
    // first failure. Exhausted rows stay failed until manually retried.
    return queryUploads("WHERE status='upload_failed' AND batch_id IS NULL AND retry_count <= ?",
                        "ORDER BY updated_at ASC, id ASC", limit, errorMessage, {maxRetries});
}

QVector<StoredUpload> LocalDatabase::pendingParseUploads(int limit, QString *errorMessage) {
    return queryUploads("WHERE status='uploaded' AND data_no IS NOT NULL AND data_no != '' AND batch_id IS NULL", "ORDER BY updated_at ASC, id ASC", limit, errorMessage);
}

QVector<StoredUpload> LocalDatabase::recentUploads(int limit, QString *errorMessage) {
    return queryUploads(QString(), "ORDER BY updated_at DESC, id DESC", limit, errorMessage);
}

bool LocalDatabase::uploadByDataNo(const QString &dataNo, StoredUpload *upload, QString *errorMessage) {
    if (dataNo.trimmed().isEmpty()) {
        *errorMessage = "dataNo is empty";
        return false;
    }
    const QVector<StoredUpload> uploads = queryUploads("WHERE data_no = ?", "ORDER BY updated_at DESC, id DESC", 1, errorMessage, {dataNo});
    if (!errorMessage->isEmpty()) {
        return false;
    }
    if (uploads.isEmpty()) {
        *errorMessage = "upload record not found: " + dataNo;
        return false;
    }
    if (upload != nullptr) {
        *upload = uploads.first();
    }
    return true;
}

int LocalDatabase::clearFailedUploads(QString *errorMessage) {
    QSqlQuery query(db_);
    if (!query.exec("DELETE FROM upload_records WHERE status IN ('upload_failed', 'parse_failed', 'conversion_failed') "
                    "AND batch_id IS NULL")) {
        *errorMessage = query.lastError().text();
        return -1;
    }
    return query.numRowsAffected();
}

bool LocalDatabase::resetLocalParseState(QString *errorMessage) {
    if (!db_.transaction()) {
        *errorMessage = db_.lastError().text();
        return false;
    }
    const QStringList statements = {
        "DELETE FROM upload_records",
        "DELETE FROM access_capture_batches",
        "DELETE FROM access_table_cursors",
        "DELETE FROM access_schema_cache",
    };
    for (const QString &statement : statements) {
        QSqlQuery query(db_);
        if (!query.exec(statement)) {
            const QString message = query.lastError().text();
            db_.rollback();
            *errorMessage = message;
            return false;
        }
    }
    if (!db_.commit()) {
        const QString message = db_.lastError().text();
        db_.rollback();
        *errorMessage = message;
        return false;
    }
    return true;
}

bool LocalDatabase::setLocalParsePaused(int deviceId, bool paused, const QString &reason, QString *errorMessage) {
    QSqlQuery query(db_);
    if (paused) {
        query.prepare("INSERT INTO local_parse_pauses (device_id, reason, updated_at) VALUES (?, ?, datetime('now','+8 hours')) "
                      "ON CONFLICT(device_id) DO UPDATE SET reason=excluded.reason, updated_at=excluded.updated_at");
        query.addBindValue(deviceId);
        query.addBindValue(reason);
    } else {
        query.prepare("DELETE FROM local_parse_pauses WHERE device_id=?");
        query.addBindValue(deviceId);
    }
    if (!query.exec()) {
        *errorMessage = query.lastError().text();
        return false;
    }
    return true;
}

bool LocalDatabase::localParsePausedDevices(QSet<int> *deviceIds, QString *errorMessage) {
    deviceIds->clear();
    QSqlQuery query(db_);
    if (!query.exec("SELECT device_id FROM local_parse_pauses")) {
        *errorMessage = query.lastError().text();
        return false;
    }
    while (query.next()) {
        deviceIds->insert(query.value(0).toInt());
    }
    return true;
}

bool LocalDatabase::unfinishedLocalParseDevices(QSet<int> *deviceIds, QString *errorMessage) {
    deviceIds->clear();
    QSqlQuery query(db_);
    // Access capture batches are only "done" once the success/skipped
    // transaction has committed; an uploaded-but-unfinished batch still needs
    // manual reconciliation before its config may change (doc §1.6.5).
    if (!query.exec("SELECT DISTINCT device_id FROM access_capture_batches "
                    "WHERE status IN ('pending_upload', 'uploaded') "
                    "UNION SELECT DISTINCT device_id FROM upload_records "
                    "WHERE batch_id IS NOT NULL AND status IN ('uploading', 'pending_upload', 'uploaded')")) {
        *errorMessage = query.lastError().text();
        return false;
    }
    while (query.next()) {
        deviceIds->insert(query.value(0).toInt());
    }
    return true;
}

QVector<StoredUpload> LocalDatabase::queryUploads(const QString &whereClause, const QString &orderBy, int limit, QString *errorMessage, const QVariantList &whereValues) {
    QVector<StoredUpload> uploads;
    QSqlQuery query(db_);
    query.prepare("SELECT device_id, local_path, file_name, file_size, file_mtime, file_hash, "
                  "status, retry_count, last_error_message, data_no, updated_at, upload_path, "
                  "table_name, batch_id "
                  "FROM upload_records " + whereClause + " " + orderBy + " LIMIT ?");
    for (const QVariant &value : whereValues) {
        query.addBindValue(value);
    }
    query.addBindValue(limit);
    if (!query.exec()) {
        *errorMessage = query.lastError().text();
        return uploads;
    }
    while (query.next()) {
        StoredUpload upload;
        upload.request.deviceId = query.value(0).toInt();
        upload.request.localPath = query.value(1).toString();
        upload.request.fileName = query.value(2).toString();
        upload.request.fileSize = query.value(3).toLongLong();
        upload.request.fileMtime = QDateTime::fromString(query.value(4).toString(), Qt::ISODateWithMs);
        upload.request.fileHash = query.value(5).toString();
        upload.status = query.value(6).toString();
        upload.retryCount = query.value(7).toInt();
        upload.lastErrorMessage = query.value(8).toString();
        upload.dataNo = query.value(9).toString();
        upload.updatedAt = query.value(10).toString();
        upload.request.uploadPath = query.value(11).toString();
        upload.tableName = query.value(12).toString();
        upload.batchId = query.value(13).toLongLong();
        uploads.append(upload);
    }
    return uploads;
}

bool LocalDatabase::ensureUploadRecordIndexes(QString *errorMessage) {
    QSqlQuery query(db_);
    if (!query.exec("SELECT sql FROM sqlite_master WHERE type='index' AND name='idx_upload_records_file'")) {
        *errorMessage = query.lastError().text();
        return false;
    }
    const QString existingSql = query.next() ? query.value(0).toString() : QString();
    // Legacy databases may carry the old non-partial unique index. It cannot
    // serve the `ON CONFLICT(...) WHERE batch_id IS NULL` target, so rebuild
    // it as a partial index. P1.1 rows keep batch_id NOT NULL and are keyed by
    // idx_upload_records_batch instead.
    if (!existingSql.isEmpty() && !existingSql.contains("batch_id IS NULL", Qt::CaseInsensitive)) {
        if (!query.exec("DROP INDEX idx_upload_records_file")) {
            *errorMessage = query.lastError().text();
            return false;
        }
    }
    if (!query.exec("CREATE UNIQUE INDEX IF NOT EXISTS idx_upload_records_file "
                    "ON upload_records(device_id, local_path, file_size, file_mtime) "
                    "WHERE batch_id IS NULL")) {
        *errorMessage = query.lastError().text();
        return false;
    }
    if (!query.exec("CREATE UNIQUE INDEX IF NOT EXISTS idx_upload_records_batch "
                    "ON upload_records(device_id, local_path, table_name, batch_id) "
                    "WHERE batch_id IS NOT NULL")) {
        *errorMessage = query.lastError().text();
        return false;
    }
    return true;
}

bool LocalDatabase::ensureColumn(const QString &name, const QString &definition, QString *errorMessage) {
    QSqlQuery query(db_);
    if (!query.exec("PRAGMA table_info(upload_records)")) {
        *errorMessage = query.lastError().text();
        return false;
    }
    while (query.next()) {
        if (query.value("name").toString() == name) {
            return true;
        }
    }
    if (!query.exec(definition)) {
        *errorMessage = query.lastError().text();
        return false;
    }
    return true;
}

void LocalDatabase::bindRequest(QSqlQuery *query, const UploadRequest &request) {
    query->addBindValue(request.deviceId);
    query->addBindValue(request.localPath);
    query->addBindValue(request.fileName);
    query->addBindValue(request.uploadPath.trimmed().isEmpty() ? request.localPath : request.uploadPath);
    query->addBindValue(request.fileSize);
    query->addBindValue(request.fileMtime.toUTC().toString(Qt::ISODateWithMs));
    query->addBindValue(request.fileHash);
}
