#pragma once

#include "storage/LocalDatabase.h"

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QVector>

// Host -> plugin invocation for one P1.1 batch. The plugin receives one line of
// JSON on stdin: {"source", "tableName", "cursorFrom"} and must print the
// result envelope on stdout.
struct LocalPluginInvocation {
    QString pythonExecutable;
    QString runnerScriptPath;
    QString pluginPath;
    QString snapshotPath;
    QString tableName;
    QString cursorFromJson;  // empty means first run (JSON null)
    QString sampleLayout;    // row_per_sample / table_per_sample
    int timeoutMs = 300000;
};

struct LocalPluginResult {
    bool ok = false;
    QString errorCode;
    QString errorMessage;
    QJsonObject envelope;
    QVector<QJsonObject> samples;  // validated sample objects (cursor still present)
    QVector<LocalSampleCursor> sampleCursors;
    QString cursorToJson;  // compact JSON, empty when cursorTo is null
    bool hasCursorTo = false;
    bool skipped = false;
    bool hasMore = false;
    int rowsRead = 0;
    qint64 parseTimeMs = 0;
    qint64 outputBytes = 0;
};

class LocalPluginRunner final {
public:
    // Extracts the bundled runner script to a stable path under AppData.
    static bool installRunnerScript(QString *scriptPath, QString *errorMessage);

    static LocalPluginResult run(const LocalPluginInvocation &invocation);
};
