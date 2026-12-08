#include "LocalPluginRunner.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>

#include <cmath>

namespace {

constexpr qint64 kMaxResultBytes = 50LL * 1024 * 1024;
constexpr int kRunnerStartTimeoutMs = 10000;

QString cursorTimePattern() {
    return QStringLiteral("^\\d{4}-\\d{2}-\\d{2} \\d{2}:\\d{2}:\\d{2}$");
}

bool readCursor(const QJsonValue &value, QJsonObject *cursor, QString *errorMessage) {
    if (!value.isObject()) {
        *errorMessage = "cursor必须是对象";
        return false;
    }
    const QJsonObject object = value.toObject();
    const QJsonValue version = object.value("v");
    if (!version.isDouble() || version.toInt() != 2) {
        *errorMessage = "cursor.v必须为2";
        return false;
    }
    const QJsonValue time = object.value("time");
    static const QRegularExpression timeRegex(cursorTimePattern());
    if (!time.isString() || !timeRegex.match(time.toString()).hasMatch()) {
        *errorMessage = "cursor.time必须是yyyy-MM-dd HH:mm:ss格式";
        return false;
    }
    const QJsonValue id = object.value("id");
    if (!id.isDouble()) {
        *errorMessage = "cursor.id必须是整数";
        return false;
    }
    const double rawId = id.toDouble();
    if (!std::isfinite(rawId) || std::floor(rawId) != rawId || std::fabs(rawId) > 9007199254740992.0) {
        *errorMessage = "cursor.id必须是整数";
        return false;
    }
    if (cursor != nullptr) {
        *cursor = object;
    }
    return true;
}

bool readSampleCursor(const QJsonObject &sample, LocalSampleCursor *cursor, QString *errorMessage) {
    QJsonObject object;
    if (!readCursor(sample.value("cursor"), &object, errorMessage)) {
        *errorMessage = "sample.cursor无效: " + *errorMessage;
        return false;
    }
    if (cursor != nullptr) {
        cursor->time = object.value("time").toString();
        cursor->id = static_cast<qlonglong>(object.value("id").toDouble());
    }
    return true;
}

LocalPluginResult failure(const QString &code, const QString &message) {
    LocalPluginResult result;
    result.ok = false;
    result.errorCode = code;
    result.errorMessage = message;
    return result;
}

}  // namespace

bool LocalPluginRunner::installRunnerScript(QString *scriptPath, QString *errorMessage) {
    const QString directory = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
        + "/local-parse/runner";
    if (!QDir().mkpath(directory)) {
        *errorMessage = "cannot create local runner directory: " + directory;
        return false;
    }
    const QString target = directory + "/local_runner.py";
    QFile source(":/assets/local_runner.py");
    if (!source.open(QIODevice::ReadOnly)) {
        *errorMessage = "bundled local_runner.py is missing";
        return false;
    }
    const QByteArray content = source.readAll();
    source.close();

    QFile existing(target);
    if (existing.open(QIODevice::ReadOnly) && existing.readAll() == content) {
        existing.close();
        if (scriptPath != nullptr) {
            *scriptPath = target;
        }
        return true;
    }
    existing.close();

    QFile output(target);
    if (!output.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        *errorMessage = "cannot write local runner script: " + target;
        return false;
    }
    const qint64 written = output.write(content);
    output.close();
    if (written != content.size()) {
        *errorMessage = "cannot write local runner script: " + target;
        return false;
    }
    if (scriptPath != nullptr) {
        *scriptPath = target;
    }
    return true;
}

LocalPluginResult LocalPluginRunner::run(const LocalPluginInvocation &invocation) {
    if (invocation.pythonExecutable.trimmed().isEmpty()) {
        return failure("PYTHON_NOT_FOUND", "python executable is not configured");
    }
    if (invocation.tableName.trimmed().isEmpty()) {
        return failure("PLUGIN_INPUT_INVALID", "tableName is required");
    }
    if (invocation.sampleLayout != "row_per_sample" && invocation.sampleLayout != "table_per_sample") {
        return failure("UNSUPPORTED_SAMPLE_LAYOUT", "unsupported sampleLayout: " + invocation.sampleLayout);
    }

    QJsonObject input;
    input["source"] = invocation.snapshotPath;
    input["tableName"] = invocation.tableName;
    if (invocation.cursorFromJson.trimmed().isEmpty()) {
        input["cursorFrom"] = QJsonValue(QJsonValue::Null);
    } else {
        const QJsonDocument cursorDocument = QJsonDocument::fromJson(invocation.cursorFromJson.toUtf8());
        if (!cursorDocument.isObject()) {
            return failure("PLUGIN_INPUT_INVALID", "cursorFrom is not valid JSON");
        }
        QJsonObject cursor;
        QString cursorError;
        if (!readCursor(cursorDocument.object(), &cursor, &cursorError)) {
            return failure("PLUGIN_INPUT_INVALID", "cursorFrom无效: " + cursorError);
        }
        input["cursorFrom"] = cursor;
    }
    input["pluginPath"] = invocation.pluginPath;

    QProcess process;
    process.setProgram(invocation.pythonExecutable);
    process.setArguments({invocation.runnerScriptPath});
    process.setWorkingDirectory(QFileInfo(invocation.pluginPath).absolutePath());

    QElapsedTimer timer;
    timer.start();
    process.start();
    if (!process.waitForStarted(kRunnerStartTimeoutMs)) {
        return failure("PLUGIN_EXEC_FAILED", "cannot start python: " + process.errorString());
    }
    process.write(QJsonDocument(input).toJson(QJsonDocument::Compact) + "\n");
    process.closeWriteChannel();
    if (!process.waitForFinished(invocation.timeoutMs)) {
        process.kill();
        process.waitForFinished(2000);
        return failure("PLUGIN_TIMEOUT", QString("plugin did not finish within %1 ms").arg(invocation.timeoutMs));
    }
    const qint64 parseTimeMs = timer.elapsed();
    const QByteArray stdoutBytes = process.readAllStandardOutput();
    const QString stderrText = QString::fromUtf8(process.readAllStandardError()).trimmed();

    if (process.exitStatus() == QProcess::CrashExit || process.exitCode() != 0) {
        QString code = "PLUGIN_EXEC_FAILED";
        static const QRegularExpression codeRegex("^([A-Z][A-Z0-9_]{2,}):\\s*");
        const QRegularExpressionMatch match = codeRegex.match(stderrText);
        if (match.hasMatch()) {
            code = match.captured(1);
        }
        const QString message = stderrText.isEmpty()
            ? QString("plugin exited with code %1").arg(process.exitCode())
            : stderrText;
        return failure(code, message.left(2000));
    }
    if (stdoutBytes.size() > kMaxResultBytes) {
        return failure("RESULT_TOO_LARGE", QString("plugin output is %1 bytes").arg(stdoutBytes.size()));
    }

    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(stdoutBytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        return failure("PLUGIN_OUTPUT_INVALID", "stdout不是合法JSON对象: " + parseError.errorString());
    }
    const QJsonObject envelope = document.object();

    LocalPluginResult result;
    result.parseTimeMs = parseTimeMs;
    result.outputBytes = stdoutBytes.size();
    result.envelope = envelope;

    if (envelope.value("protocolVersion").toString() != "p1.1-result") {
        return failure("PLUGIN_OUTPUT_INVALID", "protocolVersion必须为p1.1-result");
    }
    if (envelope.value("tableName").toString() != invocation.tableName) {
        return failure("PLUGIN_OUTPUT_INVALID", "tableName与调用参数不一致");
    }

    const QJsonValue samplesValue = envelope.value("samples");
    if (!samplesValue.isArray()) {
        return failure("PLUGIN_OUTPUT_INVALID", "samples必须是数组");
    }
    const QJsonArray samples = samplesValue.toArray();
    result.samples.reserve(samples.size());

    for (const QJsonValue &value : samples) {
        if (!value.isObject()) {
            return failure("PLUGIN_OUTPUT_INVALID", "samples必须是对象数组");
        }
        const QJsonObject sample = value.toObject();
        const QJsonValue images = sample.value("images");
        if (!images.isArray() || !images.toArray().isEmpty()) {
            return failure("UNSUPPORTED_IMAGE", "images必须存在且为空数组");
        }
        const QJsonValue sampleNo = sample.value("sampleNo");
        if (!sampleNo.isUndefined() && !sampleNo.isNull() && !sampleNo.isString()) {
            return failure("PLUGIN_OUTPUT_INVALID", "sampleNo必须是字符串");
        }
        if (sampleNo.isString() && sampleNo.toString().size() > 64) {
            return failure("PLUGIN_OUTPUT_INVALID", "sampleNo长度不能超过64");
        }
        if (invocation.sampleLayout == "row_per_sample") {
            LocalSampleCursor cursor;
            QString cursorError;
            if (!readSampleCursor(sample, &cursor, &cursorError)) {
                return failure("PLUGIN_OUTPUT_INVALID", cursorError);
            }
            result.sampleCursors.append(cursor);
        }
        result.samples.append(sample);
    }

    if (samples.isEmpty()) {
        if (!envelope.value("skipped").toBool(false)) {
            return failure("EMPTY_RESULT", "samples为空时必须返回skipped=true");
        }
        result.skipped = true;
    }

    if (envelope.contains("hasMore")) {
        if (!envelope.value("hasMore").isBool()) {
            return failure("PLUGIN_OUTPUT_INVALID", "hasMore必须是布尔值");
        }
        if (invocation.sampleLayout != "row_per_sample") {
            return failure("PLUGIN_OUTPUT_INVALID", "table_per_sample不允许hasMore");
        }
        result.hasMore = envelope.value("hasMore").toBool();
    }
    if (envelope.contains("rowsRead")) {
        if (!envelope.value("rowsRead").isDouble()) {
            return failure("PLUGIN_OUTPUT_INVALID", "rowsRead必须是整数");
        }
        result.rowsRead = envelope.value("rowsRead").toInt();
    }

    const QJsonValue cursorTo = envelope.value("cursorTo");
    if (cursorTo.isNull() || cursorTo.isUndefined()) {
        if (!samples.isEmpty()) {
            return failure("PLUGIN_OUTPUT_INVALID", "samples非空时cursorTo不能为null");
        }
        result.hasCursorTo = false;
    } else {
        QJsonObject cursor;
        QString cursorError;
        if (!readCursor(cursorTo, &cursor, &cursorError)) {
            return failure("PLUGIN_OUTPUT_INVALID", "cursorTo无效: " + cursorError);
        }
        result.hasCursorTo = true;
        result.envelope["cursorTo"] = cursor;
        result.cursorToJson = QString::fromUtf8(QJsonDocument(cursor).toJson(QJsonDocument::Compact));
    }

    result.ok = true;
    return result;
}
