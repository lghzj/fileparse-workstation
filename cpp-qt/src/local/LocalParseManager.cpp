#include "LocalParseManager.h"

#include "local/LocalPluginRunner.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QHttpMultiPart>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaType>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlField>
#include <QSqlQuery>
#include <QSqlRecord>
#include <QStandardPaths>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <QUrlQuery>

namespace {

constexpr int kMaxBatchesPerRound = 100;
constexpr int kMaxFilesPerScan = 1000;
constexpr int kUploadAttempts = 3;
constexpr int kUploadTimeoutMs = 60000;
constexpr int kExtractTimeoutMs = 30000;

QString sha256Bytes(const QByteArray &bytes) {
    return "sha256:" + QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

QString sqlFieldTypeName(const QSqlField &field) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    const char *name = field.metaType().name();
#else
    // Qt 5 describes SQL columns with QVariant::Type and only exposes metaType() in Qt 6.
    const char *name = QMetaType::typeName(static_cast<int>(field.type()));
#endif
    return name != nullptr ? QString::fromLatin1(name) : QString();
}

bool sha256File(const QString &path, QString *hash, QString *errorMessage) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        *errorMessage = QString("无法读取文件: %1").arg(path);
        return false;
    }
    QCryptographicHash hasher(QCryptographicHash::Sha256);
    if (!hasher.addData(&file)) {
        *errorMessage = QString("计算文件哈希失败: %1").arg(path);
        return false;
    }
    file.close();
    if (hash != nullptr) {
        *hash = "sha256:" + QString::fromLatin1(hasher.result().toHex());
    }
    return true;
}

bool isTimeColumnType(const QString &typeName) {
    return typeName == "QDateTime" || typeName == "QDate" || typeName == "QTime" || typeName == "QString";
}

bool isIntegerColumnType(const QString &typeName) {
    return typeName == "int" || typeName == "qlonglong" || typeName == "uint"
        || typeName == "qulonglong" || typeName == "short" || typeName == "ushort"
        || typeName == "long" || typeName == "ulong";
}

QString bracketName(QString name) {
    name.replace(']', "]]");
    return "[" + name + "]";
}

bool openAccessDatabase(const QString &path, QSqlDatabase *database, QString *errorMessage) {
    if (!QSqlDatabase::isDriverAvailable("QODBC")) {
        *errorMessage = "当前系统没有 QODBC 驱动，无法读取 Access 文件（需要 Windows + Access ODBC 驱动）";
        return false;
    }
    const QString nativePath = QDir::toNativeSeparators(path);
    const QStringList connectionStrings = {
        QString("DRIVER={Microsoft Access Driver (*.mdb, *.accdb)};DBQ=%1;").arg(nativePath),
        QString("DRIVER={Microsoft Access Driver (*.mdb)};DBQ=%1;").arg(nativePath),
    };
    QString lastError;
    for (const QString &connectionString : connectionStrings) {
        const QString connectionName = QString("local-parse-snapshot-%1")
                                           .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        QSqlDatabase candidate = QSqlDatabase::addDatabase("QODBC", connectionName);
        candidate.setDatabaseName(connectionString);
        candidate.setConnectOptions("SQL_ATTR_LOGIN_TIMEOUT=5");
        if (candidate.open()) {
            *database = candidate;
            return true;
        }
        lastError = candidate.lastError().text();
        candidate = QSqlDatabase();
        QSqlDatabase::removeDatabase(connectionName);
    }
    *errorMessage = "无法打开 Access 文件: " + lastError;
    return false;
}

void closeAccessDatabase(QSqlDatabase *database) {
    if (!database->isValid()) {
        return;
    }
    const QString connectionName = database->connectionName();
    database->close();
    *database = QSqlDatabase();
    QSqlDatabase::removeDatabase(connectionName);
}

QString sanitizePathPart(QString value) {
    value.replace(QRegularExpression("[^0-9A-Za-z._-]"), "_");
    if (value.size() > 80) {
        value = value.left(80);
    }
    return value;
}

}  // namespace

LocalParseManager::LocalParseManager(QObject *parent) : QObject(parent) {}

LocalParseManager::~LocalParseManager() = default;

void LocalParseManager::setSettings(const WorkstationSettings &settings) {
    settings_ = settings;
}

void LocalParseManager::setRuntimeConfig(const RuntimeConfig &config) {
    config_ = config;
}

void LocalParseManager::start() {
    started_ = true;
    stopRequested_ = false;

    QString errorMessage;
    if (!ensureDatabase(&errorMessage)) {
        emit logMessage("本地解析: 本地数据库不可用 - " + errorMessage);
        return;
    }
    reloadPausedDevices();
    if (!ensureRunner(&errorMessage)) {
        emit logMessage("本地解析: 运行器初始化失败 - " + errorMessage);
        return;
    }
    if (!ensurePython(&errorMessage)) {
        emit logMessage("本地解析: " + errorMessage);
    } else {
        emit logMessage("本地解析使用 Python: " + pythonExecutable_);
    }

    precheckPlugins();
    recoverPendingBatches();
    scanStartupFiles();
    processQueue();
}

void LocalParseManager::stop() {
    stopRequested_ = true;
    queueDevices_.clear();
    queuePaths_.clear();
    queueKeys_.clear();
}

void LocalParseManager::shutdown() {
    stop();
    started_ = false;
    database_.close();
    delete networkManager_;
    networkManager_ = nullptr;
}

void LocalParseManager::enqueueFile(const DeviceConfig &device, const QString &path) {
    if (enqueueInternal(device, path)) {
        processQueue();
    }
}

bool LocalParseManager::enqueueInternal(const DeviceConfig &device, const QString &path) {
    if (!started_ || stopRequested_ || !device.enabled || !device.localParseMode) {
        return false;
    }
    if (isPaused(device.deviceId)) {
        return false;
    }
    const QFileInfo info(path);
    if (!info.exists() || !info.isFile()) {
        return false;
    }
    const QString absolutePath = info.absoluteFilePath();
    const QString key = QString("%1|%2").arg(device.deviceId).arg(absolutePath);
    if (queueKeys_.contains(key)) {
        return false;
    }
    queueKeys_.insert(key);
    queueDevices_.enqueue(device);
    queuePaths_.enqueue(absolutePath);
    return true;
}

void LocalParseManager::processQueue() {
    if (processing_) {
        return;
    }
    processing_ = true;
    while (!queuePaths_.isEmpty()) {
        if (stopRequested_) {
            break;
        }
        const DeviceConfig device = queueDevices_.dequeue();
        const QString path = queuePaths_.dequeue();
        queueKeys_.remove(QString("%1|%2").arg(device.deviceId).arg(path));
        processFile(device, path);
    }
    processing_ = false;
}

QString LocalParseManager::appDataDirectory() {
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/local-parse";
}

bool LocalParseManager::ensureDatabase(QString *errorMessage) {
    return database_.open(errorMessage);
}

bool LocalParseManager::ensureRunner(QString *errorMessage) {
    // “重置本地存储”会删除 local-parse 目录（含运行器脚本），但本对象还缓存着
    // 旧路径；必须校验文件仍然存在，否则重启解析后会一直报 local_runner.py
    // 不存在（can't open file ... [Errno 2]）。
    if (!runnerScriptPath_.isEmpty() && QFileInfo::exists(runnerScriptPath_)) {
        return true;
    }
    runnerScriptPath_.clear();
    return LocalPluginRunner::installRunnerScript(&runnerScriptPath_, errorMessage);
}

bool LocalParseManager::ensurePython(QString *errorMessage) {
    if (!pythonExecutable_.isEmpty()) {
        return true;
    }
    // The Windows package ships a pinned runtime next to the executable, so
    // workstations do not need a system-wide Python installation.
    const QString bundled = QCoreApplication::applicationDirPath() + "/python/python.exe";
    const QFileInfo bundledInfo(bundled);
    if (bundledInfo.exists() && bundledInfo.isFile()) {
        pythonExecutable_ = bundled;
        return true;
    }
    const QStringList candidates = {"python3", "python"};
    for (const QString &candidate : candidates) {
        const QString path = QStandardPaths::findExecutable(candidate);
        if (!path.isEmpty()) {
            pythonExecutable_ = path;
            return true;
        }
    }
    *errorMessage = "未找到 Python 解释器（需要 python3 或 python）";
    return false;
}

bool LocalParseManager::isPaused(int deviceId) const {
    return pausedDeviceIds_.contains(deviceId);
}

void LocalParseManager::reloadPausedDevices() {
    QSet<int> loaded;
    QString errorMessage;
    if (!database_.localParsePausedDevices(&loaded, &errorMessage)) {
        emit logMessage("本地解析: 读取暂停状态失败 - " + errorMessage);
        return;
    }
    if (loaded == pausedDeviceIds_) {
        return;
    }
    const QSet<int> resumed = pausedDeviceIds_ - loaded;
    pausedDeviceIds_ = loaded;
    if (!pausedDeviceIds_.isEmpty()) {
        emit logMessage(QString("本地解析: 已暂停配置 %1 个").arg(pausedDeviceIds_.size()));
    }
    if (!started_ || stopRequested_ || resumed.isEmpty()) {
        return;
    }
    // Resuming a config must also cover files that changed while it was
    // paused; WatchManager events were dropped, so rescan its watch path.
    bool enqueued = false;
    for (const DeviceConfig &device : config_.devices) {
        if (!resumed.contains(device.deviceId) || !device.enabled || !device.localParseMode) {
            continue;
        }
        emit logMessage(QString("本地解析[%1]: 已恢复，重新扫描监听路径").arg(device.deviceName));
        for (const QString &path : collectWatchFiles(device)) {
            enqueued = enqueueInternal(device, path) || enqueued;
        }
    }
    if (enqueued) {
        processQueue();
    }
}

void LocalParseManager::retryPendingBatches() {
    if (!started_ || stopRequested_) {
        return;
    }
    recoverPendingBatches();
}

void LocalParseManager::ensureConfiguredPlugins() {
    for (const DeviceConfig &device : config_.devices) {
        if (!device.enabled || !device.localParseMode) {
            continue;
        }
        QString pluginPath;
        QString errorMessage;
        if (cachedPlugin(device, &pluginPath, &errorMessage)) {
            continue;
        }
        const QString key = QString("%1:%2")
                                .arg(device.pluginId)
                                .arg(device.pluginFileHash.trimmed().toLower());
        if (pluginDownloadAttempts_.contains(key)) {
            continue;
        }
        pluginDownloadAttempts_.insert(key);
        if (ensurePlugin(device, &pluginPath, &errorMessage)) {
            pluginDownloadAttempts_.remove(key);
            emit logMessage(QString("本地解析[%1]: 插件已下载").arg(device.deviceName));
        } else {
            emit logMessage(QString("本地解析[%1]: 插件补拉失败 - %2").arg(device.deviceName, errorMessage));
        }
    }
}

QString LocalParseManager::pluginDirectory(const DeviceConfig &device) const {
    // Doc §1.6.10: <应用数据>/plugins/<pluginId>/<pluginFileHash>/. The hash is
    // "sha256:<hex>", so sanitize the ':' for Windows file names.
    return appDataDirectory() + "/plugins/"
        + QString::number(device.pluginId) + "/"
        + sanitizePathPart(device.pluginFileHash.trimmed().toLower());
}

bool LocalParseManager::cachedPlugin(const DeviceConfig &device,
                                     QString *pluginPath,
                                     QString *errorMessage) const {
    if (device.pluginId <= 0 || device.pluginFileHash.trimmed().isEmpty()) {
        *errorMessage = "PLUGIN_NOT_INSTALLED: 设备没有绑定本地解析插件版本";
        return false;
    }
    const QString parserPath = pluginDirectory(device) + "/parser.py";
    const QString expectedHash = device.pluginFileHash.trimmed().toLower();
    QString actualHash;
    QString hashError;
    if (!QFileInfo::exists(parserPath)) {
        *errorMessage = "PLUGIN_NOT_INSTALLED: 本地插件缓存不存在";
        return false;
    }
    if (!sha256File(parserPath, &actualHash, &hashError)) {
        *errorMessage = "PLUGIN_NOT_INSTALLED: " + hashError;
        return false;
    }
    if (actualHash != expectedHash) {
        *errorMessage = "PLUGIN_HASH_MISMATCH: 本地插件缓存与配置不一致";
        return false;
    }
    if (pluginPath != nullptr) {
        *pluginPath = parserPath;
    }
    return true;
}

void LocalParseManager::precheckPlugins() {
    int total = 0;
    int ready = 0;
    for (const DeviceConfig &device : config_.devices) {
        if (!device.enabled || !device.localParseMode) {
            continue;
        }
        ++total;
        QString errorMessage;
        if (cachedPlugin(device, nullptr, &errorMessage)) {
            ++ready;
            continue;
        }
        emit logMessage(QString("本地解析[%1]: 插件预检失败 - %2")
                            .arg(device.deviceName, errorMessage));
    }
    if (total > 0 && ready != total) {
        emit logMessage(QString("本地解析: 插件预检完成，可用 %1/%2，缺失项将在执行前补拉").arg(ready).arg(total));
    }
}

bool LocalParseManager::ensurePlugin(const DeviceConfig &device, QString *pluginPath, QString *errorMessage) {
    if (cachedPlugin(device, pluginPath, errorMessage)) {
        return true;
    }
    if (device.pluginId <= 0 || device.pluginFileHash.trimmed().isEmpty()) {
        *errorMessage = "PLUGIN_NOT_INSTALLED: 设备没有绑定本地解析插件版本";
        return false;
    }
    QString pythonError;
    if (!ensurePython(&pythonError)) {
        *errorMessage = pythonError;
        return false;
    }

    const QString directory = pluginDirectory(device);
    const QString parserPath = directory + "/parser.py";
    const QString expectedHash = device.pluginFileHash.trimmed().toLower();

    QString actualHash;
    QString hashError;

    if (!QDir().mkpath(directory)) {
        *errorMessage = "无法创建插件目录: " + directory;
        return false;
    }

    const QString zipPath = directory + QString("/package-%1.zip")
                                             .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    if (!downloadPluginPackage(device.pluginId, expectedHash, zipPath, errorMessage)) {
        QFile::remove(zipPath);
        return false;
    }

    const QString temporaryPath = parserPath + ".tmp";
    QFile::remove(temporaryPath);
    const QString code =
        "import sys, zipfile\n"
        "with zipfile.ZipFile(sys.argv[1]) as archive:\n"
        "    data = archive.read('parser.py')\n"
        "open(sys.argv[2], 'wb').write(data)\n";
    QProcess process;
    process.setProgram(pythonExecutable_);
    process.setArguments({"-I", "-c", code, zipPath, temporaryPath});
    process.start();
    if (!process.waitForFinished(kExtractTimeoutMs) || process.exitStatus() != QProcess::NormalExit
        || process.exitCode() != 0) {
        const QString stderrText = QString::fromUtf8(process.readAllStandardError()).trimmed();
        QFile::remove(temporaryPath);
        QFile::remove(zipPath);
        *errorMessage = "解压插件失败" + (stderrText.isEmpty() ? QString() : ": " + stderrText);
        return false;
    }
    QFile::remove(zipPath);

    if (!sha256File(temporaryPath, &actualHash, &hashError) || actualHash != expectedHash) {
        QFile::remove(temporaryPath);
        *errorMessage = "PLUGIN_HASH_MISMATCH: 插件 parser.py 哈希与配置不一致";
        return false;
    }
    QFile::remove(parserPath);
    if (!QFile::rename(temporaryPath, parserPath)) {
        QFile::remove(temporaryPath);
        *errorMessage = "无法保存插件文件: " + parserPath;
        return false;
    }
    if (pluginPath != nullptr) {
        *pluginPath = parserPath;
    }
    return true;
}

void LocalParseManager::scanStartupFiles() {
    for (const DeviceConfig &device : config_.devices) {
        if (!device.enabled || !device.localParseMode) {
            continue;
        }
        if (isPaused(device.deviceId)) {
            emit logMessage(QString("本地解析[%1]: 配置已暂停，跳过启动扫描").arg(device.deviceName));
            continue;
        }
        for (const QString &path : collectWatchFiles(device)) {
            enqueueInternal(device, path);
        }
    }
}

QStringList LocalParseManager::collectWatchFiles(const DeviceConfig &device) const {
    QStringList files;
    const QFileInfo root(device.watchPath.trimmed());
    if (!root.exists()) {
        return files;
    }
    if (root.isFile()) {
        if (accessFile(root.fileName()) && matchesWatchFilePattern(root.fileName(), device.watchFilePattern)) {
            files.append(root.absoluteFilePath());
        }
        return files;
    }
    if (!root.isDir()) {
        return files;
    }

    const QDir rootDir(root.absoluteFilePath());
    if (!device.recursive) {
        const QFileInfoList entries = rootDir.entryInfoList(QDir::Files | QDir::NoDotAndDotDot, QDir::Name);
        for (const QFileInfo &entry : entries) {
            if (!accessFile(entry.fileName()) || temporaryFile(entry.fileName())) {
                continue;
            }
            if (!matchesWatchFilePattern(entry.fileName(), device.watchFilePattern)) {
                continue;
            }
            files.append(entry.absoluteFilePath());
            if (files.size() >= kMaxFilesPerScan) {
                return files;
            }
        }
        return files;
    }

    QDirIterator iterator(root.absoluteFilePath(), QDir::Files | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (iterator.hasNext()) {
        const QString path = iterator.next();
        const QFileInfo entry(path);
        if (!accessFile(entry.fileName()) || temporaryFile(entry.fileName())) {
            continue;
        }
        if (!matchesWatchFilePattern(entry.fileName(), device.watchFilePattern)) {
            continue;
        }
        if (device.maxDepth > 0) {
            const QString relative = rootDir.relativeFilePath(path);
            if (relative.count('/') > device.maxDepth) {
                continue;
            }
        }
        files.append(path);
        if (files.size() >= kMaxFilesPerScan) {
            return files;
        }
    }
    return files;
}

void LocalParseManager::processFile(const DeviceConfig &device, const QString &path) {
    if (!device.localParseMode) {
        return;
    }
    if (isPaused(device.deviceId)) {
        // Paused after the file was queued (or from a config guard): no new
        // snapshot / plugin run is allowed for this config.
        emit logMessage(QString("本地解析[%1]: 配置已暂停，跳过 %2").arg(device.deviceName, path));
        return;
    }
    QString errorMessage;
    if (!ensureDatabase(&errorMessage)) {
        emit logMessage("本地解析: 本地数据库不可用 - " + errorMessage);
        return;
    }
    if (!ensureRunner(&errorMessage)) {
        emit logMessage("本地解析: 运行器初始化失败 - " + errorMessage);
        return;
    }

    QString pluginPath;
    if (!ensurePlugin(device, &pluginPath, &errorMessage)) {
        emit logMessage(QString("本地解析[%1]: 插件准备失败 - %2").arg(device.deviceName, errorMessage));
        return;
    }

    emit logMessage(QString("本地解析[%1]: 开始处理 %2").arg(device.deviceName, path));
    const QString snapshotPath = createSnapshot(path, &errorMessage);
    if (snapshotPath.isEmpty()) {
        emit logMessage(QString("本地解析[%1]: 快照失败 - %2").arg(device.deviceName, errorMessage));
        return;
    }
    const auto cleanup = qScopeGuard([&snapshotPath]() { QFile::remove(snapshotPath); });

    const QVector<TableInfo> tables = discoverTables(device, path, snapshotPath, &errorMessage);
    if (tables.isEmpty()) {
        emit logMessage(QString("本地解析[%1]: %2")
                            .arg(device.deviceName,
                                 errorMessage.isEmpty() ? "没有可处理的表" : errorMessage));
        return;
    }

    int batchBudget = kMaxBatchesPerRound;
    for (const TableInfo &table : tables) {
        if (stopRequested_ || batchBudget <= 0) {
            break;
        }
        if (!table.usable) {
            emit logMessage(QString("本地解析[%1]: 跳过表 %2 - %3")
                                .arg(device.deviceName, table.name, table.stopReason));
            continue;
        }
        processTable(device, path, snapshotPath, pluginPath, table, &batchBudget);
    }
    if (batchBudget <= 0) {
        emit logMessage(QString("本地解析[%1]: 达到单轮批次上限，等待下次触发").arg(device.deviceName));
    }
}

QString LocalParseManager::createSnapshot(const QString &sourcePath, QString *errorMessage) {
    const QString snapshotDirectory = appDataDirectory() + "/snapshots";
    if (!QDir().mkpath(snapshotDirectory)) {
        *errorMessage = "无法创建快照目录: " + snapshotDirectory;
        return {};
    }
    const QString suffix = QFileInfo(sourcePath).suffix().isEmpty()
        ? "mdb"
        : QFileInfo(sourcePath).suffix();

    for (int attempt = 1; attempt <= 3; ++attempt) {
        const QFileInfo before(sourcePath);
        if (!before.exists() || !before.isFile()) {
            *errorMessage = "源文件不存在: " + sourcePath;
            return {};
        }
        const qint64 sizeBefore = before.size();
        const qint64 mtimeBefore = before.lastModified().toMSecsSinceEpoch();
        QString hashBefore;
        if (!sha256File(sourcePath, &hashBefore, errorMessage)) {
            return {};
        }

        const QString snapshotPath = QString("%1/snapshot-%2.%3")
                                         .arg(snapshotDirectory,
                                              QUuid::createUuid().toString(QUuid::WithoutBraces),
                                              suffix);
        QFile::remove(snapshotPath);
        if (!QFile::copy(sourcePath, snapshotPath)) {
            *errorMessage = "复制快照失败: " + sourcePath;
            return {};
        }

        const QFileInfo after(sourcePath);
        const qint64 sizeAfter = after.size();
        const qint64 mtimeAfter = after.lastModified().toMSecsSinceEpoch();
        QString hashAfter;
        QString hashError;
        const bool sourceStable = sha256File(sourcePath, &hashAfter, &hashError)
            && sizeBefore == sizeAfter
            && mtimeBefore == mtimeAfter
            && hashBefore == hashAfter;
        QString snapshotHash;
        const bool snapshotStable = sourceStable && sha256File(snapshotPath, &snapshotHash, &hashError)
            && snapshotHash == hashBefore;
        if (snapshotStable) {
            return snapshotPath;
        }
        QFile::remove(snapshotPath);
        emit logMessage(QString("本地解析: 文件正在变化，快照重试 %1/3 - %2").arg(attempt).arg(sourcePath));
        QThread::msleep(1000);
    }
    *errorMessage = "SNAPSHOT_UNSTABLE: 文件持续变化，无法获得稳定快照: " + sourcePath;
    return {};
}

QVector<LocalParseManager::TableInfo> LocalParseManager::discoverTables(const DeviceConfig &device,
                                                                        const QString &sourcePath,
                                                                        const QString &snapshotPath,
                                                                        QString *errorMessage) {
    QVector<TableInfo> tables;
    QSqlDatabase database;
    if (!openAccessDatabase(snapshotPath, &database, errorMessage)) {
        return tables;
    }
    const auto closeDatabase = qScopeGuard([&database]() { closeAccessDatabase(&database); });

    const QStringList names = database.tables(QSql::Tables);
    for (const QString &name : names) {
        const QString upper = name.toUpper();
        if (upper.startsWith("MSYS") || upper.startsWith("~TMP") || upper.startsWith("~SQ_")) {
            continue;
        }
        TableInfo table;
        table.name = name;

        QSqlQuery query(database);
        if (!query.exec(QString("SELECT * FROM %1 WHERE 1=0").arg(bracketName(name)))) {
            // Some ODBC drivers only describe columns once a row is fetched.
            QSqlQuery fallback(database);
            if (!fallback.exec(QString("SELECT TOP 1 * FROM %1").arg(bracketName(name)))) {
                table.usable = false;
                table.stopReason = "unsupported_sample_layout: 无法读取表结构";
                tables.append(table);
                continue;
            }
            const QSqlRecord record = fallback.record();
            for (int index = 0; index < record.count(); ++index) {
                const QSqlField field = record.field(index);
                QJsonObject column;
                column["name"] = field.name();
                column["type"] = sqlFieldTypeName(field);
                table.schema.append(column);
            }
        } else {
            const QSqlRecord record = query.record();
            for (int index = 0; index < record.count(); ++index) {
                const QSqlField field = record.field(index);
                QJsonObject column;
                column["name"] = field.name();
                column["type"] = sqlFieldTypeName(field);
                table.schema.append(column);
            }
        }

        if (table.schema.isEmpty()) {
            table.usable = false;
            table.stopReason = "unsupported_sample_layout: 表结构为空";
            tables.append(table);
            continue;
        }

        table.schemaHash = sha256Bytes(QJsonDocument(table.schema).toJson(QJsonDocument::Compact));
        QString cachedHash;
        bool found = false;
        QString cacheError;
        if (database_.accessSchemaCacheHash(device.deviceId, sourcePath, name, &cachedHash, &found, &cacheError)) {
            if (found && cachedHash != table.schemaHash) {
                emit logMessage(QString("本地解析[%1]: 表 %2 结构已变化").arg(device.deviceName, name));
            }
            database_.saveAccessSchemaCache(device.deviceId,
                                            sourcePath,
                                            name,
                                            table.schemaHash,
                                            QString::fromUtf8(QJsonDocument(table.schema).toJson(QJsonDocument::Compact)),
                                            &cacheError);
        }

        evaluateTable(device, &table);
        tables.append(table);
    }
    return tables;
}

void LocalParseManager::evaluateTable(const DeviceConfig &device, TableInfo *table) {
    const auto findColumn = [table](const QString &name, QString *typeName) {
        for (const QJsonValue &value : table->schema) {
            const QJsonObject column = value.toObject();
            if (QString::compare(column.value("name").toString(), name, Qt::CaseInsensitive) == 0) {
                if (typeName != nullptr) {
                    *typeName = column.value("type").toString();
                }
                return true;
            }
        }
        return false;
    };

    QString timeType;
    if (!findColumn(device.localTimeColumn, &timeType) || !isTimeColumnType(timeType)) {
        table->usable = false;
        table->stopReason = QString("unsupported_sample_layout: 时间列 %1 不存在或类型为 %2")
                                .arg(device.localTimeColumn, timeType);
        return;
    }

    if (device.localSampleLayout == "row_per_sample") {
        QString tieType;
        if (!findColumn(device.localTieBreakerColumn, &tieType) || !isIntegerColumnType(tieType)) {
            table->usable = false;
            table->stopReason = QString("tie_breaker_type_unsupported: 排序列 %1 不存在或类型为 %2")
                                    .arg(device.localTieBreakerColumn, tieType);
            return;
        }
    }
    table->usable = true;
}

void LocalParseManager::processTable(const DeviceConfig &device,
                                     const QString &sourcePath,
                                     const QString &snapshotPath,
                                     const QString &pluginPath,
                                     const TableInfo &table,
                                     int *batchBudget) {
    QString errorMessage;
    AccessCursorState cursorState;
    if (!database_.accessCursor(device.deviceId,
                                sourcePath,
                                table.name,
                                device.localTimeColumn,
                                &cursorState,
                                &errorMessage)) {
        emit logMessage(QString("本地解析[%1/%2]: 读取游标失败 - %3")
                            .arg(device.deviceName, table.name, errorMessage));
        return;
    }
    if (cursorState.status == "pending_upload" || cursorState.status == "uploaded") {
        emit logMessage(QString("本地解析[%1/%2]: 存在未完成批次，等待重传").arg(device.deviceName, table.name));
        return;
    }
    if (device.localSampleLayout == "table_per_sample" && cursorState.hasLastCursor) {
        emit logMessage(QString("本地解析[%1/%2]: table_reopened，表已处理过，跳过")
                            .arg(device.deviceName, table.name));
        return;
    }

    QString cursorFrom = cursorState.hasLastCursor ? cursorState.lastCursorValue : QString();
    if (!cursorFrom.isEmpty() && !QJsonDocument::fromJson(cursorFrom.toUtf8()).isObject()) {
        // Legacy access pipeline stored a bare time string; upgrade it to the
        // P1.1 composite cursor before handing it to the plugin.
        cursorFrom = compositeCursor(cursorFrom, 0);
    }
    while (!stopRequested_) {
        if (*batchBudget <= 0) {
            return;
        }
        if (isPaused(device.deviceId)) {
            // Pause only stops new snapshots/plugin runs/uploads; a batch that
            // already started is allowed to finish (doc §1.6.5).
            emit logMessage(QString("本地解析[%1/%2]: 配置已暂停，停止本轮").arg(device.deviceName, table.name));
            return;
        }

        LocalPluginInvocation invocation;
        invocation.pythonExecutable = pythonExecutable_;
        invocation.runnerScriptPath = runnerScriptPath_;
        invocation.pluginPath = pluginPath;
        invocation.snapshotPath = snapshotPath;
        invocation.tableName = table.name;
        invocation.cursorFromJson = cursorFrom;
        invocation.sampleLayout = device.localSampleLayout;
        const LocalPluginResult result = LocalPluginRunner::run(invocation);
        if (!result.ok) {
            emit logMessage(QString("本地解析[%1/%2]: 插件执行失败 %3 - %4 cursorFrom=%5")
                                .arg(device.deviceName, table.name, result.errorCode, result.errorMessage)
                                .arg(cursorFrom.isEmpty() ? QStringLiteral("null") : cursorFrom));
            return;
        }

        if (result.hasCursorTo) {
            int compare = 0;
            if (!compareCursors(result.cursorToJson, cursorFrom, &compare)) {
                emit logMessage(QString("本地解析[%1/%2]: cursorTo 格式无效").arg(device.deviceName, table.name));
                return;
            }
            if (compare <= 0) {
                emit logMessage(QString("本地解析[%1/%2]: cursorTo 未前进，停止本轮").arg(device.deviceName, table.name));
                return;
            }
        }

        QVector<QJsonObject> uploadSamples;
        QVector<LocalSampleCursor> uploadedCursors;
        if (device.localSampleLayout == "row_per_sample" && !result.samples.isEmpty()) {
            QVector<bool> uploaded;
            if (!database_.filterUploadedSamples(device.deviceId,
                                                 sourcePath,
                                                 table.name,
                                                 result.sampleCursors,
                                                 &uploaded,
                                                 &errorMessage)) {
                emit logMessage(QString("本地解析[%1/%2]: 本地去重失败 - %3")
                                    .arg(device.deviceName, table.name, errorMessage));
                return;
            }
            for (int index = 0; index < result.samples.size(); ++index) {
                if (index < uploaded.size() && uploaded[index]) {
                    continue;
                }
                uploadSamples.append(result.samples[index]);
                if (index < result.sampleCursors.size()) {
                    uploadedCursors.append(result.sampleCursors[index]);
                }
            }
        } else if (device.localSampleLayout == "table_per_sample") {
            uploadSamples = result.samples;
        }

        if (uploadSamples.isEmpty()) {
            if (!result.hasCursorTo) {
                emit logMessage(QString("本地解析[%1/%2]: 无新增数据 rowsRead=%3 parseMs=%4")
                                    .arg(device.deviceName, table.name)
                                    .arg(result.rowsRead)
                                    .arg(result.parseTimeMs));
                return;
            }
            const QString skippedPath = QString("local-parse://skipped/%1")
                                            .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
            if (!database_.recordLocalSkippedBatch(skippedPath,
                                                   device.deviceId,
                                                   sourcePath,
                                                   table.name,
                                                   device.localTimeColumn,
                                                   cursorFrom,
                                                   result.cursorToJson,
                                                   &errorMessage)) {
                emit logMessage(QString("本地解析[%1/%2]: 记录跳过批次失败 - %3")
                                    .arg(device.deviceName, table.name, errorMessage));
                return;
            }
            --(*batchBudget);
            emit logMessage(QString("本地解析[%1/%2]: 跳过批次 cursorFrom=%3 cursorTo=%4 rowsRead=%5 parseMs=%6")
                                .arg(device.deviceName, table.name)
                                .arg(cursorFrom.isEmpty() ? QStringLiteral("null") : cursorFrom,
                                     result.cursorToJson)
                                .arg(result.rowsRead)
                                .arg(result.parseTimeMs));
            if (!result.hasMore) {
                return;
            }
            cursorFrom = result.cursorToJson;
            continue;
        }

        QJsonObject envelope = result.envelope;
        QJsonArray sampleArray;
        for (const QJsonObject &sample : uploadSamples) {
            sampleArray.append(withoutCursor(sample));
        }
        envelope["samples"] = sampleArray;
        const QByteArray resultBytes = QJsonDocument(envelope).toJson(QJsonDocument::Compact);

        const QString resultDirectory = appDataDirectory() + "/results";
        if (!QDir().mkpath(resultDirectory)) {
            emit logMessage("本地解析: 无法创建结果目录 - " + resultDirectory);
            return;
        }
        const QString resultPath = QString("%1/%2-%3-%4.json")
                                       .arg(resultDirectory,
                                            QString::number(device.deviceId),
                                            sanitizePathPart(table.name),
                                            QUuid::createUuid().toString(QUuid::WithoutBraces));
        QFile resultFile(resultPath);
        if (!resultFile.open(QIODevice::WriteOnly | QIODevice::Truncate)
            || resultFile.write(resultBytes) != resultBytes.size()) {
            resultFile.close();
            QFile::remove(resultPath);
            emit logMessage("本地解析: 写入结果文件失败 - " + resultPath);
            return;
        }
        resultFile.close();

        UploadRequest request;
        request.deviceId = device.deviceId;
        request.localPath = sourcePath;
        request.uploadPath = resultPath;
        request.fileName = QFileInfo(sourcePath).fileName();
        request.fileMtime = QDateTime::currentDateTimeUtc();
        request.fileSize = resultBytes.size();
        request.fileHash = sha256Bytes(resultBytes);

        qlonglong batchId = 0;
        if (!database_.beginLocalParseBatch(request,
                                            table.name,
                                            device.localTimeColumn,
                                            cursorFrom,
                                            result.cursorToJson,
                                            &batchId,
                                            &errorMessage)) {
            QFile::remove(resultPath);
            emit logMessage(QString("本地解析[%1/%2]: 创建批次失败 - %3")
                                .arg(device.deviceName, table.name, errorMessage));
            return;
        }

        bool succeeded = false;
        QString lastError;
        for (int attempt = 1; attempt <= kUploadAttempts && !stopRequested_; ++attempt) {
            const UploadOutcome outcome = uploadParsed(request,
                                                       table.name,
                                                       static_cast<int>(qMin<qint64>(result.parseTimeMs, 2147483647LL)),
                                                       resultBytes);
            if (outcome.ok) {
                if (database_.finishLocalParseBatch(batchId,
                                                    outcome.dataNo,
                                                    request.fileHash,
                                                    uploadedCursors,
                                                    &errorMessage)) {
                    succeeded = true;
                    emit logMessage(QString("本地解析[%1/%2]: 上传成功 %3，样本 %4 条 duplicate=%5 rowsRead=%6 parseMs=%7 cursorTo=%8")
                                        .arg(device.deviceName, table.name, outcome.dataNo)
                                        .arg(uploadSamples.size())
                                        .arg(outcome.duplicate ? "true" : "false")
                                        .arg(result.rowsRead)
                                        .arg(result.parseTimeMs)
                                        .arg(result.cursorToJson.isEmpty() ? QStringLiteral("null") : result.cursorToJson));
                    emit recordsChanged();
                } else {
                    emit logMessage(QString("本地解析[%1/%2]: 提交本地记录失败 - %3，等待恢复")
                                        .arg(device.deviceName, table.name, errorMessage));
                }
                break;
            }
            lastError = outcome.message;
            database_.markLocalParseBatchFailed(batchId, lastError, &errorMessage);
            emit logMessage(QString("本地解析[%1/%2]: 上传失败(第%3次) - %4")
                                .arg(device.deviceName, table.name)
                                .arg(attempt)
                                .arg(lastError));
            if (!outcome.retryable) {
                break;
            }
            if (attempt < kUploadAttempts && !stopRequested_) {
                QThread::msleep(2000);
            }
        }

        if (!succeeded) {
            if (stopRequested_) {
                // Leave batch + result file pending; the next start recovers it.
                return;
            }
            database_.abandonLocalParseBatch(batchId, lastError, &errorMessage);
            QFile::remove(resultPath);
            emit logMessage(QString("本地解析[%1/%2]: 批次失败已放弃 cursorFrom=%3 cursorTo=%4 rowsRead=%5 samples=%6 error=%7")
                                .arg(device.deviceName, table.name,
                                     cursorFrom.isEmpty() ? QStringLiteral("null") : cursorFrom)
                                .arg(result.cursorToJson.isEmpty() ? QStringLiteral("null") : result.cursorToJson)
                                .arg(result.rowsRead)
                                .arg(uploadSamples.size())
                                .arg(lastError));
            return;
        }

        QFile::remove(resultPath);
        --(*batchBudget);
        if (!result.hasMore) {
            return;
        }
        cursorFrom = result.cursorToJson;
    }
}

void LocalParseManager::recoverPendingBatches() {
    if (settings_.baseUrl.trimmed().isEmpty() || settings_.token.trimmed().isEmpty()) {
        emit logMessage("本地解析: 未配置服务器地址或令牌，跳过待传批次恢复");
        return;
    }
    QString errorMessage;
    const QVector<StoredUpload> pending = database_.pendingLocalParseUploads(100, &errorMessage);
    if (!errorMessage.isEmpty()) {
        emit logMessage("本地解析: 读取待传批次失败 - " + errorMessage);
        return;
    }
    for (const StoredUpload &upload : pending) {
        if (stopRequested_) {
            return;
        }
        if (isPaused(upload.request.deviceId)) {
            emit logMessage(QString("本地解析: 批次 %1 所属配置已暂停，跳过恢复上传").arg(upload.batchId));
            continue;
        }
        const qlonglong batchId = upload.batchId;
        const QString resultPath = upload.request.uploadPath;
        QFile resultFile(resultPath);
        if (!resultFile.exists()) {
            database_.abandonLocalParseBatch(batchId, "结果文件丢失", &errorMessage);
            emit logMessage(QString("本地解析: 批次 %1 结果文件丢失，已放弃").arg(batchId));
            continue;
        }
        if (!resultFile.open(QIODevice::ReadOnly)) {
            continue;
        }
        const QByteArray bytes = resultFile.readAll();
        resultFile.close();
        if (bytes.size() != upload.request.fileSize || sha256Bytes(bytes) != upload.request.fileHash) {
            database_.abandonLocalParseBatch(batchId, "结果文件校验失败", &errorMessage);
            QFile::remove(resultPath);
            emit logMessage(QString("本地解析: 批次 %1 结果文件校验失败，已放弃").arg(batchId));
            continue;
        }

        UploadRequest request = upload.request;
        if (request.fileName.trimmed().isEmpty()) {
            request.fileName = QFileInfo(request.localPath).fileName();
        }
        if (!request.fileMtime.isValid()) {
            request.fileMtime = QDateTime::currentDateTimeUtc();
        }

        bool succeeded = false;
        QString lastError;
        for (int attempt = 1; attempt <= kUploadAttempts && !stopRequested_; ++attempt) {
            const UploadOutcome outcome = uploadParsed(request, upload.tableName, 0, bytes);
            if (outcome.ok) {
                const QVector<LocalSampleCursor> cursors = cursorsFromResult(bytes);
                if (database_.finishLocalParseBatch(batchId,
                                                    outcome.dataNo,
                                                    request.fileHash,
                                                    cursors,
                                                    &errorMessage)) {
                    succeeded = true;
                    QFile::remove(resultPath);
                    emit logMessage(QString("本地解析: 批次 %1 恢复上传成功 %2").arg(batchId).arg(outcome.dataNo));
                    emit recordsChanged();
                } else {
                    emit logMessage(QString("本地解析: 批次 %1 恢复提交失败 - %2").arg(batchId).arg(errorMessage));
                }
                break;
            }
            lastError = outcome.message;
            database_.markLocalParseBatchFailed(batchId, lastError, &errorMessage);
            if (!outcome.retryable) {
                break;
            }
            if (attempt < kUploadAttempts && !stopRequested_) {
                QThread::msleep(2000);
            }
        }
        if (!succeeded && !stopRequested_) {
            database_.abandonLocalParseBatch(batchId, lastError, &errorMessage);
            QFile::remove(resultPath);
            emit logMessage(QString("本地解析: 批次 %1 恢复失败，已放弃 - %2").arg(batchId).arg(lastError));
        }
    }
}

LocalParseManager::UploadOutcome LocalParseManager::uploadParsed(const UploadRequest &request,
                                                                 const QString &tableName,
                                                                 int parseTimeMs,
                                                                 const QByteArray &resultBytes) {
    UploadOutcome outcome;
    if (networkManager_ == nullptr) {
        networkManager_ = new QNetworkAccessManager(this);
    }

    auto *multiPart = new QHttpMultiPart(QHttpMultiPart::FormDataType);
    const auto addField = [multiPart](const QString &name, const QString &value) {
        QHttpPart part;
        part.setHeader(QNetworkRequest::ContentDispositionHeader,
                       QString("form-data; name=\"%1\"").arg(name));
        part.setBody(value.toUtf8());
        multiPart->append(part);
    };
    addField("deviceId", QString::number(request.deviceId));
    addField("localPath", request.localPath);
    addField("tableName", tableName);
    addField("fileName", request.fileName);
    addField("fileSize", QString::number(request.fileSize));
    addField("fileMtime", request.fileMtime.toUTC().toString(Qt::ISODateWithMs));
    addField("fileHash", request.fileHash);
    addField("parseTimeMs", QString::number(parseTimeMs));

    QHttpPart resultPart;
    resultPart.setHeader(QNetworkRequest::ContentDispositionHeader,
                         QString("form-data; name=\"resultFile\"; filename=\"%1\"")
                             .arg(QFileInfo(request.uploadPath).fileName()));
    resultPart.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    resultPart.setBody(resultBytes);
    multiPart->append(resultPart);

    QNetworkRequest networkRequest(apiUrl("/api/fileparse/files/upload-parsed"));
    networkRequest.setRawHeader("X-Workstation-Mac", settings_.mac.toUtf8());
    networkRequest.setRawHeader("Authorization", QString("Bearer %1").arg(settings_.token).toUtf8());

    QNetworkReply *reply = networkManager_->post(networkRequest, multiPart);
    multiPart->setParent(reply);

    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QObject::connect(&timer, &QTimer::timeout, &loop, [&loop, reply]() {
        reply->abort();
        loop.quit();
    });
    timer.start(kUploadTimeoutMs);
    loop.exec();

    const bool timedOut = !timer.isActive();
    const QNetworkReply::NetworkError networkError = reply->error();
    const QString networkErrorText = reply->errorString();
    const int statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QByteArray body = reply->readAll();
    reply->deleteLater();

    if (networkError != QNetworkReply::NoError && statusCode == 0) {
        outcome.retryable = true;
        outcome.message = timedOut ? "上传超时" : networkErrorText;
        return outcome;
    }

    const QJsonDocument document = QJsonDocument::fromJson(body);
    if (!document.isObject()) {
        outcome.retryable = statusCode == 408 || statusCode == 429 || statusCode >= 500;
        outcome.message = QString("服务器返回非 JSON 响应 (HTTP %1)").arg(statusCode);
        return outcome;
    }
    const QJsonObject root = document.object();
    const int code = root.value("code").toInt(0);
    if (statusCode >= 400 || (root.contains("code") && code != 0)) {
        outcome.message = root.value("message").toString(
            QString("服务器返回错误 (HTTP %1)").arg(statusCode));
        outcome.retryable = statusCode == 408 || statusCode == 429 || statusCode >= 500;
        return outcome;
    }
    const QJsonObject data = root.value("data").toObject();
    outcome.ok = true;
    outcome.dataNo = data.value("dataNo").toString();
    outcome.status = data.value("status").toString();
    outcome.duplicate = data.value("duplicate").toBool(false);
    if (outcome.dataNo.isEmpty()) {
        outcome.ok = false;
        outcome.retryable = true;
        outcome.message = "服务器响应缺少 dataNo";
    }
    return outcome;
}

bool LocalParseManager::downloadPluginPackage(int pluginId,
                                              const QString &expectedHash,
                                              const QString &targetZip,
                                              QString *errorMessage) {
    if (networkManager_ == nullptr) {
        networkManager_ = new QNetworkAccessManager(this);
    }
    if (settings_.baseUrl.trimmed().isEmpty() || settings_.token.trimmed().isEmpty()) {
        *errorMessage = "PLUGIN_NOT_INSTALLED: 未配置服务器地址或令牌，无法下载插件";
        return false;
    }

    QNetworkRequest request(apiUrl(QString("/api/fileparse/workstations/plugins/%1/package").arg(pluginId)));
    request.setRawHeader("X-Workstation-Mac", settings_.mac.toUtf8());
    request.setRawHeader("Authorization", QString("Bearer %1").arg(settings_.token).toUtf8());

    QNetworkReply *reply = networkManager_->get(request);
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QObject::connect(&timer, &QTimer::timeout, &loop, [&loop, reply]() {
        reply->abort();
        loop.quit();
    });
    timer.start(kUploadTimeoutMs);
    loop.exec();

    const bool timedOut = !timer.isActive();
    const QNetworkReply::NetworkError networkError = reply->error();
    const QString networkErrorText = reply->errorString();
    const int statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QByteArray body = reply->readAll();
    const QString headerHash = QString::fromUtf8(reply->rawHeader("X-Plugin-FileHash")).toLower();
    reply->deleteLater();

    if (networkError != QNetworkReply::NoError && statusCode == 0) {
        *errorMessage = "PLUGIN_NOT_INSTALLED: " + (timedOut ? QString("下载插件超时") : networkErrorText);
        return false;
    }
    if (statusCode != 200) {
        const QJsonDocument document = QJsonDocument::fromJson(body);
        const QString message = document.isObject()
            ? document.object().value("message").toString()
            : QString("HTTP %1").arg(statusCode);
        *errorMessage = "PLUGIN_NOT_INSTALLED: 下载插件失败: " + message;
        return false;
    }
    if (!headerHash.isEmpty() && headerHash != expectedHash) {
        *errorMessage = "PLUGIN_HASH_MISMATCH: 下载的插件版本哈希与配置不一致";
        return false;
    }

    QFile target(targetZip);
    if (!target.open(QIODevice::WriteOnly | QIODevice::Truncate) || target.write(body) != body.size()) {
        target.close();
        QFile::remove(targetZip);
        *errorMessage = "PLUGIN_NOT_INSTALLED: 无法保存插件包: " + targetZip;
        return false;
    }
    target.close();
    return true;
}

QUrl LocalParseManager::apiUrl(const QString &path) const {
    QString base = settings_.baseUrl.trimmed();
    while (base.endsWith('/')) {
        base.chop(1);
    }
    return QUrl(base + path);
}

QString LocalParseManager::compositeCursor(const QString &time, qlonglong id) {
    QJsonObject cursor;
    cursor["v"] = 2;
    cursor["time"] = time;
    cursor["id"] = static_cast<double>(id);
    return QString::fromUtf8(QJsonDocument(cursor).toJson(QJsonDocument::Compact));
}

bool LocalParseManager::compareCursors(const QString &left, const QString &right, int *result) {
    if (result != nullptr) {
        *result = 0;
    }
    const auto parse = [](const QString &value, QString *time, qlonglong *id) {
        if (value.trimmed().isEmpty()) {
            return false;
        }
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
            return false;
        }
        // Legacy cursor: bare 19-character time string.
        *time = value;
        *id = 0;
        return true;
    };

    QString leftTime;
    QString rightTime;
    qlonglong leftId = 0;
    qlonglong rightId = 0;
    const bool leftValid = parse(left, &leftTime, &leftId);
    const bool rightValid = parse(right, &rightTime, &rightId);
    if (!leftValid && !rightValid) {
        return true;
    }
    if (!leftValid) {
        *result = -1;
        return true;
    }
    if (!rightValid) {
        *result = 1;
        return true;
    }
    const int timeCompare = QString::compare(leftTime, rightTime, Qt::CaseSensitive);
    if (timeCompare != 0) {
        *result = timeCompare;
        return true;
    }
    *result = leftId == rightId ? 0 : (leftId > rightId ? 1 : -1);
    return true;
}

QJsonObject LocalParseManager::withoutCursor(const QJsonObject &sample) {
    QJsonObject stripped = sample;
    stripped.remove("cursor");
    return stripped;
}

QVector<LocalSampleCursor> LocalParseManager::cursorsFromResult(const QByteArray &bytes) {
    QVector<LocalSampleCursor> cursors;
    const QJsonDocument document = QJsonDocument::fromJson(bytes);
    if (!document.isObject()) {
        return cursors;
    }
    const QJsonArray samples = document.object().value("samples").toArray();
    for (const QJsonValue &value : samples) {
        const QJsonObject cursor = value.toObject().value("cursor").toObject();
        LocalSampleCursor sampleCursor;
        sampleCursor.time = cursor.value("time").toString();
        sampleCursor.id = static_cast<qlonglong>(cursor.value("id").toDouble());
        if (!sampleCursor.time.isEmpty()) {
            cursors.append(sampleCursor);
        }
    }
    return cursors;
}

bool LocalParseManager::temporaryFile(const QString &fileName) {
    const QString lower = fileName.toLower();
    if (fileName.startsWith("~$") || fileName.startsWith('.')) {
        return true;
    }
    return lower.endsWith(".tmp") || lower.endsWith(".part") || lower.endsWith(".crdownload")
        || lower.endsWith(".ldb") || lower.endsWith(".laccdb");
}

bool LocalParseManager::matchesWatchFilePattern(const QString &fileName, const QString &pattern) {
    QString normalized = pattern.trimmed();
    if (normalized.isEmpty()) {
        return true;
    }
    normalized.replace(',', ';');
    const QStringList patterns = normalized.split(';', Qt::SkipEmptyParts);
    for (const QString &raw : patterns) {
        const QString candidate = raw.trimmed();
        if (candidate.isEmpty() || candidate.contains('/') || candidate.contains('\\')) {
            continue;
        }
        const QRegularExpression regex(QRegularExpression::wildcardToRegularExpression(candidate),
                                       QRegularExpression::CaseInsensitiveOption);
        if (regex.match(fileName).hasMatch()) {
            return true;
        }
    }
    return false;
}

bool LocalParseManager::accessFile(const QString &fileName) {
    const QString suffix = QFileInfo(fileName).suffix().toLower();
    return suffix == "mdb" || suffix == "accdb";
}
